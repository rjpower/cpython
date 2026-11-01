/*
 * C Extension module to test Python internal C APIs (Include/internal).
 */

#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

/* Always enable assertions */
#undef NDEBUG

#include "Python.h"
#include "frameobject.h"
#include <string.h>
#include "pycore_bitutils.h"      // _Py_bswap32()
#include "pycore_bytesobject.h"   // _PyBytes_Find()
#include "pycore_ceval.h"         // _PyEval_AddPendingCall()
#include "pycore_code.h"          // _PyCode_GetTLBCFast()
#include "pycore_compile.h"       // _PyCompile_CodeGen()
#include "pycore_context.h"       // _PyContext_NewHamtForTests()
#include "pycore_fileutils.h"     // _Py_normpath()
#include "pycore_flowgraph.h"     // _PyCompile_OptimizeCfg()
#include "pycore_frame.h"         // _PyInterpreterFrame
#include "pycore_function.h"      // _PyFunction_GET_BUILTINS
#include "pycore_gc.h"            // _PyObject_GC_IS_TRACKED()
#include "pycore_gc_trace.h"      // _PyGC_TraceVerify()
#include "pycore_gc_span.h"       // stable coroutine storage witnesses
#include "pycore_hashtable.h"     // _Py_hashtable_new()
#include "pycore_import.h"        // _PyImport_ClearExtension()
#include "pycore_initconfig.h"    // _Py_GetConfigsAsDict()
#include "pycore_instruction_sequence.h"  // _PyInstructionSequence_New()
#include "pycore_instruments.h"  // monitoring storage and deinstrumentation
#include "pycore_interpframe.h"   // _PyFrame_GetFunction()
#include "pycore_ir.h"              // _PyIR_MakeWord(), _PyIR_SetHandler()
#include "pycore_lock.h"          // PyEvent_WaitTimed()
#include "pycore_object.h"        // _PyObject_IsFreed()
#include "pycore_object_deferred.h" // _PyObject_SetDeferredRefcount()
#include "pycore_opcode_metadata.h" // _PyOpcode_OpName
#include "pycore_pathconfig.h"    // _PyPathConfig_ClearGlobal()
#include "pycore_pyerrors.h"      // _PyErr_ChainExceptions1()
#include "pycore_pylifecycle.h"   // _PyInterpreterConfig_InitFromDict()
#include "pycore_pystate.h"       // _PyThreadState_GET()
#include "pycore_runtime.h"       // _PyRuntime
#include "pycore_runtime_structs.h" // _PY_NSMALLPOSINTS
#include "pycore_shape.h"         // _PyShape_Index()
#include "pycore_unicodeobject.h" // _PyUnicode_TransformDecimalAndSpaceToASCII()
#include "pycore_value.h"         // _PyThreadState_PushValueSpan()
#include "pycore_gc_walk.h"       // _PyGC_WalkStack()

#include "clinic/_testinternalcapi.c.h"

// Include test definitions from _testinternalcapi/
#include "_testinternalcapi/parts.h"

#if defined(HAVE_DLADDR) && !defined(__wasi__)
#  include <dlfcn.h>
#endif
#if defined(HAVE_EXECINFO_H)
#  include <execinfo.h>
#endif
#ifdef MS_WINDOWS
#  include <windows.h>
#  include <intrin.h>
#  include <winnt.h>
#  include <wchar.h>
#endif

#define MODULE_NAME "_testinternalcapi"


static const uintptr_t min_frame_pointer_addr = 0x1000;
#define MAX_UNWIND_FRAMES 200

#ifdef __s390x__
// Linux's s390 "Stack Frame Layout" table documents that z/Architecture
// backchain frames start with the backchain at offset 0 and store "saved r14
// of caller function" at offset 112.  The same document's register table
// identifies r14 as the return-address register, so this backchain unwinder
// reads the return address from fp + 112.
// https://www.kernel.org/doc/html/v5.3/s390/debugging390.html#stack-frame-layout
//
// This is only for Linux s390x backchain frames.  The s390x ELF ABI does not
// generally mandate where RA and FP are saved, or whether they are saved at all.
// https://sourceware.org/binutils/docs/sframe-spec.html#s390x
#  define S390X_FRAME_RETURN_ADDRESS_OFFSET 112
#endif

// The generic manual unwinder treats the frame pointer as a two-word record:
// fp[0] is the previous frame pointer and fp[1] is the return address.  That is
// not true for every architecture, even with frame pointers enabled, so these
// offsets describe the actual slots used by each supported frame layout.
#if defined(__arm__) && !defined(__thumb__) && !defined(__clang__)
// GCC ARM mode keeps the caller's fp one word below fp and the saved LR at
// fp[0], so the return address is not in the generic fp[1] slot.
#  define FRAME_POINTER_NEXT_OFFSET (-1)
#  define FRAME_POINTER_RETURN_OFFSET 0
#elif defined(__s390x__)
// s390x backchain frames keep the previous frame pointer at fp[0], but save the
// return-address register in the ABI register save area rather than fp[1].
#  define FRAME_POINTER_NEXT_OFFSET 0
#  define FRAME_POINTER_RETURN_OFFSET \
    (S390X_FRAME_RETURN_ADDRESS_OFFSET / (Py_ssize_t)sizeof(uintptr_t))
#elif defined(__powerpc64__) || defined(__ppc64__)
// ppc64le puts the return address at fp[2]; it saves the Condition Register
// in fp[1]. See:
// https://refspecs.linuxfoundation.org/ELF/ppc64/PPC-elf64abi-1.9.html#STACK
#  define FRAME_POINTER_NEXT_OFFSET 0
#  define FRAME_POINTER_RETURN_OFFSET 2
#elif defined(__riscv)
// RISC-V saves the return address at fp[-1], and the previous frame pointer at fp[-2].
// See: https://riscv-non-isa.github.io/riscv-elf-psabi-doc/#_frame_pointer_convention
#  define FRAME_POINTER_NEXT_OFFSET -2
#  define FRAME_POINTER_RETURN_OFFSET -1
#elif defined(__loongarch__)
// On LoongArch, the frame pointer is the caller's stack pointer.
// The saved frame pointer is stored at fp[-2], and the return
// address is stored at fp[-1].
#  define FRAME_POINTER_NEXT_OFFSET -2
#  define FRAME_POINTER_RETURN_OFFSET -1
#else
#  define FRAME_POINTER_NEXT_OFFSET 0
#  define FRAME_POINTER_RETURN_OFFSET 1
#endif


static PyObject *
_get_current_module(void)
{
    // We ensured it was imported in _run_script().
    PyObject *name = PyUnicode_FromString(MODULE_NAME);
    if (name == NULL) {
        return NULL;
    }
    PyObject *mod = PyImport_GetModule(name);
    Py_DECREF(name);
    if (mod == NULL) {
        return NULL;
    }
    assert(mod != Py_None);
    return mod;
}


/* module state *************************************************************/

typedef struct {
    PyObject *record_list;
} module_state;

static inline module_state *
get_module_state(PyObject *mod)
{
    assert(mod != NULL);
    module_state *state = PyModule_GetState(mod);
    assert(state != NULL);
    return state;
}

static int
traverse_module_state(module_state *state, visitproc visit, void *arg)
{
    Py_VISIT(state->record_list);
    return 0;
}

static int
clear_module_state(module_state *state)
{
    Py_CLEAR(state->record_list);
    return 0;
}


/* module functions *********************************************************/

/*[clinic input]
module _testinternalcapi
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=7bb583d8c9eb9a78]*/
static PyObject *
get_configs(PyObject *self, PyObject *Py_UNUSED(args))
{
    return _Py_GetConfigsAsDict();
}


static PyObject*
get_recursion_depth(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyThreadState *tstate = _PyThreadState_GET();

    return PyLong_FromLong(tstate->py_recursion_limit - tstate->py_recursion_remaining);
}


static PyObject*
get_c_recursion_remaining(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyThreadState *tstate = _PyThreadState_GET();
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
    int remaining = (int)((here_addr - _tstate->c_stack_soft_limit) / _PyOS_STACK_MARGIN_BYTES * 50);
    return PyLong_FromLong(remaining);
}

static PyObject*
get_stack_pointer(PyObject *self, PyObject *Py_UNUSED(args))
{
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    return PyLong_FromSize_t(here_addr);
}

static PyObject*
get_stack_margin(PyObject *self, PyObject *Py_UNUSED(args))
{
    return PyLong_FromSize_t(_PyOS_STACK_MARGIN_BYTES);
}

static PyObject *
test_stop_the_world(PyObject *self, PyObject *Py_UNUSED(args))
{
    Py_RETURN_NONE;
}

#ifdef MS_WINDOWS
static const char *
classify_address(uintptr_t addr)
{
    HMODULE module = NULL;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)addr,
            &module)) {
        wchar_t path[MAX_PATH];
        DWORD len = GetModuleFileNameW(module, path, Py_ARRAY_LENGTH(path));
        if (len > 0 && len < Py_ARRAY_LENGTH(path)) {
            const wchar_t *base = wcsrchr(path, L'\\');
            base = base ? base + 1 : path;
            if (_wcsnicmp(base, L"python", 6) == 0) {
                return "python";
            }
            return "other";
        }
        /* Module resolved but path unavailable. */
        return "other";
    }
    return "other";
}
#elif defined(HAVE_DLADDR) && !defined(__wasi__)
static const char *
classify_address(uintptr_t addr)
{
    Dl_info info;
    if (dladdr((void *)addr, &info) != 0
        && info.dli_fname != NULL
        && info.dli_fname[0] != '\0') {
        const char *base = strrchr(info.dli_fname, '/');
        base = base ? base + 1 : info.dli_fname;
        if (strncmp(base, "python", 6) == 0) {
            return "python";
        }
#ifdef __CYGWIN__
        // Match Cygwin "cygpython3.16.dll"
        if (strncmp(base, "cygpython", 9) == 0) {
            return "python";
        }
#else
        // Match "libpython3.15.so.1.0"
        if (strncmp(base, "libpython", 9) == 0) {
            return "python";
        }
#endif
        return "other";
    }
    return "other";
}
#else
static const char *
classify_address(uintptr_t Py_UNUSED(addr))
{
    return "other";
}
#endif

static PyObject *
classify_stack_addresses(PyObject *self, PyObject *args)
{
    PyObject *seq = NULL;

    if (!PyArg_ParseTuple(args, "O:classify_stack_addresses", &seq)) {
        return NULL;
    }
    PyObject *fast = PySequence_Fast(seq, "addresses must be iterable");
    if (fast == NULL) {
        return NULL;
    }
    Py_ssize_t n = PySequence_Fast_GET_SIZE(fast);
    PyObject *labels = PyList_New(n);
    if (labels == NULL) {
        Py_DECREF(fast);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < n; i++) {
        unsigned long long value = PyLong_AsUnsignedLongLong(
            PySequence_Fast_GET_ITEM(fast, i));
        if (PyErr_Occurred()) {
            Py_DECREF(labels);
            Py_DECREF(fast);
            return NULL;
        }
        const char *label = classify_address((uintptr_t)value);
        PyObject *label_obj = PyUnicode_FromString(label);
        if (label_obj == NULL) {
            Py_DECREF(labels);
            Py_DECREF(fast);
            return NULL;
        }
        PyList_SET_ITEM(labels, i, label_obj);
    }
    Py_DECREF(fast);
    return labels;
}

static int
stack_address_is_valid(uintptr_t addr, uintptr_t stack_min, uintptr_t stack_max)
{
    if (addr < min_frame_pointer_addr) {
        return 0;
    }
    if (stack_min != 0 && (addr < stack_min || addr >= stack_max)) {
        return 0;
    }
    return 1;
}

static int
frame_pointer_slot_is_valid(uintptr_t *frame_pointer, Py_ssize_t offset,
                            uintptr_t stack_min, uintptr_t stack_max)
{
    uintptr_t fp_addr = (uintptr_t)frame_pointer;
    uintptr_t slot_addr;
    uintptr_t delta = (uintptr_t)Py_ABS(offset) * sizeof(uintptr_t);
    if (offset < 0) {
        if (fp_addr < delta) {
            return 0;
        }
        slot_addr = fp_addr - delta;
    }
    else {
        if (fp_addr > UINTPTR_MAX - delta) {
            return 0;
        }
        slot_addr = fp_addr + delta;
    }
    if (!stack_address_is_valid(slot_addr, stack_min, stack_max)) {
        return 0;
    }
    if (stack_max != 0) {
        if (slot_addr > UINTPTR_MAX - sizeof(uintptr_t)) {
            return 0;
        }
        if (slot_addr + sizeof(uintptr_t) > stack_max) {
            return 0;
        }
    }
    return 1;
}

static int
next_frame_pointer_is_valid(uintptr_t *frame_pointer, uintptr_t *next_fp,
                            uintptr_t stack_min, uintptr_t stack_max)
{
    uintptr_t fp_addr = (uintptr_t)frame_pointer;
    uintptr_t next_addr = (uintptr_t)next_fp;
    if (!stack_address_is_valid(next_addr, stack_min, stack_max)) {
        return 0;
    }
    if ((next_addr % sizeof(uintptr_t)) != 0) {
        return 0;
    }
#if _Py_STACK_GROWS_DOWN
    return next_addr > fp_addr;
#else
    return next_addr < fp_addr;
#endif
}

static PyObject * _Py_NO_SANITIZE_MEMORY
manual_unwind_from_fp(uintptr_t *frame_pointer)
{
    uintptr_t stack_min = 0;
    uintptr_t stack_max = 0;

#ifdef __s390x__
    Py_BUILD_ASSERT(S390X_FRAME_RETURN_ADDRESS_OFFSET % sizeof(uintptr_t) == 0);
#endif

    if (frame_pointer == NULL) {
        return PyList_New(0);
    }

    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL) {
        _PyThreadStateImpl *tstate_impl = (_PyThreadStateImpl *)tstate;
#if _Py_STACK_GROWS_DOWN
        stack_min = tstate_impl->c_stack_hard_limit;
        stack_max = tstate_impl->c_stack_top;
#else
        stack_min = tstate_impl->c_stack_top;
        stack_max = tstate_impl->c_stack_hard_limit;
#endif
    }

    PyObject *result = PyList_New(0);
    if (result == NULL) {
        return NULL;
    }

    Py_ssize_t depth = 0;
    while (frame_pointer != NULL) {
        uintptr_t fp_addr = (uintptr_t)frame_pointer;
        if ((fp_addr % sizeof(uintptr_t)) != 0) {
            break;
        }
        if (depth >= MAX_UNWIND_FRAMES) {
            Py_DECREF(result);
            PyErr_Format(
                PyExc_RuntimeError,
                "manual frame pointer unwind returned more than %d frames",
                MAX_UNWIND_FRAMES);
            return NULL;
        }
        if (!stack_address_is_valid(fp_addr, stack_min, stack_max)) {
            break;
        }
        if (!frame_pointer_slot_is_valid(frame_pointer,
                                         FRAME_POINTER_NEXT_OFFSET,
                                         stack_min, stack_max)) {
            break;
        }
        if (!frame_pointer_slot_is_valid(frame_pointer,
                                         FRAME_POINTER_RETURN_OFFSET,
                                         stack_min, stack_max)) {
            break;
        }
        uintptr_t *next_fp = (uintptr_t *)frame_pointer[FRAME_POINTER_NEXT_OFFSET];
        uintptr_t return_addr = frame_pointer[FRAME_POINTER_RETURN_OFFSET];

        PyObject *addr_obj = PyLong_FromUnsignedLongLong(return_addr);
        if (addr_obj == NULL) {
            Py_DECREF(result);
            return NULL;
        }
        if (PyList_Append(result, addr_obj) < 0) {
            Py_DECREF(addr_obj);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(addr_obj);
        depth++;

        if (!next_frame_pointer_is_valid(frame_pointer, next_fp,
                                         stack_min, stack_max)) {
            break;
        }
        frame_pointer = next_fp;
    }

    return result;
}

#if defined(HAVE_EXECINFO_H) && defined(HAVE_BACKTRACE)
static PyObject *
gnu_backtrace_unwind(PyObject *self, PyObject *Py_UNUSED(args))
{
    void *addresses[MAX_UNWIND_FRAMES + 1];
    int frame_count = backtrace(addresses, (int)Py_ARRAY_LENGTH(addresses));
    if (frame_count < 0) {
        PyErr_SetString(PyExc_RuntimeError, "backtrace() failed");
        return NULL;
    }
    if (frame_count > MAX_UNWIND_FRAMES) {
        PyErr_Format(
            PyExc_RuntimeError,
            "backtrace() returned more than %d frames",
            MAX_UNWIND_FRAMES);
        return NULL;
    }

    PyObject *result = PyList_New(frame_count);
    if (result == NULL) {
        return NULL;
    }
    for (int i = 0; i < frame_count; i++) {
        PyObject *addr_obj = PyLong_FromUnsignedLongLong((uintptr_t)addresses[i]);
        if (addr_obj == NULL) {
            Py_DECREF(result);
            return NULL;
        }
        PyList_SET_ITEM(result, i, addr_obj);
    }
    return result;
}
#else
static PyObject *
gnu_backtrace_unwind(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyErr_SetString(PyExc_RuntimeError,
                    "gnu_backtrace_unwind is not supported on this platform");
    return NULL;
}
#endif

#if defined(__GNUC__) || defined(__clang__)
static PyObject *
manual_frame_pointer_unwind(PyObject *self, PyObject *args)
{
    uintptr_t *frame_pointer = (uintptr_t *)__builtin_frame_address(0);
    return manual_unwind_from_fp(frame_pointer);
}
#elif defined(MS_WINDOWS) && defined(_M_ARM64)
static PyObject *
manual_frame_pointer_unwind(PyObject *self, PyObject *args)
{
    CONTEXT ctx;
    uintptr_t *frame_pointer = NULL;

    RtlCaptureContext(&ctx);
    frame_pointer = (uintptr_t *)ctx.Fp;
    return manual_unwind_from_fp(frame_pointer);
}
#else
static PyObject *
manual_frame_pointer_unwind(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyErr_SetString(PyExc_RuntimeError,
                    "manual_frame_pointer_unwind is not supported on this platform");
    return NULL;
}
#endif

static PyObject*
test_bswap(PyObject *self, PyObject *Py_UNUSED(args))
{
    uint16_t u16 = _Py_bswap16(UINT16_C(0x3412));
    if (u16 != UINT16_C(0x1234)) {
        PyErr_Format(PyExc_AssertionError,
                     "_Py_bswap16(0x3412) returns %d", u16);
        return NULL;
    }

    uint32_t u32 = _Py_bswap32(UINT32_C(0x78563412));
    if (u32 != UINT32_C(0x12345678)) {
        PyErr_Format(PyExc_AssertionError,
                     "_Py_bswap32(0x78563412) returns %u", u32);
        return NULL;
    }

    uint64_t u64 = _Py_bswap64(UINT64_C(0xEFCDAB9078563412));
    if (u64 != UINT64_C(0x1234567890ABCDEF)) {
        PyErr_Format(PyExc_AssertionError,
                     "_Py_bswap64(0xEFCDAB9078563412) returns %llu", u64);
        return NULL;
    }

    Py_RETURN_NONE;
}


static int
check_popcount(uint32_t x, int expected)
{
    // Use volatile to prevent the compiler to optimize out the whole test
    volatile uint32_t u = x;
    int bits = _Py_popcount32(u);
    if (bits != expected) {
        PyErr_Format(PyExc_AssertionError,
                     "_Py_popcount32(%lu) returns %i, expected %i",
                     (unsigned long)x, bits, expected);
        return -1;
    }
    return 0;
}


static PyObject*
test_popcount(PyObject *self, PyObject *Py_UNUSED(args))
{
#define CHECK(X, RESULT) \
    do { \
        if (check_popcount(X, RESULT) < 0) { \
            return NULL; \
        } \
    } while (0)

    CHECK(0, 0);
    CHECK(1, 1);
    CHECK(0x08080808, 4);
    CHECK(0x10000001, 2);
    CHECK(0x10101010, 4);
    CHECK(0x10204080, 4);
    CHECK(0xDEADCAFE, 22);
    CHECK(0xFFFFFFFF, 32);
    Py_RETURN_NONE;

#undef CHECK
}


static int
check_bit_length(unsigned long x, int expected)
{
    // Use volatile to prevent the compiler to optimize out the whole test
    volatile unsigned long u = x;
    int len = _Py_bit_length(u);
    if (len != expected) {
        PyErr_Format(PyExc_AssertionError,
                     "_Py_bit_length(%lu) returns %i, expected %i",
                     x, len, expected);
        return -1;
    }
    return 0;
}


static PyObject*
test_bit_length(PyObject *self, PyObject *Py_UNUSED(args))
{
#define CHECK(X, RESULT) \
    do { \
        if (check_bit_length(X, RESULT) < 0) { \
            return NULL; \
        } \
    } while (0)

    CHECK(0, 0);
    CHECK(1, 1);
    CHECK(0x1000, 13);
    CHECK(0x1234, 13);
    CHECK(0x54321, 19);
    CHECK(0x7FFFFFFF, 31);
    CHECK(0xFFFFFFFF, 32);
    Py_RETURN_NONE;

#undef CHECK
}


#define TO_PTR(ch) ((void*)(uintptr_t)ch)
#define FROM_PTR(ptr) ((uintptr_t)ptr)
#define VALUE(key) (1 + ((int)(key) - 'a'))

static Py_uhash_t
hash_char(const void *key)
{
    char ch = (char)FROM_PTR(key);
    return ch;
}


static int
hashtable_cb(_Py_hashtable_t *table,
             const void *key_ptr, const void *value_ptr,
             void *user_data)
{
    int *count = (int *)user_data;
    char key = (char)FROM_PTR(key_ptr);
    int value = (int)FROM_PTR(value_ptr);
    assert(value == VALUE(key));
    *count += 1;
    return 0;
}


static PyObject*
test_hashtable(PyObject *self, PyObject *Py_UNUSED(args))
{
    _Py_hashtable_t *table = _Py_hashtable_new(hash_char,
                                               _Py_hashtable_compare_direct);
    if (table == NULL) {
        return PyErr_NoMemory();
    }

    // Using an newly allocated table must not crash
    assert(table->nentries == 0);
    assert(table->nbuckets > 0);
    assert(_Py_hashtable_get(table, TO_PTR('x')) == NULL);

    // Test _Py_hashtable_set()
    char key;
    for (key='a'; key <= 'z'; key++) {
        int value = VALUE(key);
        if (_Py_hashtable_set(table, TO_PTR(key), TO_PTR(value)) < 0) {
            _Py_hashtable_destroy(table);
            return PyErr_NoMemory();
        }
    }
    assert(table->nentries == 26);
    assert(table->nbuckets > table->nentries);

    // Test _Py_hashtable_get_entry()
    for (key='a'; key <= 'z'; key++) {
        _Py_hashtable_entry_t *entry = _Py_hashtable_get_entry(table, TO_PTR(key));
        assert(entry != NULL);
        assert(entry->key == TO_PTR(key));
        assert(entry->value == TO_PTR(VALUE(key)));
    }

    // Test _Py_hashtable_get()
    for (key='a'; key <= 'z'; key++) {
        void *value_ptr = _Py_hashtable_get(table, TO_PTR(key));
        assert((int)FROM_PTR(value_ptr) == VALUE(key));
    }

    // Test _Py_hashtable_steal()
    key = 'p';
    void *value_ptr = _Py_hashtable_steal(table, TO_PTR(key));
    assert((int)FROM_PTR(value_ptr) == VALUE(key));
    assert(table->nentries == 25);
    assert(_Py_hashtable_get_entry(table, TO_PTR(key)) == NULL);

    // Test _Py_hashtable_foreach()
    int count = 0;
    int res = _Py_hashtable_foreach(table, hashtable_cb, &count);
    assert(res == 0);
    assert(count == 25);

    // Test _Py_hashtable_clear()
    _Py_hashtable_clear(table);
    assert(table->nentries == 0);
    assert(table->nbuckets > 0);
    assert(_Py_hashtable_get(table, TO_PTR('x')) == NULL);

    _Py_hashtable_destroy(table);
    Py_RETURN_NONE;
}


static PyObject *
test_reset_path_config(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(arg))
{
    _PyPathConfig_ClearGlobal();
    Py_RETURN_NONE;
}


static int
check_edit_cost(const char *a, const char *b, Py_ssize_t expected)
{
    int ret = -1;
    PyObject *a_obj = NULL;
    PyObject *b_obj = NULL;

    a_obj = PyUnicode_FromString(a);
    if (a_obj == NULL) {
        goto exit;
    }
    b_obj = PyUnicode_FromString(b);
    if (b_obj == NULL) {
        goto exit;
    }
    Py_ssize_t result = _Py_UTF8_Edit_Cost(a_obj, b_obj, -1);
    if (result != expected) {
        PyErr_Format(PyExc_AssertionError,
                     "Edit cost from '%s' to '%s' returns %zd, expected %zd",
                     a, b, result, expected);
        goto exit;
    }
    // Check that smaller max_edits thresholds are exceeded.
    Py_ssize_t max_edits = result;
    while (max_edits > 0) {
        max_edits /= 2;
        Py_ssize_t result2 = _Py_UTF8_Edit_Cost(a_obj, b_obj, max_edits);
        if (result2 <= max_edits) {
            PyErr_Format(PyExc_AssertionError,
                         "Edit cost from '%s' to '%s' (threshold %zd) "
                         "returns %zd, expected greater than %zd",
                         a, b, max_edits, result2, max_edits);
            goto exit;
        }
    }
    // Check that bigger max_edits thresholds don't change anything
    Py_ssize_t result3 = _Py_UTF8_Edit_Cost(a_obj, b_obj, result * 2 + 1);
    if (result3 != result) {
        PyErr_Format(PyExc_AssertionError,
                     "Edit cost from '%s' to '%s' (threshold %zd) "
                     "returns %zd, expected %zd",
                     a, b, result * 2, result3, result);
        goto exit;
    }
    ret = 0;
exit:
    Py_XDECREF(a_obj);
    Py_XDECREF(b_obj);
    return ret;
}

static PyObject *
test_edit_cost(PyObject *self, PyObject *Py_UNUSED(args))
{
    #define CHECK(a, b, n) do {              \
        if (check_edit_cost(a, b, n) < 0) {  \
            return NULL;                     \
        }                                    \
    } while (0)                              \

    CHECK("", "", 0);
    CHECK("", "a", 2);
    CHECK("a", "A", 1);
    CHECK("Apple", "Aple", 2);
    CHECK("Banana", "B@n@n@", 6);
    CHECK("Cherry", "Cherry!", 2);
    CHECK("---0---", "------", 2);
    CHECK("abc", "y", 6);
    CHECK("aa", "bb", 4);
    CHECK("aaaaa", "AAAAA", 5);
    CHECK("wxyz", "wXyZ", 2);
    CHECK("wxyz", "wXyZ123", 8);
    CHECK("Python", "Java", 12);
    CHECK("Java", "C#", 8);
    CHECK("AbstractFoobarManager", "abstract_foobar_manager", 3+2*2);
    CHECK("CPython", "PyPy", 10);
    CHECK("CPython", "pypy", 11);
    CHECK("AttributeError", "AttributeErrop", 2);
    CHECK("AttributeError", "AttributeErrorTests", 10);

    #undef CHECK
    Py_RETURN_NONE;
}


static int
check_bytes_find(const char *haystack0, const char *needle0,
                 Py_ssize_t offset, Py_ssize_t expected)
{
    Py_ssize_t len_haystack = strlen(haystack0);
    Py_ssize_t len_needle = strlen(needle0);
    Py_ssize_t result_1 = _PyBytes_Find(haystack0, len_haystack,
                                        needle0, len_needle, offset);
    if (result_1 != expected) {
        PyErr_Format(PyExc_AssertionError,
                    "Incorrect result_1: '%s' in '%s' (offset=%zd)",
                    needle0, haystack0, offset);
        return -1;
    }
    // Allocate new buffer with no NULL terminator.
    char *haystack = PyMem_Malloc(len_haystack);
    if (haystack == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    char *needle = PyMem_Malloc(len_needle);
    if (needle == NULL) {
        PyMem_Free(haystack);
        PyErr_NoMemory();
        return -1;
    }
    memcpy(haystack, haystack0, len_haystack);
    memcpy(needle, needle0, len_needle);
    Py_ssize_t result_2 = _PyBytes_Find(haystack, len_haystack,
                                        needle, len_needle, offset);
    PyMem_Free(haystack);
    PyMem_Free(needle);
    if (result_2 != expected) {
        PyErr_Format(PyExc_AssertionError,
                    "Incorrect result_2: '%s' in '%s' (offset=%zd)",
                    needle0, haystack0, offset);
        return -1;
    }
    return 0;
}

static int
check_bytes_find_large(Py_ssize_t len_haystack, Py_ssize_t len_needle,
                       const char *needle)
{
    char *zeros = PyMem_RawCalloc(len_haystack, 1);
    if (zeros == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    Py_ssize_t res = _PyBytes_Find(zeros, len_haystack, needle, len_needle, 0);
    PyMem_RawFree(zeros);
    if (res != -1) {
        PyErr_Format(PyExc_AssertionError,
                    "check_bytes_find_large(%zd, %zd) found %zd",
                    len_haystack, len_needle, res);
        return -1;
    }
    return 0;
}

static PyObject *
test_bytes_find(PyObject *self, PyObject *Py_UNUSED(args))
{
    #define CHECK(H, N, O, E) do {               \
        if (check_bytes_find(H, N, O, E) < 0) {  \
            return NULL;                         \
        }                                        \
    } while (0)

    CHECK("", "", 0, 0);
    CHECK("Python", "", 0, 0);
    CHECK("Python", "", 3, 3);
    CHECK("Python", "", 6, 6);
    CHECK("Python", "yth", 0, 1);
    CHECK("ython", "yth", 1, 1);
    CHECK("thon", "yth", 2, -1);
    CHECK("Python", "thon", 0, 2);
    CHECK("ython", "thon", 1, 2);
    CHECK("thon", "thon", 2, 2);
    CHECK("hon", "thon", 3, -1);
    CHECK("Pytho", "zz", 0, -1);
    CHECK("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "ab", 0, -1);
    CHECK("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "ba", 0, -1);
    CHECK("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "bb", 0, -1);
    CHECK("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab", "ab", 0, 30);
    CHECK("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaba", "ba", 0, 30);
    CHECK("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaabb", "bb", 0, 30);
    #undef CHECK

    // Hunt for segfaults
    // n, m chosen here so that (n - m) % (m + 1) == 0
    // This would make default_find in fastsearch.h access haystack[n].
    if (check_bytes_find_large(2048, 2, "ab") < 0) {
        return NULL;
    }
    if (check_bytes_find_large(4096, 16, "0123456789abcdef") < 0) {
        return NULL;
    }
    if (check_bytes_find_large(8192, 2, "ab") < 0) {
        return NULL;
    }
    if (check_bytes_find_large(16384, 4, "abcd") < 0) {
        return NULL;
    }
    if (check_bytes_find_large(32768, 2, "ab") < 0) {
        return NULL;
    }
    Py_RETURN_NONE;
}


static PyValue
normalize_path(PyObject *self, PyValue arg)
{
    PyObject *filename = PyValue_Object(arg);
    if (filename == NULL) {
        return PyValue_NULL;
    }
    Py_ssize_t size = -1;
    wchar_t *encoded = PyUnicode_AsWideCharString(filename, &size);
    if (encoded == NULL) {
        return PyValue_NULL;
    }

    PyObject *result = PyUnicode_FromWideChar(_Py_normpath(encoded, size), -1);
    PyMem_Free(encoded);

    return PyValue_FromResult(result);
}

static PyObject *
get_getpath_codeobject(PyObject *self, PyObject *Py_UNUSED(args)) {
    return _Py_Get_Getpath_CodeObject();
}


// Test _Py_EncodeLocale()
static PyObject *
encode_locale(PyObject *self, PyObject *args)
{
    PyObject *unicode;
    int current_locale = 0;
    PyObject *res = NULL;
    const char *errors = NULL;

    if (!PyArg_ParseTuple(args, "U|is", &unicode, &current_locale, &errors)) {
        return NULL;
    }

    // Accept embedded null characters
    Py_ssize_t unused_wlen;
    wchar_t *wstr = PyUnicode_AsWideCharString(unicode, &unused_wlen);
    if (wstr == NULL) {
        return NULL;
    }
    _Py_error_handler error_handler = _Py_GetErrorHandler(errors);

    const char *str_canary = (const char*)0x1234;
    char *str = (char*)str_canary;
    size_t error_pos_canary = (size_t)-123;
    size_t error_pos = error_pos_canary;
    const size_t output_length_canary = (size_t)-456;
    size_t output_length = output_length_canary;
    int ret = _Py_EncodeLocale(wstr,
                               &str, &output_length, &error_pos,
                               current_locale, error_handler);
    PyMem_Free(wstr);

    switch(ret) {
    case 0:
        assert(str != NULL && str != str_canary);
        assert(output_length != output_length_canary);
        assert(error_pos == error_pos_canary);
        res = PyBytes_FromStringAndSize(str, output_length);
        PyMem_RawFree(str);
        break;
    case _Py_CODEC_MEMORY_ERROR:
        assert(str == NULL);
        assert(output_length == 0);
        assert(error_pos == 0);
        PyErr_NoMemory();
        break;
    case _Py_CODEC_ENCODE_ERROR:
        assert(str == NULL);
        assert(output_length == 0);
        assert(error_pos != error_pos_canary);
        PyErr_Format(PyExc_RuntimeError, "encode error: pos=%zu", error_pos);
        break;
    case _Py_CODEC_UNSUPPORTED_ERROR_HANDLER:
        assert(str == NULL);
        assert(output_length == 0);
        assert(error_pos == 0);
        PyErr_SetString(PyExc_ValueError, "unsupported error handler");
        break;
    default:
        PyErr_SetString(PyExc_SystemError, "unknown error code");
        break;
    }
    return res;
}


// Test _Py_DecodeLocale()
static PyObject *
decode_locale(PyObject *self, PyObject *args)
{
    char *str;
    Py_ssize_t unused_len;
    int current_locale = 0;
    PyObject *res = NULL;
    const char *errors = NULL;
    // Accept embedded null bytes in str
    if (!PyArg_ParseTuple(args, "y#|is",
                          &str, &unused_len, &current_locale, &errors)) {
        return NULL;
    }
    _Py_error_handler error_handler = _Py_GetErrorHandler(errors);

    const wchar_t *wstr_canary = (const wchar_t*)0x12345;
    wchar_t *wstr = (wchar_t*)wstr_canary;
    const size_t wlen_canary = (size_t)-123;
    size_t wlen = wlen_canary;
    int ret = _Py_DecodeLocale(str, &wstr, &wlen,
                               current_locale, error_handler);

    switch(ret) {
    case 0:
        assert(wstr != NULL && wstr != wstr_canary);
        assert(wlen != wlen_canary);
        res = PyUnicode_FromWideChar(wstr, wlen);
        PyMem_RawFree(wstr);
        break;
    case _Py_CODEC_MEMORY_ERROR:
        assert(wstr == NULL);
        assert(wlen == 0);
        PyErr_NoMemory();
        break;
    case _Py_CODEC_DECODE_ERROR:
        assert(wstr == NULL);
        assert(wlen != wlen_canary);
        PyErr_Format(PyExc_RuntimeError, "decode error: pos=%zu", wlen);
        break;
    case _Py_CODEC_UNSUPPORTED_ERROR_HANDLER:
        assert(wstr == NULL);
        assert(wlen == 0);
        PyErr_SetString(PyExc_ValueError, "unsupported error handler");
        break;
    default:
        PyErr_SetString(PyExc_SystemError, "unknown error code");
        break;
    }
    return res;
}

static PyObject *
set_eval_frame_default(PyObject *self, PyObject *Py_UNUSED(args))
{
    module_state *state = get_module_state(self);
    _PyInterpreterState_SetEvalFrameFunc(_PyInterpreterState_GET(), NULL);
    Py_CLEAR(state->record_list);
    Py_RETURN_NONE;
}

static PyValue
record_eval(PyThreadState *tstate, struct _PyInterpreterFrame *f, int exc)
{
    if (PyValue_Type(f->f_funcobj) == &PyFunction_Type) {
        PyFunctionObject *func = _PyFrame_GetFunction(f);
        PyObject *module = _get_current_module();
        assert(module != NULL);
        module_state *state = get_module_state(module);
        Py_DECREF(module);
        int res = PyList_Append(state->record_list,
                                FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_name));
        if (res < 0) {
            return PyValue_NULL;
        }
    }
    return _PyEval_EvalFrameDefault(tstate, f, exc);
}


static PyValue
set_eval_frame_record(PyObject *self, PyValue arg)
{
    PyObject *list = PyValue_Object(arg);
    if (list == NULL) {
        return PyValue_NULL;
    }
    module_state *state = get_module_state(self);
    if (!PyList_Check(list)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a list");
        return PyValue_NULL;
    }
    Py_XSETREF(state->record_list, Py_NewRef(list));
    _PyInterpreterState_SetEvalFrameFunc(_PyInterpreterState_GET(), record_eval);
    return PyValue_FromObject(Py_None);
}

// Defined in interpreter.c
extern PyValue
Test_EvalFrame(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag);
extern int Test_EvalFrame_Resumes, Test_EvalFrame_Loads;

static PyObject *
get_eval_frame_stats(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyObject *res = PyDict_New();
    if (res == NULL) {
        return NULL;
    }
    PyObject *resumes = PyLong_FromLong(Test_EvalFrame_Resumes);
    if (resumes == NULL || PyDict_SetItemString(res, "resumes", resumes) < 0) {
        Py_XDECREF(resumes);
        Py_DECREF(res);
        return NULL;
    }
    Py_DECREF(resumes);
    PyObject *loads = PyLong_FromLong(Test_EvalFrame_Loads);
    if (loads == NULL || PyDict_SetItemString(res, "loads", loads) < 0) {
        Py_XDECREF(loads);
        Py_DECREF(res);
        return NULL;
    }
    Py_DECREF(loads);
    Test_EvalFrame_Resumes = Test_EvalFrame_Loads = 0;
    return res;
}

static PyValue
record_eval_interp(PyThreadState *tstate, struct _PyInterpreterFrame *f, int exc)
{
    if (PyValue_Type(f->f_funcobj) == &PyFunction_Type) {
        PyFunctionObject *func = _PyFrame_GetFunction(f);
        PyObject *module = _get_current_module();
        assert(module != NULL);
        module_state *state = get_module_state(module);
        Py_DECREF(module);
        int res = PyList_Append(state->record_list,
                                FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_name));
        if (res < 0) {
            return PyValue_NULL;
        }
    }

    return Test_EvalFrame(tstate, f, exc);
}

static PyObject *
set_eval_frame_interp(PyObject *self, PyObject *args)
{
    if (PyTuple_GET_SIZE(args) == 1) {
        module_state *state = get_module_state(self);
        PyObject *list = PyTuple_GET_ITEM(args, 0);
        if (!PyList_Check(list)) {
            PyErr_SetString(PyExc_TypeError, "argument must be a list");
            return NULL;
        }
        Py_XSETREF(state->record_list, Py_NewRef(list));
        _PyInterpreterState_SetEvalFrameFunc(_PyInterpreterState_GET(), record_eval_interp);
        _PyInterpreterState_SetEvalFrameAllowSpecialization(_PyInterpreterState_GET(), 1);
    } else {
        _PyInterpreterState_SetEvalFrameFunc(_PyInterpreterState_GET(), Test_EvalFrame);
        _PyInterpreterState_SetEvalFrameAllowSpecialization(_PyInterpreterState_GET(), 1);
    }

    Py_RETURN_NONE;
}

static PyObject *
is_specialization_enabled(PyObject *self, PyObject *Py_UNUSED(args))
{
    return PyBool_FromLong(
        _PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()));
}

/*[clinic input]

_testinternalcapi.compiler_cleandoc -> object

    doc: unicode

C implementation of inspect.cleandoc().
[clinic start generated code]*/

static PyObject *
_testinternalcapi_compiler_cleandoc_impl(PyObject *module, PyObject *doc)
/*[clinic end generated code: output=2dd203a80feff5bc input=2de03fab931d9cdc]*/
{
    return _PyCompile_CleanDoc(doc);
}

/*[clinic input]

_testinternalcapi.new_instruction_sequence -> object

Return a new, empty InstructionSequence.
[clinic start generated code]*/

static PyObject *
_testinternalcapi_new_instruction_sequence_impl(PyObject *module)
/*[clinic end generated code: output=ea4243fddb9057fd input=1dec2591b173be83]*/
{
    return _PyInstructionSequence_New();
}

/*[clinic input]

_testinternalcapi.compiler_codegen -> object

  ast: object
  filename: object
  optimize: int
  compile_mode: int = 0

Apply compiler code generation to an AST.

Return (instruction_sequence, metadata).  metadata maps "argcount",
"posonlyargcount", "kwonlyargcount" to ints and "consts" to the list of
constants in LOAD_CONST index order (for use with optimize_cfg).
[clinic start generated code]*/

static PyObject *
_testinternalcapi_compiler_codegen_impl(PyObject *module, PyObject *ast,
                                        PyObject *filename, int optimize,
                                        int compile_mode)
/*[clinic end generated code: output=40a68f6e13951cc8 input=e0c65e5c80efe30e]*/
{
    PyCompilerFlags *flags = NULL;
    return _PyCompile_CodeGen(ast, filename, flags, optimize, compile_mode);
}


/*[clinic input]

_testinternalcapi.optimize_cfg -> object

  instructions: object
  consts: object
  nlocals: int

Apply compiler optimizations to an instruction list.

consts must be a list aligned with LOAD_CONST opargs (the "consts" entry
from the metadata dict returned by compiler_codegen for the same unit).
[clinic start generated code]*/

static PyObject *
_testinternalcapi_optimize_cfg_impl(PyObject *module, PyObject *instructions,
                                    PyObject *consts, int nlocals)
/*[clinic end generated code: output=57c53c3a3dfd1df0 input=905c3d935e063b27]*/
{
    return _PyCompile_OptimizeCfg(instructions, consts, nlocals);
}

static int
get_nonnegative_int_from_dict(PyObject *dict, const char *key) {
    PyObject *obj = PyDict_GetItemString(dict, key);
    if (obj == NULL) {
        return -1;
    }
    return PyLong_AsLong(obj);
}

/*[clinic input]

_testinternalcapi.assemble_code_object -> object

  filename: object
  instructions: object
  metadata: object

Create a code object for the given instructions.
[clinic start generated code]*/

static PyObject *
_testinternalcapi_assemble_code_object_impl(PyObject *module,
                                            PyObject *filename,
                                            PyObject *instructions,
                                            PyObject *metadata)
/*[clinic end generated code: output=38003dc16a930f48 input=e713ad77f08fb3a8]*/

{
    assert(PyDict_Check(metadata));
    _PyCompile_CodeUnitMetadata umd;

    umd.u_name = PyDict_GetItemString(metadata, "name");
    umd.u_qualname = PyDict_GetItemString(metadata, "qualname");

    assert(PyUnicode_Check(umd.u_name));
    assert(PyUnicode_Check(umd.u_qualname));

    umd.u_consts = PyDict_GetItemString(metadata, "consts");
    umd.u_names = PyDict_GetItemString(metadata, "names");
    umd.u_varnames = PyDict_GetItemString(metadata, "varnames");
    umd.u_cellvars = PyDict_GetItemString(metadata, "cellvars");
    umd.u_freevars = PyDict_GetItemString(metadata, "freevars");
    umd.u_fasthidden = PyDict_GetItemString(metadata, "fasthidden");
    if (umd.u_fasthidden == Py_None) {
        umd.u_fasthidden = NULL;
    }

    assert(PyDict_Check(umd.u_consts));
    assert(PyDict_Check(umd.u_names));
    assert(PyDict_Check(umd.u_varnames));
    assert(PyDict_Check(umd.u_cellvars));
    assert(PyDict_Check(umd.u_freevars));
    assert(umd.u_fasthidden == NULL || PySet_Check(umd.u_fasthidden));

    umd.u_argcount = get_nonnegative_int_from_dict(metadata, "argcount");
    umd.u_posonlyargcount = get_nonnegative_int_from_dict(metadata, "posonlyargcount");
    umd.u_kwonlyargcount = get_nonnegative_int_from_dict(metadata, "kwonlyargcount");
    umd.u_firstlineno = get_nonnegative_int_from_dict(metadata, "firstlineno");

    assert(umd.u_argcount >= 0);
    assert(umd.u_posonlyargcount >= 0);
    assert(umd.u_kwonlyargcount >= 0);
    assert(umd.u_firstlineno >= 0);

    return (PyObject*)_PyCompile_Assemble(&umd, filename, instructions);
}


// Maybe this could be replaced by get_interpreter_config()?
static PyObject *
get_interp_settings(PyObject *self, PyObject *args)
{
    int interpid = -1;
    if (!PyArg_ParseTuple(args, "|i:get_interp_settings", &interpid)) {
        return NULL;
    }

    PyInterpreterState *interp = NULL;
    if (interpid < 0) {
        PyThreadState *tstate = _PyThreadState_GET();
        interp = tstate ? tstate->interp : _PyInterpreterState_Main();
    }
    else if (interpid == 0) {
        interp = _PyInterpreterState_Main();
    }
    else {
        PyErr_Format(PyExc_NotImplementedError,
                     "%d", interpid);
        return NULL;
    }
    assert(interp != NULL);

    PyObject *settings = PyDict_New();
    if (settings == NULL) {
        return NULL;
    }

    /* Add the feature flags. */
    PyObject *flags = PyLong_FromUnsignedLong(interp->feature_flags);
    if (flags == NULL) {
        Py_DECREF(settings);
        return NULL;
    }
    int res = PyDict_SetItemString(settings, "feature_flags", flags);
    Py_DECREF(flags);
    if (res != 0) {
        Py_DECREF(settings);
        return NULL;
    }

    /* "own GIL" */
    PyObject *own_gil = interp->ceval.own_gil ? Py_True : Py_False;
    if (PyDict_SetItemString(settings, "own_gil", own_gil) != 0) {
        Py_DECREF(settings);
        return NULL;
    }

    return settings;
}


static PyObject *
clear_extension(PyObject *self, PyObject *args)
{
    PyObject *name = NULL, *filename = NULL;
    if (!PyArg_ParseTuple(args, "OO:clear_extension", &name, &filename)) {
        return NULL;
    }
    if (_PyImport_ClearExtension(name, filename) < 0) {
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
write_perf_map_entry(PyObject *self, PyObject *args)
{
    PyObject *code_addr_v;
    const void *code_addr;
    PyObject *code_size_s;
    size_t code_size;
    const char *entry_name;

    if (!PyArg_ParseTuple(args, "OOs", &code_addr_v, &code_size_s, &entry_name))
        return NULL;
    code_addr = PyLong_AsVoidPtr(code_addr_v);
    if (code_addr == NULL) {
        return NULL;
    }

    code_size = PyLong_AsSize_t(code_size_s);
    if (code_size == (size_t)-1 && PyErr_Occurred()) {
        return NULL;
    }

    int ret = PyUnstable_WritePerfMapEntry(code_addr, code_size, entry_name);
    if (ret < 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
    return PyLong_FromLong(ret);
}

static PyObject *
perf_map_state_teardown(PyObject *Py_UNUSED(self), PyObject *Py_UNUSED(ignored))
{
    PyUnstable_PerfMapState_Fini();
    Py_RETURN_NONE;
}

static PyValue
iframe_getcode(PyObject *self, PyValue arg)
{
    PyObject *frame = PyValue_Object(arg);
    if (frame == NULL) {
        return PyValue_NULL;
    }
    if (!PyFrame_Check(frame)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a frame");
        return PyValue_NULL;
    }
    struct _PyInterpreterFrame *f = ((PyFrameObject *)frame)->f_frame;
    return PyValue_FromResult(PyUnstable_InterpreterFrame_GetCode(f));
}

static PyValue
iframe_getline(PyObject *self, PyValue arg)
{
    PyObject *frame = PyValue_Object(arg);
    if (frame == NULL) {
        return PyValue_NULL;
    }
    if (!PyFrame_Check(frame)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a frame");
        return PyValue_NULL;
    }
    struct _PyInterpreterFrame *f = ((PyFrameObject *)frame)->f_frame;
    return PyValue_FromResult(
        PyLong_FromLong(PyUnstable_InterpreterFrame_GetLine(f)));
}

static PyValue
iframe_getlasti(PyObject *self, PyValue arg)
{
    PyObject *frame = PyValue_Object(arg);
    if (frame == NULL) {
        return PyValue_NULL;
    }
    if (!PyFrame_Check(frame)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a frame");
        return PyValue_NULL;
    }
    struct _PyInterpreterFrame *f = ((PyFrameObject *)frame)->f_frame;
    return PyValue_FromResult(
        PyLong_FromLong(PyUnstable_InterpreterFrame_GetLasti(f)));
}

static PyValue
code_returns_only_none(PyObject *self, PyValue value)
{
    PyObject *arg = PyValue_Object(value);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    if (!PyCode_Check(arg)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a code object");
        return PyValue_NULL;
    }
    PyCodeObject *code = (PyCodeObject *)arg;
    int res = _PyCode_ReturnsOnlyNone(code);
    return PyValue_FromResult(PyBool_FromLong(res));
}

static PyValue
get_co_framesize(PyObject *self, PyValue value)
{
    PyObject *arg = PyValue_Object(value);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    if (!PyCode_Check(arg)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a code object");
        return PyValue_NULL;
    }
    PyCodeObject *code = (PyCodeObject *)arg;
    return PyValue_FromResult(PyLong_FromLong(code->co_framesize));
}

/* The feedback entry of the instruction at word index I of the executing
 * copy of CODE, which this makes if CODE has never run: None if it has
 * none, else (kind,
 * state, first, second, rows), where first and second are the two 32-bit
 * fields after the header and rows lists the (type_version, aux, handler)
 * rows of its poly table. */
static PyObject *
get_feedback(PyObject *self, PyObject *args)
{
    static const char *const kinds[] = {
        "COUNTER", "BRANCH", "UNARY", "BINARY", "ATTR", "GLOBAL", "CALL",
    };
    static const char *const states[] = {"COLD", "MONO", "POLY", "MEGA", "OFF"};
    PyCodeObject *code;
    int i;
    if (!PyArg_ParseTuple(args, "O!i", &PyCode_Type, &code, &i)) {
        return NULL;
    }
    if (i < 0 || i >= Py_SIZE(code)) {
        PyErr_SetString(PyExc_ValueError, "index out of range");
        return NULL;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        return NULL;
    }
    if (_PyCode_InstrFbIndex(code, i) <= 0) {
        Py_RETURN_NONE;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(code, exec, &exec->words[i]);
    PyObject *rows = PyList_New(0);
    if (rows == NULL) {
        return NULL;
    }
    if (h->poly) {
        _PyFbPoly *poly = &exec->feedback->poly[h->poly - 1];
        for (int r = 0; r < FB_POLY_SIZE && poly->handler[r]; r++) {
            PyObject *row = Py_BuildValue("(IIi)", poly->type_version[r],
                                          poly->aux[r], poly->handler[r]);
            if (row == NULL || PyList_Append(rows, row) < 0) {
                Py_XDECREF(row);
                Py_DECREF(rows);
                return NULL;
            }
            Py_DECREF(row);
        }
    }
    uint32_t fields[2] = {0, 0};
    if (h->kind != FB_COUNTER) {
        memcpy(fields, h + 1, sizeof(fields));
    }
    return Py_BuildValue("(ssIIN)", kinds[h->kind], states[h->state],
                         fields[0], fields[1], rows);
}

/* The words of CODE as the compiler emitted them, or with ADAPTIVE those of
 * its executing copy, which specialisation and instrumentation rewrite:
 * per word a tuple (handler, a, b, c, d) of the name of its handler and its
 * fields.  The executing copy of code that has never run is co_code's. */
static PyObject *
get_ir(PyObject *self, PyObject *args)
{
    PyCodeObject *code;
    int adaptive = 0;
    if (!PyArg_ParseTuple(args, "O!|p", &PyCode_Type, &code, &adaptive)) {
        return NULL;
    }
    const _PyIRWord *words = _PyCode_WORDS(code);
    if (adaptive && code->_co_exec != NULL) {
        words = code->_co_exec->words;
    }
    PyObject *result = PyList_New(0);
    if (result == NULL) {
        return NULL;
    }
    for (Py_ssize_t w = 0; w < Py_SIZE(code); w++) {
        _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(words[w]);
        int handler = IR_HANDLER(word);
        const char *name = _PyOpcode_OpName[handler];
        PyObject *item = Py_BuildValue(
            "(sIIII)", name, IR_A(word), IR_B(word), IR_C(word), IR_D(word));
        if (item == NULL || PyList_Append(result, item) < 0) {
            Py_XDECREF(item);
            Py_DECREF(result);
            return NULL;
        }
        Py_DECREF(item);
    }
    return result;
}

static PyObject *
code_safe_addr2line(PyObject *self, PyObject *args)
{
    PyCodeObject *code;
    int offset;
    if (!PyArg_ParseTuple(args, "O!i:code_safe_addr2line",
                          &PyCode_Type, &code, &offset)) {
        return NULL;
    }
    return PyLong_FromLong(_PyCode_SafeAddr2Line(code, offset));
}

static PyObject *
monitoring_storage_roundtrip(PyObject *self, PyObject *args)
{
    int index, opcode, line;
    if (!PyArg_ParseTuple(args, "iii:monitoring_storage_roundtrip",
                          &index, &opcode, &line)) {
        return NULL;
    }
    uint16_t originals[3] = {0};
    const int nwords = Py_ARRAY_LENGTH(originals);
    if (index < 0 || index >= nwords || opcode < 0 || opcode > UINT16_MAX ||
        line < -1) {
        PyErr_SetString(PyExc_ValueError, "invalid monitoring storage input");
        return NULL;
    }
    struct {
        _PyCoLineInstrumentationData lines;
        int extra[Py_ARRAY_LENGTH(originals)];
    } storage = {0};
    uint16_t tokens[Py_ARRAY_LENGTH(originals)] = {255, 511, UINT16_MAX};
    int lines[Py_ARRAY_LENGTH(originals)] = {-1, 0, INT_MAX};
    tokens[index] = (uint16_t)opcode;
    lines[index] = line;
    storage.lines.original_opcodes = originals;
    for (int i = 0; i < nwords; i++) {
        _PyCode_SetOriginalOpcode(&storage.lines, i, tokens[i]);
        _PyCode_SetMonitoringLine(&storage.lines, i, lines[i]);
    }
    return Py_BuildValue("((ii)(ii)(ii))",
                         _PyCode_GetOriginalOpcode(&storage.lines, 0),
                         _Py_Instrumentation_GetLine(&storage.lines, 0),
                         _PyCode_GetOriginalOpcode(&storage.lines, 1),
                         _Py_Instrumentation_GetLine(&storage.lines, 1),
                         _PyCode_GetOriginalOpcode(&storage.lines, 2),
                         _Py_Instrumentation_GetLine(&storage.lines, 2));
}

static PyObject *
monitoring_deinstrument(PyObject *self, PyObject *args)
{
    int opcode;
    if (!PyArg_ParseTuple(args, "i:monitoring_deinstrument", &opcode)) {
        return NULL;
    }
    return PyLong_FromLong(_PyCode_Deinstrument(opcode));
}

static PyObject *
monitoring_state(PyObject *self, PyObject *args)
{
    PyCodeObject *code;
    if (!PyArg_ParseTuple(args, "O!:monitoring_state", &PyCode_Type, &code)) {
        return NULL;
    }
    _PyCoMonitoringData *data = code->_co_monitoring;
    if (data == NULL) {
        Py_RETURN_NONE;
    }
    _Py_LocalMonitors local = data->local_monitors;
    _Py_LocalMonitors active = data->active_monitors;
    uintptr_t versions[PY_MONITORING_TOOL_IDS];
    memcpy(versions, data->tool_versions, sizeof(versions));
    uintptr_t code_version = code->_co_instrumentation_version;
    int present[5] = {
        data->tools != NULL, data->lines != NULL, data->line_tools != NULL,
        data->per_instruction_opcodes != NULL,
        data->per_instruction_tools != NULL
    };
    return Py_BuildValue("(y#y#y#K(iiiii))",
                         (const char *)local.tools,
                         (Py_ssize_t)sizeof(local.tools),
                         (const char *)active.tools,
                         (Py_ssize_t)sizeof(active.tools),
                         (const char *)versions,
                         (Py_ssize_t)sizeof(versions),
                         (unsigned long long)code_version,
                         present[0], present[1], present[2], present[3], present[4]);
}

/* Set the farthest exit of FOR_ITER and SEND that the assembler does not
 * relax, for code compiled from now on, and return the previous one. */
static PyValue
set_ir_max_forward(PyObject *self, PyValue v)
{
    PyObject *arg = PyValue_Object(v);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    int value = PyLong_AsInt(arg);
    if (value == -1 && PyErr_Occurred()) {
        return PyValue_NULL;
    }
    if (value < 0 || value > IR_MAX_FORWARD) {
        PyErr_SetString(PyExc_ValueError, "distance out of range");
        return PyValue_NULL;
    }
    int old = _PyIR_MaxForward;
    _PyIR_MaxForward = value;
    return PyValue_FromResult(PyLong_FromLong(old));
}

static PyValue
get_co_localskinds(PyObject *self, PyValue value)
{
    PyObject *arg = PyValue_Object(value);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    if (!PyCode_Check(arg)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a code object");
        return PyValue_NULL;
    }
    PyCodeObject *co = (PyCodeObject *)arg;

    PyObject *kinds = PyDict_New();
    if (kinds == NULL) {
        return PyValue_NULL;
    }
    for (int offset = 0; offset < co->co_nlocalsplus; offset++) {
        PyObject *name = PyTuple_GET_ITEM(co->co_localsplusnames, offset);
        _PyLocals_Kind k = _PyLocals_GetKind(co->co_localspluskinds, offset);
        PyObject *kind = PyLong_FromLong(k);
        if (kind == NULL) {
            Py_DECREF(kinds);
            return PyValue_NULL;
        }
        int res = PyDict_SetItem(kinds, name, kind);
        Py_DECREF(kind);
        if (res < 0) {
            Py_DECREF(kinds);
            return PyValue_NULL;
        }
    }
    return PyValue_FromResult(kinds);
}

static PyObject *
get_code_var_counts(PyObject *self, PyObject *_args, PyObject *_kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *codearg;
    PyObject *globalnames = NULL;
    PyObject *attrnames = NULL;
    PyObject *globalsns = NULL;
    PyObject *builtinsns = NULL;
    static char *kwlist[] = {"code", "globalnames", "attrnames", "globalsns",
                             "builtinsns", NULL};
    if (!PyArg_ParseTupleAndKeywords(_args, _kwargs,
                    "O|OOO!O!:get_code_var_counts", kwlist,
                    &codearg, &globalnames, &attrnames,
                    &PyDict_Type, &globalsns, &PyDict_Type, &builtinsns))
    {
        return NULL;
    }
    if (PyFunction_Check(codearg)) {
        if (globalsns == NULL) {
            globalsns = PyFunction_GET_GLOBALS(codearg);
        }
        if (builtinsns == NULL) {
            builtinsns = _PyFunction_GET_BUILTINS(codearg);
        }
        codearg = PyFunction_GET_CODE(codearg);
    }
    else if (!PyCode_Check(codearg)) {
        PyErr_SetString(PyExc_TypeError,
                        "argument must be a code object or a function");
        return NULL;
    }
    PyCodeObject *code = (PyCodeObject *)codearg;

    _PyCode_var_counts_t counts = {0};
    _PyCode_GetVarCounts(code, &counts);
    if (_PyCode_SetUnboundVarCounts(
            tstate, code, &counts, globalnames, attrnames,
            globalsns, builtinsns) < 0)
    {
        return NULL;
    }

#define SET_COUNT(DICT, STRUCT, NAME) \
    do { \
        PyObject *count = PyLong_FromLong(STRUCT.NAME); \
        if (count == NULL) { \
            goto error; \
        } \
        int res = PyDict_SetItemString(DICT, #NAME, count); \
        Py_DECREF(count); \
        if (res < 0) { \
            goto error; \
        } \
    } while (0)

    PyObject *locals = NULL;
    PyObject *args = NULL;
    PyObject *cells = NULL;
    PyObject *hidden = NULL;
    PyObject *unbound = NULL;
    PyObject *globals = NULL;
    PyObject *countsobj = PyDict_New();
    if (countsobj == NULL) {
        return NULL;
    }
    SET_COUNT(countsobj, counts, total);

    // locals
    locals = PyDict_New();
    if (locals == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(countsobj, "locals", locals) < 0) {
        goto error;
    }
    SET_COUNT(locals, counts.locals, total);

    // locals.args
    args = PyDict_New();
    if (args == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(locals, "args", args) < 0) {
        goto error;
    }
    SET_COUNT(args, counts.locals.args, total);
    SET_COUNT(args, counts.locals.args, numposonly);
    SET_COUNT(args, counts.locals.args, numposorkw);
    SET_COUNT(args, counts.locals.args, numkwonly);
    SET_COUNT(args, counts.locals.args, varargs);
    SET_COUNT(args, counts.locals.args, varkwargs);

    // locals.numpure
    SET_COUNT(locals, counts.locals, numpure);

    // locals.cells
    cells = PyDict_New();
    if (cells == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(locals, "cells", cells) < 0) {
        goto error;
    }
    SET_COUNT(cells, counts.locals.cells, total);
    SET_COUNT(cells, counts.locals.cells, numargs);
    SET_COUNT(cells, counts.locals.cells, numothers);

    // locals.hidden
    hidden = PyDict_New();
    if (hidden == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(locals, "hidden", hidden) < 0) {
        goto error;
    }
    SET_COUNT(hidden, counts.locals.hidden, total);
    SET_COUNT(hidden, counts.locals.hidden, numpure);
    SET_COUNT(hidden, counts.locals.hidden, numcells);

    // numfree
    SET_COUNT(countsobj, counts, numfree);

    // unbound
    unbound = PyDict_New();
    if (unbound == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(countsobj, "unbound", unbound) < 0) {
        goto error;
    }
    SET_COUNT(unbound, counts.unbound, total);
    SET_COUNT(unbound, counts.unbound, numattrs);
    SET_COUNT(unbound, counts.unbound, numunknown);

    // unbound.globals
    globals = PyDict_New();
    if (globals == NULL) {
        goto error;
    }
    if (PyDict_SetItemString(unbound, "globals", globals) < 0) {
        goto error;
    }
    SET_COUNT(globals, counts.unbound.globals, total);
    SET_COUNT(globals, counts.unbound.globals, numglobal);
    SET_COUNT(globals, counts.unbound.globals, numbuiltin);
    SET_COUNT(globals, counts.unbound.globals, numunknown);

#undef SET_COUNT

    Py_DECREF(locals);
    Py_DECREF(args);
    Py_DECREF(cells);
    Py_DECREF(hidden);
    Py_DECREF(unbound);
    Py_DECREF(globals);
    return countsobj;

error:
    Py_DECREF(countsobj);
    Py_XDECREF(locals);
    Py_XDECREF(args);
    Py_XDECREF(cells);
    Py_XDECREF(hidden);
    Py_XDECREF(unbound);
    Py_XDECREF(globals);
    return NULL;
}

static PyObject *
verify_stateless_code(PyObject *self, PyObject *args, PyObject *kwargs)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *codearg;
    PyObject *globalnames = NULL;
    PyObject *globalsns = NULL;
    PyObject *builtinsns = NULL;
    static char *kwlist[] = {"code", "globalnames",
                             "globalsns", "builtinsns", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                    "O|O!O!O!:get_code_var_counts", kwlist,
                    &codearg, &PySet_Type, &globalnames,
                    &PyDict_Type, &globalsns, &PyDict_Type, &builtinsns))
    {
        return NULL;
    }
    if (PyFunction_Check(codearg)) {
        if (globalsns == NULL) {
            globalsns = PyFunction_GET_GLOBALS(codearg);
        }
        if (builtinsns == NULL) {
            builtinsns = _PyFunction_GET_BUILTINS(codearg);
        }
        codearg = PyFunction_GET_CODE(codearg);
    }
    else if (!PyCode_Check(codearg)) {
        PyErr_SetString(PyExc_TypeError,
                        "argument must be a code object or a function");
        return NULL;
    }
    PyCodeObject *code = (PyCodeObject *)codearg;

    if (_PyCode_VerifyStateless(
                tstate, code, globalnames, globalsns, builtinsns) < 0)
    {
        return NULL;
    }
    Py_RETURN_NONE;
}

static int _pending_callback(void *arg)
{
    /* we assume the argument is callable object to which we own a reference */
    PyObject *callable = (PyObject *)arg;
    PyObject *r = PyObject_CallNoArgs(callable);
    Py_DECREF(callable);
    Py_XDECREF(r);
    return r != NULL ? 0 : -1;
}

/* The following requests n callbacks to _pending_callback.  It can be
 * run from any python thread.
 */
static PyObject *
pending_threadfunc(PyObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *callable;
    unsigned int num = 1;
    int blocking = 0;
    int ensure_added = 0;
    static char *kwlist[] = {"callback", "num",
                             "blocking", "ensure_added", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "O|I$pp:pending_threadfunc", kwlist,
                                     &callable, &num, &blocking, &ensure_added))
    {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();

    /* create the reference for the callbackwhile we hold the lock */
    for (unsigned int i = 0; i < num; i++) {
        Py_INCREF(callable);
    }

    PyThreadState *save_tstate = NULL;
    if (!blocking) {
        save_tstate = PyEval_SaveThread();
    }

    unsigned int num_added = 0;
    for (; num_added < num; num_added++) {
        if (ensure_added) {
            _Py_add_pending_call_result r;
            do {
                r = _PyEval_AddPendingCall(interp, &_pending_callback, callable, 0);
                assert(r == _Py_ADD_PENDING_SUCCESS
                       || r == _Py_ADD_PENDING_FULL);
            } while (r == _Py_ADD_PENDING_FULL);
        }
        else {
            if (_PyEval_AddPendingCall(interp, &_pending_callback, callable, 0) < 0) {
                break;
            }
        }
    }

    if (!blocking) {
        PyEval_RestoreThread(save_tstate);
    }

    for (unsigned int i = num_added; i < num; i++) {
        Py_DECREF(callable); /* unsuccessful add, destroy the extra reference */
    }

    /* The callable is decref'ed in _pending_callback() above. */
    return PyLong_FromUnsignedLong((unsigned long)num_added);
}


static struct {
    int64_t interpid;
} pending_identify_result;

static int
_pending_identify_callback(void *arg)
{
    PyThread_type_lock mutex = (PyThread_type_lock)arg;
    assert(pending_identify_result.interpid == -1);
    PyThreadState *tstate = PyThreadState_Get();
    pending_identify_result.interpid = PyInterpreterState_GetID(tstate->interp);
    PyThread_release_lock(mutex);
    return 0;
}

static PyObject *
pending_identify(PyObject *self, PyObject *args)
{
    PyObject *interpid;
    if (!PyArg_ParseTuple(args, "O:pending_identify", &interpid)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(interpid);
    if (interp == NULL) {
        if (!PyErr_Occurred()) {
            PyErr_SetString(PyExc_ValueError, "interpreter not found");
        }
        return NULL;
    }

    pending_identify_result.interpid = -1;

    PyThread_type_lock mutex = PyThread_allocate_lock();
    if (mutex == NULL) {
        return PyErr_NoMemory();
    }
    PyThread_acquire_lock(mutex, WAIT_LOCK);
    /* It gets released in _pending_identify_callback(). */

    _Py_add_pending_call_result r;
    do {
        Py_BEGIN_ALLOW_THREADS
        r = _PyEval_AddPendingCall(interp,
                                   &_pending_identify_callback, (void *)mutex,
                                   0);
        Py_END_ALLOW_THREADS
        assert(r == _Py_ADD_PENDING_SUCCESS
               || r == _Py_ADD_PENDING_FULL);
    } while (r == _Py_ADD_PENDING_FULL);

    /* Wait for the pending call to complete. */
    PyThread_acquire_lock(mutex, WAIT_LOCK);
    PyThread_release_lock(mutex);
    PyThread_free_lock(mutex);

    PyObject *res = PyLong_FromLongLong(pending_identify_result.interpid);
    pending_identify_result.interpid = -1;
    if (res == NULL) {
        return NULL;
    }
    return res;
}

static PyObject *
tracemalloc_get_traceback(PyObject *self, PyObject *args)
{
    unsigned int domain;
    PyObject *ptr_obj;

    if (!PyArg_ParseTuple(args, "IO", &domain, &ptr_obj)) {
        return NULL;
    }
    void *ptr = PyLong_AsVoidPtr(ptr_obj);
    if (PyErr_Occurred()) {
        return NULL;
    }

    return _PyTraceMalloc_GetTraceback(domain, (uintptr_t)ptr);
}


// Test PyThreadState C API
static PyObject *
test_tstate_capi(PyObject *self, PyObject *Py_UNUSED(args))
{
    // PyThreadState_Get()
    PyThreadState *tstate = PyThreadState_Get();
    assert(tstate != NULL);

    // test _PyThreadState_GetDict()
    PyObject *dict = PyThreadState_GetDict();
    assert(dict != NULL);
    // dict is a borrowed reference

    PyObject *dict2 = _PyThreadState_GetDict(tstate);
    assert(dict2 == dict);
    // dict2 is a borrowed reference

    Py_RETURN_NONE;
}


/* Test _PyUnicode_TransformDecimalAndSpaceToASCII() */
static PyValue
unicode_transformdecimalandspacetoascii(PyObject *self, PyValue value)
{
    PyObject *arg = PyValue_Object(value);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    if (arg == Py_None) {
        arg = NULL;
    }
    return PyValue_FromResult(_PyUnicode_TransformDecimalAndSpaceToASCII(arg));
}

static PyObject *
test_pyobject_is_freed(const char *test_name, PyObject *op)
{
    if (!_PyObject_IsFreed(op)) {
        PyErr_SetString(PyExc_AssertionError,
                        "object is not seen as freed");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
check_pyobject_null_is_freed(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyObject *op = NULL;
    return test_pyobject_is_freed("check_pyobject_null_is_freed", op);
}


static PyObject *
check_pyobject_uninitialized_is_freed(PyObject *self,
                                      PyObject *Py_UNUSED(args))
{
    PyObject *op = (PyObject *)PyObject_Malloc(sizeof(PyObject));
    if (op == NULL) {
        return NULL;
    }
    /* Initialize reference count to avoid early crash in ceval or GC */
    Py_SET_REFCNT(op, 1);
    /* object fields like the header word are uninitialized! */
    return test_pyobject_is_freed("check_pyobject_uninitialized_is_freed", op);
}


static PyObject *
check_pyobject_forbidden_bytes_is_freed(PyObject *self,
                                        PyObject *Py_UNUSED(args))
{
    /* Allocate an incomplete PyObject structure: the header word, which
       holds the type, is after the memory block: part of "forbidden bytes"
       when using debug hooks on memory allocators! */
    PyObject *op = (PyObject *)PyObject_Malloc(0);
    if (op == NULL) {
        return NULL;
    }
    return test_pyobject_is_freed("check_pyobject_forbidden_bytes_is_freed", op);
}


static PyObject *
check_pyobject_freed_is_freed(PyObject *self, PyObject *Py_UNUSED(args))
{
    /* ASan, MSan or TSan would report an error. */
#if defined(_Py_ADDRESS_SANITIZER) || defined(_Py_THREAD_SANITIZER) || defined(_Py_MEMORY_SANITIZER)
    Py_RETURN_NONE;
#else
    PyObject *op = PyObject_CallNoArgs((PyObject *)&PyBaseObject_Type);
    if (op == NULL) {
        return NULL;
    }
    Py_TYPE(op)->tp_dealloc(op);
    /* Reset reference count to avoid early crash in ceval or GC */
    Py_SET_REFCNT(op, 1);
    /* object memory is freed! */
    return test_pyobject_is_freed("check_pyobject_freed_is_freed", op);
#endif
}


static PyObject *
test_pymem_getallocatorsname(PyObject *self, PyObject *args)
{
    const char *name = _PyMem_GetCurrentAllocatorName();
    if (name == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "cannot get allocators name");
        return NULL;
    }
    return PyUnicode_FromString(name);
}

// The index of the shape of an object with inline values in its type's
// table, or None in dictionary mode or for a type without inline values.
static PyValue
get_object_shape(PyObject *self, PyValue arg)
{
    PyObject *obj = PyValue_Object(arg);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    if (!_PyType_HasFeature(Py_TYPE(obj), Py_TPFLAGS_INLINE_VALUES)) {
        return PyValue_FromObject(Py_None);
    }
    int shape = _PyShape_Index(_PyObject_SHAPE(obj));
    if (shape == _Py_SHAPE_INDEX_DICT) {
        return PyValue_FromObject(Py_None);
    }
    return PyValue_FromResult(PyLong_FromLong(shape));
}

// The number of shapes of a type with inline values.
static PyValue
get_type_shape_count(PyObject *self, PyValue arg)
{
    PyObject *type = PyValue_Object(arg);
    if (type == NULL) {
        return PyValue_NULL;
    }
    if (!PyType_Check(type) ||
        !_PyType_HasFeature((PyTypeObject *)type, Py_TPFLAGS_INLINE_VALUES))
    {
        PyErr_SetString(PyExc_TypeError, "expected a type with inline values");
        return PyValue_NULL;
    }
    return PyValue_FromResult(
        PyLong_FromLong(_PyType_ShapeCount((PyTypeObject *)type)));
}


static PyObject*
new_hamt(PyObject *self, PyObject *args)
{
    return _PyContext_NewHamtForTests();
}


static PyObject*
dict_getitem_knownhash(PyObject *self, PyObject *args)
{
    PyObject *mp, *key, *result;
    Py_ssize_t hash;

    if (!PyArg_ParseTuple(args, "OOn:dict_getitem_knownhash",
                          &mp, &key, &hash)) {
        return NULL;
    }

    result = _PyDict_GetItem_KnownHash(mp, key, (Py_hash_t)hash);
    if (result == NULL && !PyErr_Occurred()) {
        _PyErr_SetKeyError(key);
        return NULL;
    }

    return Py_XNewRef(result);
}


static int
_init_interp_config_from_object(PyInterpreterConfig *config, PyObject *obj)
{
    if (obj == NULL) {
        *config = (PyInterpreterConfig)_PyInterpreterConfig_INIT;
        return 0;
    }

    PyObject *dict = PyObject_GetAttrString(obj, "__dict__");
    if (dict == NULL) {
        PyErr_Format(PyExc_TypeError, "bad config %R", obj);
        return -1;
    }
    int res = _PyInterpreterConfig_InitFromDict(config, dict);
    Py_DECREF(dict);
    if (res < 0) {
        return -1;
    }
    return 0;
}

static PyObject *
check_interpreter_creation_rejected(PyObject *self, PyObject *args)
{
    int api, detached;
    if (!PyArg_ParseTuple(args, "ip:check_interpreter_creation_rejected",
                          &api, &detached)) {
        return NULL;
    }
    if (api < 0 || api > 3) {
        PyErr_SetString(PyExc_ValueError, "unknown creation API");
        return NULL;
    }

    PyThreadState *saved = PyThreadState_Get();
    PyInterpreterState *main = PyInterpreterState_Main();
    PyInterpreterState *head = _PyRuntime.interpreters.head;
    int64_t next_id = _PyRuntime.interpreters.next_id;
    int check_enabled = _Py_atomic_load_int_relaxed(
        &_PyRuntime.gilstate.check_enabled);
    if (detached) {
        PyThreadState_Swap(NULL);
    }

    PyThreadState *created_thread = NULL;
    PyInterpreterState *created_interp = NULL;
    int rejected;
    if (api == 0 || api == 3) {
        PyStatus status;
        if (api == 0) {
            const PyInterpreterConfig config = _PyInterpreterConfig_INIT;
            // A failing call must clear even a non-NULL output argument.
            created_thread = saved;
            status = Py_NewInterpreterFromConfig(&created_thread, &config);
        }
        else {
            created_interp = main;
            status = _PyInterpreterState_New(
                _PyThreadState_GET(), &created_interp);
        }
        rejected = (PyStatus_IsError(status)
                    && status.err_msg != NULL
                    && strcmp(status.err_msg,
                              "subinterpreters are not supported") == 0
                    && created_thread == NULL && created_interp == NULL);
    }
    else if (api == 1) {
        created_thread = Py_NewInterpreter();
        rejected = (created_thread == NULL);
    }
    else {
        created_interp = PyInterpreterState_New();
        rejected = (created_interp == NULL);
    }
    int attachment_unchanged = (
        _PyThreadState_GET() == (detached ? NULL : saved));

    // Keep an accidentally successful creation from leaking into later tests.
    if (created_thread != NULL && created_thread != saved) {
        Py_EndInterpreter(created_thread);
    }
    if (created_interp != NULL && created_interp != main) {
        // A bare state has not been initialized and cannot be cleared.
        PyInterpreterState_Delete(created_interp);
    }
    PyThreadState_Swap(saved);

    if (PyErr_Occurred()) {
        return NULL;
    }
    if (!rejected || !attachment_unchanged
        || PyInterpreterState_Main() != main
        || _PyRuntime.interpreters.head != head
        || _PyRuntime.interpreters.next_id != next_id
        || _Py_atomic_load_int_relaxed(
               &_PyRuntime.gilstate.check_enabled) != check_enabled)
    {
        PyErr_SetString(PyExc_AssertionError,
                        "interpreter creation was not rejected without side effects");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyInterpreterState *
_new_interpreter(PyInterpreterConfig *config, long whence)
{
    if (whence == _PyInterpreterState_WHENCE_XI) {
        return _PyXI_NewInterpreter(config, &whence, NULL, NULL);
    }
    PyObject *exc = NULL;
    PyInterpreterState *interp = NULL;
    if (whence == _PyInterpreterState_WHENCE_UNKNOWN) {
        assert(config == NULL);
        interp = PyInterpreterState_New();
    }
    else if (whence == _PyInterpreterState_WHENCE_CAPI
             || whence == _PyInterpreterState_WHENCE_LEGACY_CAPI)
    {
        PyThreadState *tstate = NULL;
        PyThreadState *save_tstate = PyThreadState_Swap(NULL);
        if (whence == _PyInterpreterState_WHENCE_LEGACY_CAPI) {
            assert(config == NULL);
            tstate = Py_NewInterpreter();
            PyThreadState_Swap(save_tstate);
        }
        else {
            PyStatus status = Py_NewInterpreterFromConfig(&tstate, config);
            PyThreadState_Swap(save_tstate);
            if (PyStatus_Exception(status)) {
                assert(tstate == NULL);
                _PyErr_SetFromPyStatus(status);
                exc = PyErr_GetRaisedException();
            }
        }
        if (tstate != NULL) {
            interp = PyThreadState_GetInterpreter(tstate);
            // Throw away the initial tstate.
            PyThreadState_Swap(tstate);
            PyThreadState_Clear(tstate);
            PyThreadState_Swap(save_tstate);
            PyThreadState_Delete(tstate);
        }
    }
    else {
        PyErr_Format(PyExc_ValueError,
                     "unsupported whence %ld", whence);
        return NULL;
    }

    if (interp == NULL) {
        PyErr_SetString(PyExc_InterpreterError,
                        "sub-interpreter creation failed");
        if (exc != NULL) {
            _PyErr_ChainExceptions1(exc);
        }
    }
    return interp;
}

// This exists mostly for testing the _interpreters module, as an
// alternative to _interpreters.create()
static PyObject *
create_interpreter(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"config", "whence", NULL};
    PyObject *configobj = NULL;
    long whence = _PyInterpreterState_WHENCE_XI;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "|O$l:create_interpreter", kwlist,
                                     &configobj, &whence))
    {
        return NULL;
    }
    if (configobj == Py_None) {
        configobj = NULL;
    }

    // Resolve the config.
    PyInterpreterConfig *config = NULL;
    PyInterpreterConfig _config;
    if (whence == _PyInterpreterState_WHENCE_UNKNOWN
            || whence == _PyInterpreterState_WHENCE_LEGACY_CAPI)
    {
        if (configobj != NULL) {
            PyErr_SetString(PyExc_ValueError, "got unexpected config");
            return NULL;
        }
    }
    else {
        config = &_config;
        if (_init_interp_config_from_object(config, configobj) < 0) {
            return NULL;
        }
    }

    // Create the interpreter.
    PyInterpreterState *interp = _new_interpreter(config, whence);
    if (interp == NULL) {
        return NULL;
    }

    // Return the ID.
    PyObject *idobj = _PyInterpreterState_GetIDObject(interp);
    if (idobj == NULL) {
        _PyXI_EndInterpreter(interp, NULL, NULL);
        return NULL;
    }

    return idobj;
}

// This exists mostly for testing the _interpreters module, as an
// alternative to _interpreters.destroy()
static PyObject *
destroy_interpreter(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"id", "basic", NULL};
    PyObject *idobj = NULL;
    int basic = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "O|p:destroy_interpreter", kwlist,
                                     &idobj, &basic))
    {
        return NULL;
    }

    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        return NULL;
    }

    if (basic)
    {
        // Test the basic Py_EndInterpreter with weird out of order thread states
        PyThreadState *t1, *t2;
        PyThreadState *prev;
        t1 = interp->threads.head;
        if (t1 == NULL) {
            t1 = PyThreadState_New(interp);
        }
        t2 = PyThreadState_New(interp);
        prev = PyThreadState_Swap(t2);
        // t1 is deliberately left alive; Py_EndInterpreter() must clean it up.
        Py_EndInterpreter(t2);
        PyThreadState_Swap(prev);
    }
    else
    {
        // use the cross interpreter _PyXI_EndInterpreter normally
        _PyXI_EndInterpreter(interp, NULL, NULL);
    }
    Py_RETURN_NONE;
}

// This exists mostly for testing the _interpreters module, as an
// alternative to _interpreters.destroy()
static PyObject *
exec_interpreter(PyObject *self, PyObject *args, PyObject *kwargs)
{
    static char *kwlist[] = {"id", "code", "main", NULL};
    PyObject *idobj;
    const char *code;
    int runningmain = 0;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "Os|$p:exec_interpreter", kwlist,
                                     &idobj, &code, &runningmain))
    {
        return NULL;
    }

    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        return NULL;
    }

    PyObject *res = NULL;
    PyThreadState *tstate =
        _PyThreadState_NewBound(interp, _PyThreadState_WHENCE_EXEC);

    PyThreadState *save_tstate = PyThreadState_Swap(tstate);

    if (runningmain) {
       if (_PyInterpreterState_SetRunningMain(interp) < 0) {
           goto finally;
       }
    }

    /* only initialise 'cflags.cf_flags' to test backwards compatibility */
    PyCompilerFlags cflags = {0};
    int r = PyRun_SimpleStringFlags(code, &cflags);
    if (PyErr_Occurred()) {
        PyErr_PrintEx(0);
    }

    if (runningmain) {
        _PyInterpreterState_SetNotRunningMain(interp);
    }

    res = PyLong_FromLong(r);

finally:
    PyThreadState_Clear(tstate);
    PyThreadState_Swap(save_tstate);
    PyThreadState_Delete(tstate);
    return res;
}


/* To run some code in a sub-interpreter.

Generally you can use the interpreters module,
but we keep this helper as a distinct implementation.
That's especially important for testing the interpreters module.
*/
static PyObject *
run_in_subinterp_with_config(PyObject *self, PyObject *args, PyObject *kwargs)
{
    const char *code;
    PyObject *configobj;
    int xi = 0;
    static char *kwlist[] = {"code", "config", "xi", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                    "sO|$p:run_in_subinterp_with_config", kwlist,
                    &code, &configobj, &xi))
    {
        return NULL;
    }

    PyInterpreterConfig config;
    if (_init_interp_config_from_object(&config, configobj) < 0) {
        return NULL;
    }

    /* only initialise 'cflags.cf_flags' to test backwards compatibility */
    PyCompilerFlags cflags = {0};

    int r;
    if (xi) {
        PyThreadState *save_tstate;
        PyThreadState *tstate;

        /* Create an interpreter, staying switched to it. */
        PyInterpreterState *interp = \
                _PyXI_NewInterpreter(&config, NULL, &tstate, &save_tstate);
        if (interp == NULL) {
            return NULL;
        }

        /* Exec the code in the new interpreter. */
        r = PyRun_SimpleStringFlags(code, &cflags);

        /* clean up post-exec. */
        _PyXI_EndInterpreter(interp, tstate, &save_tstate);
    }
    else {
        PyThreadState *substate;
        PyThreadState *mainstate = PyThreadState_Swap(NULL);

        /* Create an interpreter, staying switched to it. */
        PyStatus status = Py_NewInterpreterFromConfig(&substate, &config);
        if (PyStatus_Exception(status)) {
            /* Since no new thread state was created, there is no exception to
               propagate; raise a fresh one after swapping in the old thread
               state. */
            PyThreadState_Swap(mainstate);
            _PyErr_SetFromPyStatus(status);
            PyObject *exc = PyErr_GetRaisedException();
            PyErr_SetString(PyExc_InterpreterError,
                            "sub-interpreter creation failed");
            _PyErr_ChainExceptions1(exc);
            return NULL;
        }

        /* Exec the code in the new interpreter. */
        r = PyRun_SimpleStringFlags(code, &cflags);

        /* clean up post-exec. */
        Py_EndInterpreter(substate);
        PyThreadState_Swap(mainstate);
    }

    return PyLong_FromLong(r);
}


static PyValue
normalize_interp_id(PyObject *self, PyValue arg)
{
    PyObject *idobj = PyValue_Object(arg);
    if (idobj == NULL) {
        return PyValue_NULL;
    }
    int64_t interpid = _PyInterpreterState_ObjectToID(idobj);
    if (interpid < 0) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(PyLong_FromLongLong(interpid));
}

static PyObject *
next_interpreter_id(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    int64_t interpid = _PyRuntime.interpreters.next_id;
    return PyLong_FromLongLong(interpid);
}

static PyObject *
unused_interpreter_id(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    int64_t interpid = INT64_MAX;
    assert(interpid > _PyRuntime.interpreters.next_id);
    return PyLong_FromLongLong(interpid);
}

static PyValue
interpreter_exists(PyObject *self, PyValue arg)
{
    PyObject *idobj = PyValue_Object(arg);
    if (idobj == NULL) {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        if (PyErr_ExceptionMatches(PyExc_InterpreterNotFoundError)) {
            PyErr_Clear();
            return PyValue_FromObject(Py_False);
        }
        assert(PyErr_Occurred());
        return PyValue_NULL;
    }
    return PyValue_FromObject(Py_True);
}

static PyValue
get_interpreter_refcount(PyObject *self, PyValue arg)
{
    PyObject *idobj = PyValue_Object(arg);
    if (idobj == NULL) {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(PyLong_FromLongLong(interp->id_refcount));
}

static PyValue
link_interpreter_refcount(PyObject *self, PyValue arg)
{
    PyObject *idobj = PyValue_Object(arg);
    if (idobj == NULL) {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        assert(PyErr_Occurred());
        return PyValue_NULL;
    }
    _PyInterpreterState_RequireIDRef(interp, 1);
    return PyValue_FromObject(Py_None);
}

static PyValue
unlink_interpreter_refcount(PyObject *self, PyValue arg)
{
    PyObject *idobj = PyValue_Object(arg);
    if (idobj == NULL) {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        assert(PyErr_Occurred());
        return PyValue_NULL;
    }
    _PyInterpreterState_RequireIDRef(interp, 0);
    return PyValue_FromObject(Py_None);
}

static PyValue
interpreter_refcount_linked(PyObject *self, PyValue arg)
{
    PyObject *idobj = PyValue_Object(arg);
    if (idobj == NULL) {
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_LookUpIDObject(idobj);
    if (interp == NULL) {
        return PyValue_NULL;
    }
    if (_PyInterpreterState_RequiresIDRef(interp)) {
        return PyValue_FromObject(Py_True);
    }
    return PyValue_FromObject(Py_False);
}


static void
_xid_capsule_destructor(PyObject *capsule)
{
    _PyXIData_t *xidata = (_PyXIData_t *)PyCapsule_GetPointer(capsule, NULL);
    if (xidata != NULL) {
        assert(_PyXIData_Release(xidata) == 0);
        _PyXIData_Free(xidata);
    }
}

static PyObject *
get_crossinterp_data(PyObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *obj = NULL;
    PyObject *modeobj = NULL;
    static char *kwlist[] = {"obj", "mode", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                    "O|O:get_crossinterp_data", kwlist,
                    &obj, &modeobj))
    {
        return NULL;
    }
    const char *mode = NULL;
    if (modeobj == NULL || modeobj == Py_None) {
        mode = "xidata";
    }
    else if (!PyUnicode_Check(modeobj)) {
        PyErr_Format(PyExc_TypeError, "expected mode str, got %R", modeobj);
        return NULL;
    }
    else {
        mode = PyUnicode_AsUTF8(modeobj);
        if (mode == NULL) {
            return NULL;
        }
        if (strlen(mode) == 0) {
            mode = "xidata";
        }
    }

    PyThreadState *tstate = _PyThreadState_GET();
    _PyXIData_t *xidata = _PyXIData_New();
    if (xidata == NULL) {
        return NULL;
    }
    if (strcmp(mode, "xidata") == 0) {
        if (_PyObject_GetXIDataNoFallback(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else if (strcmp(mode, "fallback") == 0) {
        xidata_fallback_t fallback = _PyXIDATA_FULL_FALLBACK;
        if (_PyObject_GetXIData(tstate, obj, fallback, xidata) != 0)
        {
            goto error;
        }
    }
    else if (strcmp(mode, "pickle") == 0) {
        if (_PyPickle_GetXIData(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else if (strcmp(mode, "marshal") == 0) {
        if (_PyMarshal_GetXIData(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else if (strcmp(mode, "code") == 0) {
        if (_PyCode_GetXIData(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else if (strcmp(mode, "func") == 0) {
        if (_PyFunction_GetXIData(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else if (strcmp(mode, "script") == 0) {
        if (_PyCode_GetScriptXIData(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else if (strcmp(mode, "script-pure") == 0) {
        if (_PyCode_GetPureScriptXIData(tstate, obj, xidata) != 0) {
            goto error;
        }
    }
    else {
        PyErr_Format(PyExc_ValueError, "unsupported mode %R", modeobj);
        goto error;
    }
    PyObject *capsule = PyCapsule_New(xidata, NULL, _xid_capsule_destructor);
    if (capsule == NULL) {
        assert(_PyXIData_Release(xidata) == 0);
        goto error;
    }
    return capsule;

error:
    _PyXIData_Free(xidata);
    return NULL;
}

static PyObject *
restore_crossinterp_data(PyObject *self, PyObject *args)
{
    PyObject *capsule = NULL;
    if (!PyArg_ParseTuple(args, "O:restore_crossinterp_data", &capsule)) {
        return NULL;
    }

    _PyXIData_t *xidata = (_PyXIData_t *)PyCapsule_GetPointer(capsule, NULL);
    if (xidata == NULL) {
        return NULL;
    }
    return _PyXIData_NewObject(xidata);
}


static PyObject *
raiseTestError(const char* test_name, const char* msg)
{
    PyErr_Format(PyExc_AssertionError, "%s: %s", test_name, msg);
    return NULL;
}


/*[clinic input]
_testinternalcapi.test_long_numbits
[clinic start generated code]*/

static PyObject *
_testinternalcapi_test_long_numbits_impl(PyObject *module)
/*[clinic end generated code: output=745d62d120359434 input=f14ca6f638e44dad]*/
{
    struct triple {
        long input;
        uint64_t nbits;
        int sign;
    } testcases[] = {{0, 0, 0},
                     {1L, 1, 1},
                     {-1L, 1, -1},
                     {2L, 2, 1},
                     {-2L, 2, -1},
                     {3L, 2, 1},
                     {-3L, 2, -1},
                     {4L, 3, 1},
                     {-4L, 3, -1},
                     {0x7fffL, 15, 1},          /* one Python int digit */
             {-0x7fffL, 15, -1},
             {0xffffL, 16, 1},
             {-0xffffL, 16, -1},
             {0xfffffffL, 28, 1},
             {-0xfffffffL, 28, -1}};
    size_t i;

    for (i = 0; i < Py_ARRAY_LENGTH(testcases); ++i) {
        uint64_t nbits;
        int sign = -7;
        PyObject *plong;

        plong = PyLong_FromLong(testcases[i].input);
        if (plong == NULL)
            return NULL;
        nbits = _PyLong_NumBits(plong);
        (void)PyLong_GetSign(plong, &sign);

        Py_DECREF(plong);
        if (nbits != testcases[i].nbits)
            return raiseTestError("test_long_numbits",
                            "wrong result for _PyLong_NumBits");
        if (sign != testcases[i].sign)
            return raiseTestError("test_long_numbits",
                            "wrong result for PyLong_GetSign()");
    }
    Py_RETURN_NONE;
}

static PyObject *
compile_perf_trampoline_entry(PyObject *self, PyObject *args)
{
    PyObject *co;
    if (!PyArg_ParseTuple(args, "O!", &PyCode_Type, &co)) {
        return NULL;
    }
    int ret = PyUnstable_PerfTrampoline_CompileCode((PyCodeObject *)co);
    if (ret != 0) {
        PyErr_SetString(PyExc_AssertionError, "Failed to compile trampoline");
        return NULL;
    }
    return PyLong_FromLong(ret);
}

static PyObject *
perf_trampoline_set_persist_after_fork(PyObject *self, PyObject *args)
{
    int enable;
    if (!PyArg_ParseTuple(args, "i", &enable)) {
        return NULL;
    }
    int ret = PyUnstable_PerfTrampoline_SetPersistAfterFork(enable);
    if (ret == 0) {
        PyErr_SetString(PyExc_AssertionError, "Failed to set persist_after_fork");
        return NULL;
    }
    return PyLong_FromLong(ret);
}


static PyObject *
get_rare_event_counters(PyObject *self, PyObject *type)
{
    PyInterpreterState *interp = PyInterpreterState_Get();

    return Py_BuildValue(
        "{sksksksksk}",
        "set_class", (unsigned long)interp->rare_events.set_class,
        "set_bases", (unsigned long)interp->rare_events.set_bases,
        "set_eval_frame_func", (unsigned long)interp->rare_events.set_eval_frame_func,
        "builtin_dict", (unsigned long)interp->rare_events.builtin_dict,
        "func_modification", (unsigned long)interp->rare_events.func_modification
    );
}

static PyObject *
reset_rare_event_counters(PyObject *self, PyObject *Py_UNUSED(type))
{
    PyInterpreterState *interp = PyInterpreterState_Get();

    interp->rare_events.set_class = 0;
    interp->rare_events.set_bases = 0;
    interp->rare_events.set_eval_frame_func = 0;
    interp->rare_events.builtin_dict = 0;
    interp->rare_events.func_modification = 0;

    return Py_None;
}



// Circumvents standard version assignment machinery - use with caution and only on
// short-lived heap types
static PyObject *
type_assign_specific_version_unsafe(PyObject *self, PyObject *args)
{
    PyTypeObject *type;
    unsigned int version;
    if (!PyArg_ParseTuple(args, "Oi:type_assign_specific_version_unsafe", &type, &version)) {
        return NULL;
    }
    assert(!PyType_HasFeature(type, Py_TPFLAGS_IMMUTABLETYPE));
    _PyType_SetVersion(type, version);
    Py_RETURN_NONE;
}

/*[clinic input]
gh_119213_getargs

    spam: object = None

Test _PyArg_Parser.kwtuple
[clinic start generated code]*/

static PyObject *
gh_119213_getargs_impl(PyObject *module, PyObject *spam)
/*[clinic end generated code: output=d8d9c95d5b446802 input=65ef47511da80fc2]*/
{
    // It must never have been called in the main interprer
    assert(!_Py_IsMainInterpreter(PyInterpreterState_Get()));
    return Py_NewRef(spam);
}

/*[clinic input]
get_next_dict_keys_version
[clinic start generated code]*/

static PyObject *
get_next_dict_keys_version_impl(PyObject *module)
/*[clinic end generated code: output=e5405a509cf9d423 input=bd1cee7c6b9d3a3c]*/
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    uint32_t keys_version = interp->dict_state.next_keys_version;
    return PyLong_FromLong(keys_version);
}

static PyObject *
get_static_builtin_types(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    return _PyStaticType_GetBuiltins();
}


static PyObject *
identify_type_slot_wrappers(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    return _PyType_GetSlotWrapperNames();
}


static PyValue
has_deferred_refcount(PyObject *self, PyValue arg)
{
    PyObject *op = PyValue_Object(arg);
    if (op == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(
        PyBool_FromLong(_PyObject_HasDeferredRefcount(op)));
}

static PyObject *
get_tracked_heap_size(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    return PyLong_FromInt64(PyInterpreterState_Get()->gc.heap_size);
}

static PyValue
is_static_immortal(PyObject *self, PyValue arg)
{
    PyObject *op = PyValue_Object(arg);
    if (op == NULL) {
        return PyValue_NULL;
    }
    if (_Py_IsStaticImmortal(op)) {
        return PyValue_FromObject(Py_True);
    }
    return PyValue_FromObject(Py_False);
}

static PyValue
incref_decref_delayed(PyObject *self, PyValue op)
{
    return PyValue_FromObject(Py_None);
}

// Encode an exact int32 or non-NaN float as an inline stack value, check that
// the operations valid on any PyValue treat it as a value, then box it.
static PyValue
value_box_roundtrip(PyObject *self, PyValue v)
{
    PyObject *arg = PyValue_Object(v);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    PyValue ref;
    if (PyLong_CheckExact(arg)) {
        int32_t i;
        if (PyLong_AsInt32(arg, &i) < 0) {
            return PyValue_NULL;
        }
        ref = PyValue_FromInt32(i);
        if (!PyValue_IsInlineInt(ref) || PyValue_Int32(ref) != i
            || !_PyValue_BothInlineInt(ref, ref) || PyValue_Type(ref) != &PyLong_Type)
        {
            PyErr_SetString(PyExc_AssertionError, "bad inline int");
            return PyValue_NULL;
        }
    }
    else if (PyFloat_CheckExact(arg)) {
        double d = PyFloat_AS_DOUBLE(arg);
        if (isnan(d)) {
            PyErr_SetString(PyExc_ValueError, "NaN has no inline encoding");
            return PyValue_NULL;
        }
        ref = PyValue_FromDouble(d);
        double back = PyValue_Double(ref);
        if (!PyValue_IsInlineFloat(ref) || memcmp(&back, &d, sizeof(d)) != 0
            || PyValue_IsInlineInt(ref) || PyValue_Type(ref) != &PyFloat_Type)
        {
            PyErr_SetString(PyExc_AssertionError, "bad inline float");
            return PyValue_NULL;
        }
    }
    else {
        PyErr_SetString(PyExc_TypeError, "expected an exact int or float");
        return PyValue_NULL;
    }
    if (!PyValue_IsInline(ref) || _PyValue_IsPointerSpace(ref)
        || _PyValue_IsTaggedIndex(ref) || PyValue_IsNull(ref)
        || _PyValue_IsError(ref) || !_PyValue_IsValid(ref)
        || PyValue_Type(ref) != Py_TYPE(arg)
        || !PyValue_Is(ref, ref)
        || !_PyValue_IsInlineAt(&ref) || _PyValue_IsPointerSpaceAt(&ref)
        || PyValue_Is(ref, _PyValue_None))
    {
        PyErr_SetString(PyExc_AssertionError, "inline value predicates disagree");
        return PyValue_NULL;
    }
    PyObject *box = PyValue_Object(ref);
    if (box == NULL) {
        return PyValue_NULL;
    }
    // A box converts back to the canonical, inline value.
    if (PyValue_FromObject(box).bits != ref.bits) {
        PyErr_SetString(PyExc_AssertionError, "box is not canonicalised");
        return PyValue_NULL;
    }
    return PyValue_FromResult(box);
}

// The names of the frame's local variables that hold inline values.
static PyValue
inline_locals(PyObject *self, PyValue arg)
{
    PyObject *frame = PyValue_Object(arg);
    if (frame == NULL) {
        return PyValue_NULL;
    }
    if (!PyFrame_Check(frame)) {
        PyErr_SetString(PyExc_TypeError, "argument must be a frame");
        return PyValue_NULL;
    }
    _PyInterpreterFrame *f = ((PyFrameObject *)frame)->f_frame;
    PyCodeObject *co = _PyFrame_GetCode(f);
    PyObject *names = PySet_New(NULL);
    if (names == NULL) {
        return PyValue_NULL;
    }
    for (int i = 0; i < co->co_nlocalsplus; i++) {
        if (PyValue_IsInline(f->base[i]) &&
            PySet_Add(names, PyTuple_GET_ITEM(co->co_localsplusnames, i)) < 0)
        {
            Py_DECREF(names);
            return PyValue_NULL;
        }
    }
    return PyValue_FromResult(names);
}

#ifdef __EMSCRIPTEN__
#include "emscripten.h"

EM_JS(int, emscripten_set_up_async_input_device_js, (void), {
    let idx = 0;
    const encoder = new TextEncoder();
    const bufs = [
        encoder.encode("ab\n"),
        encoder.encode("fi\n"),
        encoder.encode("xy\n"),
    ];
    function sleep(t) {
        return new Promise(res => setTimeout(res, t));
    }
    FS.createAsyncInputDevice("/dev", "blah", async () => {
        await sleep(5);
        return bufs[(idx ++) % 3];
    });
    return !!Module._Py_EmscriptenStackSwitching;
});

static PyObject *
emscripten_set_up_async_input_device(PyObject *self, PyObject *Py_UNUSED(ignored)) {
    if (emscripten_set_up_async_input_device_js()) {
        Py_RETURN_TRUE;
    } else {
        Py_RETURN_FALSE;
    }
}
#endif

static PyValue
simple_pending_call(PyObject *self, PyValue arg)
{
    PyObject *callable = PyValue_Object(arg);
    if (callable == NULL) {
        return PyValue_NULL;
    }
    if (_PyEval_AddPendingCall(_PyInterpreterState_GET(), _pending_callback, Py_NewRef(callable), 0) < 0) {
        return PyValue_NULL;
    }

    return PyValue_FromObject(Py_None);
}

static PyValue
vectorcall_nop(PyValue callable, const PyValue *args,
               size_t nargsf, PyObject *kwnames)
{
    return PyValue_FromObject(Py_None);
}

static PyValue
set_vectorcall_nop(PyObject *self, PyValue arg)
{
    PyObject *func = PyValue_Object(arg);
    if (func == NULL) {
        return PyValue_NULL;
    }
    if (!PyFunction_Check(func)) {
        PyErr_SetString(PyExc_TypeError, "expected function");
        return PyValue_NULL;
    }

    ((PyFunctionObject*)func)->vectorcall = vectorcall_nop;
    return PyValue_FromObject(Py_None);
}

static PyValue
module_get_gc_hooks(PyObject *self, PyValue value)
{
    PyObject *arg = PyValue_Object(value);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    PyModuleObject *mod = (PyModuleObject *)arg;
    PyObject *traverse = NULL;
    PyObject *clear = NULL;
    PyObject *free = NULL;
    PyObject *result = NULL;
    traverse = PyLong_FromVoidPtr(mod->md_state_traverse);
    if (!traverse) {
        goto finally;
    }
    clear = PyLong_FromVoidPtr(mod->md_state_clear);
    if (!clear) {
        goto finally;
    }
    free = PyLong_FromVoidPtr(mod->md_state_free);
    if (!free) {
        goto finally;
    }
    result = PyTuple_FromArray((PyObject*[]){ traverse, clear, free }, 3);
finally:
    Py_XDECREF(traverse);
    Py_XDECREF(clear);
    Py_XDECREF(free);
    return PyValue_FromResult(result);
}


static void
check_threadstate_set_stack_protection(PyThreadState *tstate,
                                       void *start, size_t size)
{
    assert(PyUnstable_ThreadState_SetStackProtection(tstate, start, size) == 0);
    assert(!PyErr_Occurred());

    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    assert(ts->c_stack_top == (uintptr_t)start + size);
    assert(ts->c_stack_hard_limit <= ts->c_stack_soft_limit);
    assert(ts->c_stack_soft_limit < ts->c_stack_top);
}


static PyObject *
test_threadstate_set_stack_protection(PyObject *self, PyObject *Py_UNUSED(args))
{
    PyThreadState *tstate = PyThreadState_GET();
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    assert(!PyErr_Occurred());

    uintptr_t init_base = ts->c_stack_init_base;
    size_t init_top = ts->c_stack_init_top;

    // Test the minimum stack size
    size_t size = _PyOS_MIN_STACK_SIZE;
    void *start = (void*)(_Py_get_machine_stack_pointer() - size);
    check_threadstate_set_stack_protection(tstate, start, size);

    // Test a larger size
    size = 7654321;
    assert(size > _PyOS_MIN_STACK_SIZE);
    start = (void*)(_Py_get_machine_stack_pointer() - size);
    check_threadstate_set_stack_protection(tstate, start, size);

    // Test invalid size (too small)
    size = 5;
    start = (void*)(_Py_get_machine_stack_pointer() - size);
    assert(PyUnstable_ThreadState_SetStackProtection(tstate, start, size) == -1);
    assert(PyErr_ExceptionMatches(PyExc_ValueError));
    PyErr_Clear();

    // Test PyUnstable_ThreadState_ResetStackProtection()
    PyUnstable_ThreadState_ResetStackProtection(tstate);
    assert(ts->c_stack_init_base == init_base);
    assert(ts->c_stack_init_top == init_top);

    Py_RETURN_NONE;
}

#define NUM_GUARDS 100

static PyObject *
test_interp_guard_countdown(PyObject *self, PyObject *unused)
{
    PyThreadState *save_tstate = PyThreadState_Swap(NULL);

    // This test assumes that the interpreter has no guards active.
    // While this is currently true for the main interpreter as of writing,
    // this won't necessarily be true in the future. For the sake of
    // maintainance, we create a new interpreter to be sure that there aren't
    // any other guards.
    PyThreadState *interp_tstate = Py_NewInterpreter();
    assert(interp_tstate != NULL);
    PyInterpreterState *interp = PyInterpreterState_Get();
    assert(_PyInterpreterState_GuardCountdown(interp) == 0);

    PyInterpreterGuard *guards[NUM_GUARDS];
    for (int i = 0; i < NUM_GUARDS; ++i) {
        guards[i] = PyInterpreterGuard_FromCurrent();
        assert(guards[i] != 0);
        assert(_PyInterpreterState_GuardCountdown(interp) == i + 1);
    }

    for (int i = 0; i < NUM_GUARDS; ++i) {
        PyInterpreterGuard_Close(guards[i]);
        assert(_PyInterpreterState_GuardCountdown(interp) == (NUM_GUARDS - i - 1));
    }

    Py_EndInterpreter(interp_tstate);
    PyThreadState_Swap(save_tstate);
    Py_RETURN_NONE;
}

static PyObject *
test_interp_view_countdown(PyObject *self, PyObject *unused)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    PyInterpreterView *view = PyInterpreterView_FromCurrent();
    if (view == NULL) {
        return NULL;
    }
    assert(_PyInterpreterState_GuardCountdown(interp) == 0);

    PyInterpreterGuard *guards[NUM_GUARDS];

    for (int i = 0; i < NUM_GUARDS; ++i) {
        guards[i] = PyInterpreterGuard_FromView(view);
        assert(guards[i] != 0);
        assert(_PyInterpreterGuard_GetInterpreter(guards[i]) == interp);
        assert(_PyInterpreterState_GuardCountdown(interp) == i + 1);
    }

    for (int i = 0; i < NUM_GUARDS; ++i) {
        PyInterpreterGuard_Close(guards[i]);
        assert(_PyInterpreterState_GuardCountdown(interp) == (NUM_GUARDS - i - 1));
    }

    PyInterpreterView_Close(view);
    Py_RETURN_NONE;
}

#undef NUM_LOCKS

static PyValue
_pyerr_setkeyerror(PyObject *self, PyValue value)
{
    PyObject *arg = PyValue_Object(value);
    if (arg == NULL) {
        return PyValue_NULL;
    }
    // Test that _PyErr_SetKeyError() overrides the current exception
    // if an exception is set
    PyErr_NoMemory();

    _PyErr_SetKeyError(arg);

    assert(PyErr_Occurred());
    return PyValue_NULL;
}

static PyObject *
test_thread_state_ensure_from_view_interp_switch(PyObject *self, PyObject *unused)
{
    /* The main tstate is already attached and was NOT created by
     * PyThreadState_Ensure, so delete_on_release == 0. */
    PyInterpreterState *interp = _PyInterpreterState_GET();
    assert(interp != NULL);
    PyInterpreterView *view = PyInterpreterView_FromCurrent();
    assert(view != NULL);

    /* First Ensure/Release pair on this pre-existing tstate. */
    assert(_PyThreadState_GET() != NULL);
    PyThreadStateToken *t1 = PyThreadState_EnsureFromView(view);
    assert(t1 != NULL);
    assert(_PyInterpreterState_GuardCountdown(interp) == 1);
    PyThreadState_Release(t1);
    assert(_PyInterpreterState_GuardCountdown(interp) == 0);
    assert(_PyThreadState_GET() != NULL);

    /* tstate->ensure.owned_guard now points at the freed guard. */

    /* Re-attach: Bug B detaches us as a side effect (separate repro). */
    PyThreadState *save = PyThreadState_Swap(NULL);

    PyThreadStateToken *t2 = PyThreadState_EnsureFromView(view);
    assert(_PyInterpreterState_GuardCountdown(interp) == 1);
    assert(t2 != NULL);
    PyThreadState_Release(t2);
    assert(_PyInterpreterState_GuardCountdown(interp) == 0);
    assert(_PyThreadState_GET() == NULL);

    PyThreadState_Swap(save);

    /* In a release build (no assertion) the second Ensure silently
     * skipped storing its guard and Release decremented the global
     * counter from 0, wrapping it to GUARDS_NOT_ALLOWED.  All future
     * guard acquisitions then fail: */
    PyInterpreterGuard *g = PyInterpreterGuard_FromCurrent();
    assert(g != NULL);
    assert(_PyInterpreterState_GuardCountdown(interp) == 1);
    PyInterpreterGuard_Close(g);
    assert(_PyInterpreterState_GuardCountdown(interp) == 0);

    PyInterpreterView_Close(view);
    Py_RETURN_NONE;
}

static PyObject *
unicodewriter_overflow(PyObject *self, PyObject *unused)
{
    PyUnicodeWriter *writer = PyUnicodeWriter_Create(0);
    if (writer == NULL) {
        return NULL;
    }
    if (PyUnicodeWriter_WriteASCII(writer, "hello", -1) < 0) {
        PyUnicodeWriter_Discard(writer);
        return NULL;
    }

    _PyUnicodeWriter *impl = (_PyUnicodeWriter*)writer;
    PyObject *buffer = impl->buffer;
    Py_ssize_t index = PyUnicode_GET_LENGTH(buffer);
    PyUnicode_WRITE(impl->kind, impl->data, index, '#');  // overflow!

    // Spoiler: the function doesn't return if an overflow is detected
    // in debug mode
    return PyUnicodeWriter_Finish(writer);
}

/* Self interrupting context manager */

typedef struct {
    PyObject_HEAD
    int within;
} SelfInterruptingContextManagerObject;

static PyObject *
new_self_interrupting(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    SelfInterruptingContextManagerObject *self =
        (SelfInterruptingContextManagerObject *)type->tp_alloc(type, 0);
    if (self != NULL) {
        self->within = 0;
    }
    return (PyObject *)self;
}

static PyObject *
self_interrupting_enter(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    ((SelfInterruptingContextManagerObject *)op)->within = 1;
    PyThreadState *tstate = PyThreadState_Get();
    PyObject *ki = Py_NewRef(PyExc_KeyboardInterrupt);
    PyObject *old_exc = _Py_atomic_exchange_ptr(&tstate->async_exc, ki);
    _Py_set_eval_breaker_bit(tstate, _PY_ASYNC_EXCEPTION_BIT);
    Py_XDECREF(old_exc);

    return Py_NewRef(op);
}

static PyObject *
self_interrupting_within(PyObject *op, PyObject *Py_UNUSED(dummy))
{
    return PyBool_FromLong(((SelfInterruptingContextManagerObject *)op)->within);
}

static PyObject *
self_interrupting_exit(PyObject *op, PyObject *Py_UNUSED(args)) {
    ((SelfInterruptingContextManagerObject *)op)->within = 0;
    Py_RETURN_NONE;
}

static PyMethodDef self_interrupting_methods[] = {
    {"__enter__", self_interrupting_enter, METH_NOARGS, NULL},
    {"within", self_interrupting_within, METH_NOARGS, NULL},
    {"__exit__", self_interrupting_exit, METH_VARARGS, NULL},
    {NULL, NULL} /* sentinel */
};

static PyTypeObject SelfInterruptingContextManager_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "_testcapi.SelfInterruptingContextManager",
    sizeof(SelfInterruptingContextManagerObject),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE,
    .tp_new = new_self_interrupting,
    .tp_methods = self_interrupting_methods,
};


/* The tracing verifier (Python/gc_trace.c) */

static PyObject *
gc_span_stats(PyObject *self, PyObject *Py_UNUSED(args))
{
    static const char *const names[_PyGC_SPAN_STATS_COUNT] = {
        "allocations", "raw_requested", "retirements", "backing_allocations",
        "spans", "backing_bytes", "metadata_bytes", "free_slots",
        "occupied_slots", "occupied_raw_bytes", "initialized_slots", "index_bytes",
        "initialized_raw_bytes", "quarantined_slots", "quarantined_raw_bytes",
        "unpublished_slots", "unpublished_raw_bytes", "min_stride", "max_stride",
        "occupied_stride_bytes", "backing_slack", "marked_slots", "dead_slots",
        "retired_raw_bytes", "legacy_class_bytes", "shallow_slots",
    };
    uint64_t snapshot[_PyGC_SPAN_STATS_COUNT];
    _PyGC_SpanStats(_PyInterpreterState_GET(), snapshot);
    PyObject *dict = PyDict_New();
    if (dict == NULL) {
        return NULL;
    }
    for (int i = 0; i < _PyGC_SPAN_STATS_COUNT; i++) {
        PyObject *value = PyLong_FromUnsignedLongLong(snapshot[i]);
        if (value == NULL || PyDict_SetItemString(dict, names[i], value) < 0) {
            return NULL;
        }
    }
    return dict;
}

static PyValue
gc_span_owned(PyObject *self, PyValue arg)
{
    PyObject *object = PyValue_Object(arg);
    if (object == NULL) {
        return PyValue_NULL;
    }
    _PyGCSpanInfo info;
    int found = _PyGC_SpanLookup((uintptr_t)object, &info);
    return PyValue_FromResult(PyBool_FromLong(found == 1 && info.object == object));
}

static PyObject *
gc_span_storage_test(PyObject *self, PyObject *Py_UNUSED(args))
{
    int result = _PyGC_SpanTestStorage();
    if (result != 1) {
        PyErr_Format(PyExc_AssertionError, "span storage witness failed: %d", result);
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
gc_span_realloc_test(PyObject *self, PyObject *Py_UNUSED(args))
{
    int result = _PyGC_SpanTestRealloc();
    if (result != 1) {
        PyErr_Format(PyExc_AssertionError, "span realloc witness failed: %d", result);
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
gc_span_raw_route(PyObject *self, PyObject *Py_UNUSED(args))
{
    void *raw = PyObject_Malloc(256);
    if (raw == NULL) {
        return PyErr_NoMemory();
    }
    _PyGCSpanInfo info;
    int owned = _PyGC_SpanLookup((uintptr_t)raw, &info) == 1;
    PyObject_Free(raw);
    return PyBool_FromLong(owned);
}

static PyObject *
gc_span_collect_with_route(PyObject *self, PyObject *Py_UNUSED(args))
{
#ifdef WITH_MIMALLOC
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    struct _mimalloc_thread_state *m = &ts->mimalloc;
    mi_heap_t *heap = m->current_object_heap;
    int previous = m->coroutine_span_route;
    m->current_object_heap = &m->heaps[_Py_MIMALLOC_HEAP_GC];
    m->coroutine_span_route = 1;
    /* Like gc.collect(), run while the fixture disables automatic GC. */
    Py_ssize_t collected = _PyGC_Collect(
        _PyThreadState_GET(), NUM_GENERATIONS - 1, _Py_GC_REASON_MANUAL);
    int restored = m->coroutine_span_route == 1;
    m->coroutine_span_route = previous;
    m->current_object_heap = heap;
    if (collected == -1 && PyErr_Occurred()) {
        return NULL;
    }
    if (!restored) {
        PyErr_SetString(PyExc_AssertionError, "typed route was not restored");
        return NULL;
    }
#endif
    Py_RETURN_NONE;
}

static PyValue
gc_span_set_fault(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg) || PyValue_Int32(arg) < 0
        || PyValue_Int32(arg) > 7
        || _PyGC_SpanSetFault(_PyInterpreterState_GET(), PyValue_Int32(arg)) < 0)
    {
        PyErr_SetString(PyExc_ValueError, "debug spans and a fault point 0..7 required");
        return PyValue_NULL;
    }
    return PyValue_FromObject(Py_None);
}

static PyObject *
gc_span_failure(PyObject *self, PyObject *Py_UNUSED(args))
{
    uint64_t out[7];
    _PyGC_SpanFailure(_PyInterpreterState_GET(), out);
    return Py_BuildValue("(KKKKKKK)",
                         (unsigned long long)out[0], (unsigned long long)out[1],
                         (unsigned long long)out[2], (unsigned long long)out[3],
                         (unsigned long long)out[4], (unsigned long long)out[5],
                         (unsigned long long)out[6]);
}

static PyObject *
gc_span_partial_failure(PyObject *self, PyObject *Py_UNUSED(args))
{
    int result = _PyGC_SpanTestPartialFailure();
    if (result != 1) {
        if (!PyErr_Occurred()) {
            PyErr_Format(PyExc_AssertionError,
                         "span constructor-prefix failure witness: %d", result);
        }
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyValue
gc_span_quarantine_test(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg)
        || (PyValue_Int32(arg) != 0 && PyValue_Int32(arg) != 1))
    {
        PyErr_SetString(PyExc_ValueError, "expected 0 or 1");
        return PyValue_NULL;
    }
    uintptr_t address = 0;
    int result = _PyGC_SpanTestQuarantine(PyValue_Int32(arg), &address);
    if (result != 1) {
        PyErr_Format(PyExc_AssertionError, "span quarantine witness: %d", result);
        return PyValue_NULL;
    }
    return PyValue_FromResult(PyLong_FromVoidPtr((void *)address));
}

static PyValue
gc_span_address_state(PyObject *self, PyValue arg)
{
    PyObject *integer = PyValue_Object(arg);
    if (integer == NULL) {
        return PyValue_NULL;
    }
    void *address = PyLong_AsVoidPtr(integer);
    if (address == NULL && PyErr_Occurred()) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(PyLong_FromLong(
        _PyGC_SpanAddressState((uintptr_t)address)));
}

static PyObject *
gc_span_invalid_test(PyObject *self, PyObject *args)
{
    PyObject *object;
    int guard;
    if (!PyArg_ParseTuple(args, "Op", &object, &guard)) {
        return NULL;
    }
    int result = _PyGC_SpanTestInvalid(object, guard);
    PyErr_Format(PyExc_AssertionError, "invalid storage witness returned: %d", result);
    return NULL;
}

static PyObject *
gc_span_coro_from_function(PyObject *self, PyObject *args)
{
    PyObject *function;
    if (!PyArg_ParseTuple(args, "O!:gc_span_coro_from_function",
                          &PyFunction_Type, &function))
    {
        return NULL;
    }
    if (!(((PyCodeObject *)PyFunction_GET_CODE(function))->co_flags
          & CO_COROUTINE)) {
        PyErr_SetString(PyExc_TypeError, "expected an async function");
        return NULL;
    }
    PyThreadState *ts = _PyThreadState_GET();
    _PyValueRoot root;
    _PyThreadState_PushValueRoot(ts, &root);
    root.object = function;
    PyObject *result = PyObject_CallNoArgs(function);
    _PyThreadState_PopValueRoot(ts, &root);
    return result;
}

static void *
span_wrapper_malloc(void *ctx, size_t size)
{
    PyMemAllocatorEx *saved = ctx;
    return saved->malloc(saved->ctx, size);
}

static void *
span_wrapper_calloc(void *ctx, size_t n, size_t size)
{
    PyMemAllocatorEx *saved = ctx;
    return saved->calloc(saved->ctx, n, size);
}

static void *
span_wrapper_realloc(void *ctx, void *ptr, size_t size)
{
    PyMemAllocatorEx *saved = ctx;
    return saved->realloc(saved->ctx, ptr, size);
}

static void
span_wrapper_free(void *ctx, void *ptr)
{
    PyMemAllocatorEx *saved = ctx;
    saved->free(saved->ctx, ptr);
}

static PyObject *
gc_span_with_allocator(PyObject *self, PyObject *args)
{
    PyObject *callback;
    if (!PyArg_ParseTuple(args, "O", &callback)) {
        return NULL;
    }
    if (!_PyGC_SpanKnownAllocator()) {
        PyErr_SetString(PyExc_RuntimeError, "requires default or debug allocator");
        return NULL;
    }
    PyMemAllocatorEx saved;
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &saved);
    PyMemAllocatorEx wrapper = {&saved, span_wrapper_malloc, span_wrapper_calloc,
                                span_wrapper_realloc, span_wrapper_free};
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &wrapper);
    PyObject *result = PyObject_CallNoArgs(callback);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &saved);
    return result;
}

static PyObject *
verify_and_get_holes(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (_PyGC_TraceVerify(tstate) < 0) {
        Py_RETURN_NONE;
    }
    return _PyGC_TraceGetHoles(tstate->interp);
}

/* Run a full collection and verify it whatever the verification mode.
   Return the list of holes, or None if the verifier cannot run. */
static PyObject *
gc_verify(PyObject *self, PyObject *Py_UNUSED(args))
{
    return verify_and_get_holes();
}

/* The holes found by the last verification. */
static PyObject *
gc_verify_holes(PyObject *self, PyObject *Py_UNUSED(args))
{
    return _PyGC_TraceGetHoles(_PyInterpreterState_GET());
}

/* The number of verifications that ran in this interpreter. */
static PyObject *
gc_verify_count(PyObject *self, PyObject *Py_UNUSED(args))
{
    return PyLong_FromSsize_t(_PyGC_TraceCount(_PyInterpreterState_GET()));
}

/* The current interpreter's active live verifier: (mode, extra bits).
   Mode is 0 off, 1 retain, 2 kill; extra bits are 1 pymem and 2 structs. */
static PyObject *
gc_verify_mode(PyObject *self, PyObject *Py_UNUSED(args))
{
    int extra;
    int mode = _PyGC_TraceGetVerifyMode(_PyInterpreterState_GET(), &extra);
    return Py_BuildValue("(ii)", mode, extra);
}

static PyObject *
root_stats_dict(const _PyGCRootStats *s)
{
    static const char *const names[] = _PyGC_SCAN_CLASS_NAMES;
    PyObject *d = PyDict_New();
    if (d == NULL) {
        return NULL;
    }
#define SET(key, value) \
    do { \
        PyObject *v = PyLong_FromLongLong(value); \
        if (v == NULL || PyDict_SetItemString(d, (key), v) < 0) { \
            return NULL; \
        } \
    } while (0)
#define FIELD(name) SET(#name, s->name);
    _PyGC_ROOT_STATS_FIELDS(FIELD)
#undef FIELD
    for (int i = 0; i < _PyGC_SCAN_CLASSES; i++) {
        char key[32];
        PyOS_snprintf(key, sizeof(key), "%s_words", names[i]);
        SET(key, s->words[i]);
        PyOS_snprintf(key, sizeof(key), "%s_hits", names[i]);
        SET(key, s->hits[i]);
    }
#undef SET
    return d;
}

/* Simulate the signal's arrival, then collect, as a signal that arrives
   while a collection marks: the collection's queue of weak reference
   callbacks and finalizers waits for the eval breaker, which handles the
   signal first. */
static PyValue
gc_collect_with_signal(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg)) {
        PyErr_SetString(PyExc_TypeError, "a signal number");
        return PyValue_NULL;
    }
    if (PyErr_SetInterruptEx(PyValue_Int32(arg)) < 0) {
        PyErr_SetString(PyExc_ValueError, "not a signal Python handles");
        return PyValue_NULL;
    }
    (void)PyGC_Collect();
    return PyValue_FromObject(Py_None);
}

/* The live collector's root-phase counters (note 11 section 9): a dict
   with "total", summed over this interpreter's collections, and "last",
   its last collection. */
static PyObject *
gc_root_stats(PyObject *self, PyObject *Py_UNUSED(args))
{
    _PyGCRootStats total, last;
    _PyGC_LiveGetRootStats(_PyInterpreterState_GET(), &total, &last);
    PyObject *t = root_stats_dict(&total);
    if (t == NULL) {
        return NULL;
    }
    PyObject *l = root_stats_dict(&last);
    if (l == NULL) {
        return NULL;
    }
    return Py_BuildValue("{sNsN}", "total", t, "last", l);
}

/* The stack walk's descriptor for a lookup pc (an int), or None. */
static PyObject *
frame_descriptor(PyObject *arg)
{
    uintptr_t pc = (uintptr_t)PyLong_AsVoidPtr(arg);
    if (pc == 0 && PyErr_Occurred()) {
        return NULL;
    }
    _PyGCFrameDesc d;
    if (_PyGC_DecodeDescriptor(pc, &d) < 0) {
        Py_RETURN_NONE;
    }
    PyObject *rules = PyList_New(_PyGC_NSAVED);
    if (rules == NULL) {
        return NULL;
    }
    for (int i = 0; i < _PyGC_NSAVED; i++) {
        PyObject *r = d.rule[i] == _PyGC_RULE_OFFSET
            ? PyLong_FromLong(d.off[i])
            : PyUnicode_FromString(d.rule[i] == _PyGC_RULE_SAME
                                   ? "same" : "undefined");
        if (r == NULL) {
            Py_DECREF(rules);
            return NULL;
        }
        PyList_SET_ITEM(rules, i, r);
    }
    return Py_BuildValue("{sNsNsisisisNsi}",
                         "start", PyLong_FromVoidPtr((void *)d.func_start),
                         "end", PyLong_FromVoidPtr((void *)d.func_end),
                         "cfa_reg", d.cfa_reg, "cfa_off", d.cfa_off,
                         "ra_off", d.ra_off, "saved", rules,
                         "extension", d.extension);
}

static PyValue
gc_frame_descriptor(PyObject *self, PyValue arg)
{
    PyObject *op = PyValue_Object(arg);
    if (op == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(frame_descriptor(op));
}

struct walk_record {
    PyObject *frames;
    int failed;
    // gc_walk_precise_regs(): the register words given to precise frames,
    // as the index of the frame, and that frame's extent
    PyObject *regs;
    uintptr_t sp, cfa;
};

static void
walk_record_scan(void *arg, uintptr_t start, uintptr_t end)
{
}

static void
walk_record_frame(void *arg, uintptr_t pc, uintptr_t sp, uintptr_t cfa,
                  int cls)
{
    struct walk_record *r = arg;
    if (r->failed) {
        return;
    }
    PyObject *item = Py_BuildValue("(NNNi)", PyLong_FromVoidPtr((void *)pc),
                                   PyLong_FromVoidPtr((void *)sp),
                                   PyLong_FromVoidPtr((void *)cfa), cls);
    if (item == NULL || PyList_Append(r->frames, item) < 0) {
        r->failed = 1;
    }
    Py_XDECREF(item);
    r->sp = sp;
    r->cfa = cfa;
}

/* A precise frame's words: those outside its extent are registers pending
   when it called, which the walk gives to it. */
static void
walk_record_precise(void *arg, uintptr_t start, uintptr_t end)
{
    struct walk_record *r = arg;
    if (r->failed || (r->sp <= start && start < r->cfa)) {
        return;
    }
    PyObject *index = PyLong_FromSsize_t(PyList_GET_SIZE(r->frames) - 1);
    if (index == NULL || PyList_Append(r->regs, index) < 0) {
        r->failed = 1;
    }
    Py_XDECREF(index);
}

/* Walk this thread's stack from here: the frames as gc_walk_here() gives
   them; the frame index of each register word given to a precise frame;
   and the bounds of the preserve_none handlers' section, or None. */
static PyObject *
gc_walk_precise_regs(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    struct walk_record r = {PyList_New(0), 0, PyList_New(0), 0, 0};
    if (r.frames == NULL || r.regs == NULL) {
        Py_XDECREF(r.frames);
        Py_XDECREF(r.regs);
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    _PyGCWalk w = {
        .scan = walk_record_scan,
        .precise = walk_record_precise,
        .frame = walk_record_frame,
        .arg = &r,
        .top = ts->c_stack_top,
    };
    _PyGCContext ctx;
    _PyGC_CaptureCaller(&ctx);
    (void)_PyGC_WalkStack(&w, &ctx);
    if (r.failed) {
        Py_DECREF(r.frames);
        Py_DECREF(r.regs);
        return NULL;
    }
    uintptr_t start, stop;
    PyObject *section = _PyGC_PreservesNothingSection(&start, &stop)
        ? Py_BuildValue("(NN)", PyLong_FromVoidPtr((void *)start),
                        PyLong_FromVoidPtr((void *)stop))
        : Py_NewRef(Py_None);
    if (section == NULL) {
        Py_DECREF(r.frames);
        Py_DECREF(r.regs);
        return NULL;
    }
    return Py_BuildValue("(NNN)", r.frames, r.regs, section);
}

/* Walk this thread's stack from here: a list of (pc, sp, cfa, class) and
   whether the walk fell back. */
static PyObject *
gc_walk_here(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    struct walk_record r = {PyList_New(0), 0};
    if (r.frames == NULL) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    _PyGCWalk w = {
        .scan = walk_record_scan,
        .frame = walk_record_frame,
        .arg = &r,
        .top = ts->c_stack_top,
    };
    _PyGCContext ctx;
    _PyGC_CaptureCaller(&ctx);
    int fell_back = _PyGC_WalkStack(&w, &ctx);
    if (r.failed) {
        Py_DECREF(r.frames);
        return NULL;
    }
    return Py_BuildValue("(Ni)", r.frames, fell_back);
}

/* Arm one collection at site (_PyGC_SITE_*) on this thread; 0 disarms.
   Returns the collections the sites have run on this thread. */
static PyValue
gc_collect_at(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg)) {
        PyErr_SetString(PyExc_TypeError, "a site number");
        return PyValue_NULL;
    }
    int site = PyValue_Int32(arg);
    if (site < 0 || site >= _PyGC_SITE_COUNT) {
        PyErr_SetString(PyExc_ValueError, "no such site");
        return PyValue_NULL;
    }
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    ts->gc_trace.inject_site = site;
    return PyValue_FromResult(PyLong_FromLongLong(ts->gc_trace.injected));
}

/* callable("first", "second", 3), built by Py_VaBuildStack(), whose
   do_mkstack() is an injection site */
static PyValue
gc_call_built(PyObject *self, PyValue arg)
{
    PyObject *callable = PyValue_Object(arg);
    if (callable == NULL) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(
        PyObject_CallFunction(callable, "ssi", "first", "second", 3));
}

/* 6d rung 4: a getset setter that stores into a PyObject * field boxes
   the value at its top, as the hand-written setters do.  The box is held
   by a C local, which the stack scan covers, until the field takes it;
   _PyGC_SITE_SETTER_BOX collects in between. */
typedef struct {
    PyObject_HEAD
    PyObject *field;
} SetterBoxObject;

static PyValue
setterbox_get_field(PyObject *op, void *Py_UNUSED(closure))
{
    PyObject *field = ((SetterBoxObject *)op)->field;
    return PyValue_FromObject(field != NULL ? field : Py_None);
}

static int
setterbox_set_field(PyObject *op, PyValue value, void *Py_UNUSED(closure))
{
    if (PyValue_IsNull(value)) {
        PyErr_SetString(PyExc_AttributeError, "cannot delete field");
        return -1;
    }
    PyObject *box = PyValue_Object(value);
    if (box == NULL) {
        return -1;
    }
    _PyGC_INJECT(_PyThreadState_GET(), _PyGC_SITE_SETTER_BOX);
    Py_XSETREF(((SetterBoxObject *)op)->field, Py_NewRef(box));
    return 0;
}

static int
setterbox_traverse(PyObject *op, visitproc visit, void *arg)
{
    Py_VISIT(Py_TYPE(op));
    Py_VISIT(((SetterBoxObject *)op)->field);
    return 0;
}

static int
setterbox_clear(PyObject *op)
{
    Py_CLEAR(((SetterBoxObject *)op)->field);
    return 0;
}

static void
setterbox_dealloc(PyObject *op)
{
    PyTypeObject *tp = Py_TYPE(op);
    PyObject_GC_UnTrack(op);
    (void)setterbox_clear(op);
    tp->tp_free(op);
    Py_DECREF(tp);
}

static PyGetSetDef setterbox_getset[] = {
    {"field", setterbox_get_field, setterbox_set_field, NULL},
    {NULL},
};

static PyType_Slot setterbox_slots[] = {
    {Py_tp_new, PyType_GenericNew},
    {Py_tp_getset, setterbox_getset},
    {Py_tp_traverse, setterbox_traverse},
    {Py_tp_clear, setterbox_clear},
    {Py_tp_dealloc, setterbox_dealloc},
    {0, NULL},
};

static PyType_Spec setterbox_spec = {
    .name = "_testinternalcapi.SetterBox",
    .basicsize = sizeof(SetterBoxObject),
    .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .slots = setterbox_slots,
};

/* Collect through the inline path, which queues callbacks for the eval
   breaker, then return callable(arg) without reaching the eval loop in
   between. */
static PyObject *
gc_collect_inline_then(PyObject *self, PyObject *args)
{
    PyObject *callable, *arg;
    if (!PyArg_ParseTuple(args, "OO", &callable, &arg)) {
        return NULL;
    }
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    int64_t before = ts->gc_trace.injected;
    _PyGC_InjectCollect((PyThreadState *)ts);
    if (ts->gc_trace.injected == before) {
        PyErr_SetString(PyExc_RuntimeError, "the collector cannot run here");
        return NULL;
    }
    return PyObject_CallOneArg(callable, arg);
}

/* A child-process fixture for the first receiving GIL acquisition after
   an inline collection.  The collector cannot start until the receiver is
   in C; it then publishes its queue and stays blocked until Python has
   checked the receiver's one safepoint.  No Python runs in the handshake. */
static PyEvent queue_ready_go;
static PyEvent queue_ready_queued;
static PyEvent queue_ready_release;

#define QUEUE_READY_TIMEOUT ((PyTime_t)30 * 1000 * 1000 * 1000)

static int
queue_ready_wait(PyEvent *event)
{
    if (!PyEvent_WaitTimed(event, QUEUE_READY_TIMEOUT, 1)) {
        PyErr_SetString(PyExc_TimeoutError, "queue readiness handshake timed out");
        return -1;
    }
    return 0;
}

static PyObject *
gc_queue_ready_collect(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    if (queue_ready_wait(&queue_ready_go) < 0) {
        return NULL;
    }
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)_PyThreadState_GET();
    int64_t before = ts->gc_trace.injected;
    _PyGC_InjectCollect((PyThreadState *)ts);
    _PyEvent_Notify(&queue_ready_queued);
    if (queue_ready_wait(&queue_ready_release) < 0) {
        return NULL;
    }
    if (ts->gc_trace.injected == before) {
        PyErr_SetString(PyExc_AssertionError, "inline collection did not run");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
gc_queue_ready_receive(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    // Drain an earlier GC request before the collector is allowed to run.
    // Otherwise a stale event could conceal missing queue publication.
    if (PyErr_CheckSignals() < 0) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    if (_Py_eval_breaker_bit_is_set(tstate, _PY_GC_SCHEDULED_BIT)) {
        PyErr_SetString(PyExc_AssertionError, "an old GC event is still pending");
        return NULL;
    }
    _PyEvent_Notify(&queue_ready_go);
    int queued;
    // Always detach once, including when the collector already notified us.
    Py_BEGIN_ALLOW_THREADS
    queued = PyEvent_WaitTimed(&queue_ready_queued, QUEUE_READY_TIMEOUT, 0);
    Py_END_ALLOW_THREADS
    if (!queued) {
        PyErr_SetString(PyExc_TimeoutError, "inline collection did not finish");
        return NULL;
    }
    int scheduled = _Py_eval_breaker_bit_is_set(tstate, _PY_GC_SCHEDULED_BIT);
    PyInterpreterState *interp = tstate->interp;
    PyObject *before = _PyGC_LiveQueueInfo(interp);
    if (before == NULL || PyErr_CheckSignals() < 0) {
        return NULL;
    }
    PyObject *after = _PyGC_LiveQueueInfo(interp);
    if (after == NULL) {
        return NULL;
    }
    return Py_BuildValue("(NNi)", before, after, scheduled);
}

static PyObject *
gc_queue_ready_release(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    _PyEvent_Notify(&queue_ready_release);
    Py_RETURN_NONE;
}

/* A reference tracer that, against its contract, allocates on each
   creation event, run over n allocations under PYTHON_GCSTRESS=1: no
   collection may start inside it (10a-1b.md item 3).  Returns (events,
   collections inside the tracer, collections in all). */
static struct {
    int depth;
    int64_t events;
    int64_t inside;
} alloc_tracer_state;

static int
alloc_tracer(PyObject *obj, PyRefTracerEvent event, void *data)
{
    if (event != PyRefTracer_CREATE || alloc_tracer_state.depth) {
        return 0;
    }
    alloc_tracer_state.depth = 1;
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyGCRootStats before, after, last;
    _PyGC_LiveGetRootStats(interp, &before, &last);
    PyObject *junk = PyBytes_FromStringAndSize(NULL, 64);
    if (junk == NULL) {
        PyErr_Clear();
    }
    _PyGC_LiveGetRootStats(interp, &after, &last);
    alloc_tracer_state.events++;
    alloc_tracer_state.inside += after.collections - before.collections;
    alloc_tracer_state.depth = 0;
    return 0;
}

static PyValue
gc_alloc_in_reftracer(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg) || PyValue_Int32(arg) < 0) {
        PyErr_SetString(PyExc_ValueError, "a count of allocations");
        return PyValue_NULL;
    }
    int32_t n = PyValue_Int32(arg);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    void *old_data;
    PyRefTracer old = PyRefTracer_GetTracer(&old_data);
    memset(&alloc_tracer_state, 0, sizeof(alloc_tracer_state));
    _PyGCRootStats before, after, last;
    _PyGC_LiveGetRootStats(interp, &before, &last);
    if (PyRefTracer_SetTracer(alloc_tracer, NULL) < 0) {
        return PyValue_NULL;
    }
    int old_stress = _PyGC_LiveGetStress();
    _PyGC_LiveSetStress(interp, 1);
    for (int32_t i = 0; i < n; i++) {
        PyObject *item = PyList_New(0);
        if (item == NULL) {
            break;
        }
    }
    _PyGC_LiveSetStress(interp, old_stress);
    (void)PyRefTracer_SetTracer(old, old_data);
    if (PyErr_Occurred()) {
        return PyValue_NULL;
    }
    _PyGC_LiveGetRootStats(interp, &after, &last);
    return PyValue_FromResult(Py_BuildValue(
        "(LLL)", (long long)alloc_tracer_state.events,
        (long long)alloc_tracer_state.inside,
        (long long)(after.collections - before.collections)));
}

/* The configured process-wide allocation interval, without changing it. */
static PyObject *
gc_get_stress(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    return PyLong_FromLong(_PyGC_LiveGetStress());
}

/* PYTHON_GCSTRESS=every from now on; 0 turns it off */
static PyValue
gc_set_stress(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg) || PyValue_Int32(arg) < 0) {
        PyErr_SetString(PyExc_ValueError, "a count of allocations");
        return PyValue_NULL;
    }
    _PyGC_LiveSetStress(_PyInterpreterState_GET(), PyValue_Int32(arg));
    return PyValue_FromObject(Py_None);
}

/* Temporary experiment control; normal gc.collect(0) is the minor consumer.
   Keep the opt-in out of the public GC configuration until its usefulness and
   supported modes have been evaluated. */
static PyValue
gc_set_young_enabled(PyObject *self, PyValue arg)
{
    if (!PyValue_IsInlineInt(arg)
        || (PyValue_Int32(arg) != 0 && PyValue_Int32(arg) != 1))
    {
        PyErr_SetString(PyExc_ValueError, "expected 0 or 1");
        return PyValue_NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    struct _gc_runtime_state *gc = &interp->gc;
    if (gc->collecting || gc->sweeping || gc->queue_draining) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot change young mode during collection or delivery");
        return PyValue_NULL;
    }
    int enabled = PyValue_Int32(arg);
    if (enabled) {
#if !defined(WITH_MIMALLOC) || defined(Py_GIL_DISABLED)
        PyErr_SetString(PyExc_RuntimeError,
                        "experimental minor requires GIL and mimalloc");
        return PyValue_NULL;
#else
        int extra;
        if (!_Py_IsMainInterpreter(interp)
            || _PyGC_TraceGetVerifyMode(interp, &extra) != 0
            || _PyGC_LiveGetStress() != 0)
        {
            PyErr_SetString(PyExc_RuntimeError,
                            "experimental minor requires main interpreter, "
                            "verifier and stress off");
            return PyValue_NULL;
        }
#endif
    }
    int previous = gc->young_enabled;
    gc->young_enabled = enabled;
    return PyValue_FromInt32(previous);
}

/* A static type that only gc_ready_static_type() readies, as an extension
   module readies its static types: the header leaves ob_type to
   PyType_Ready(), which allocates before it sets it. */
static PyTypeObject LateStatic_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "_testinternalcapi.LateStatic",
    .tp_basicsize = sizeof(PyObject),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

static PyObject *
gc_ready_static_type(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    if (PyType_Ready(&LateStatic_Type) < 0) {
        return NULL;
    }
    return Py_NewRef(&LateStatic_Type);
}

/* Call callable while a core frame holds [None] only in a PyMem block, and
   return the list if give_back is set (_PyGC_TestHoldInCoreMem()). */
static PyObject *
gc_hold_in_core_mem(PyObject *self, PyObject *args)
{
    PyObject *callable;
    int give_back;
    if (!PyArg_ParseTuple(args, "Op", &callable, &give_back)) {
        return NULL;
    }
    return _PyGC_TestHoldInCoreMem(callable, give_back);
}

static PyObject *
gc_verify_carrier_origins(PyObject *self, PyObject *args)
{
    int shape, reverse;
    if (!PyArg_ParseTuple(args, "ip", &shape, &reverse)) {
        return NULL;
    }
    return _PyGC_TestCarrierOrigins(shape, reverse);
}

/* _PyGC_TestBorrowAcross(container, callback, kind). */
static PyObject *
gc_borrow_across(PyObject *self, PyObject *args)
{
    PyObject *container, *callback;
    int kind;
    if (!PyArg_ParseTuple(args, "OOi", &container, &callback, &kind)) {
        return NULL;
    }
    if (kind & _PyGC_BORROW_WEAK ? !PyWeakref_CheckRef(container)
                                 : !PyList_Check(container)
                                   || PyList_GET_SIZE(container) < 1) {
        PyErr_SetString(PyExc_TypeError,
                        "a weak reference, or a list of one item or more");
        return NULL;
    }
    return _PyGC_TestBorrowAcross(container, callback, kind);
}

/* Push a frame for func that is never linked into the chain, with [None]
   in its first slot, and report whether the frame roots reach the list,
   with the frame holding it and with the slot cleared.  With cross, frames
   pushed and never initialized follow it until the data stack moves to a
   new chunk, so that the frame is in an earlier chunk under frames that
   the collector must skip (note 11 section 4.4). */
static PyObject *
gc_frames_off_chain(PyObject *self, PyObject *args)
{
    PyObject *func;
    int cross;
    if (!PyArg_ParseTuple(args, "O!p", &PyFunction_Type, &func, &cross)) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    PyCodeObject *code = (PyCodeObject *)((PyFunctionObject *)func)->func_code;
    PyObject *obj = PyList_New(0);
    if (obj == NULL || PyList_Append(obj, Py_None) < 0) {
        Py_XDECREF(obj);
        return NULL;
    }
    _PyInterpreterFrame *frame =
        _PyThreadState_PushFrame(tstate, code->co_framesize);
    if (frame == NULL) {
        Py_DECREF(obj);
        return PyErr_NoMemory();
    }
    _PyFrame_Initialize(tstate, frame, PyValue_FromObject(Py_NewRef(func)),
                        NULL, code, frame->base, 0, NULL);
    frame->base[0] = PyValue_FromObject(obj);
    _PyInterpreterFrame *fillers[64];
    int nfillers = 0;
    _PyStackChunk *chunk = tstate->datastack_chunk;
    while (cross && tstate->datastack_chunk == chunk
           && nfillers < (int)Py_ARRAY_LENGTH(fillers))
    {
        _PyInterpreterFrame *f = _PyThreadState_PushFrame(tstate, 1024);
        if (f == NULL) {
            break;
        }
        fillers[nfillers++] = f;
    }
    int crossed = tstate->datastack_chunk != chunk;
    int with = _PyGC_TraceLiveRootsOf(tstate, (uintptr_t)obj);
    frame->base[0] = PyValue_NULL;
    int without = _PyGC_TraceLiveRootsOf(tstate, (uintptr_t)obj);
    while (nfillers > 0) {
        _PyThreadState_PopFrame(tstate, fillers[--nfillers]);
    }
    Py_DECREF(func);
    _PyThreadState_PopFrame(tstate, frame);
    Py_DECREF(obj);
    if (with < 0 || without < 0) {
        return NULL;
    }
    return Py_BuildValue("(iii)", (with & _PyGC_TRACE_ROOT_FRAMES) != 0,
                         (without & _PyGC_TRACE_ROOT_FRAMES) != 0, crossed);
}

/* Is op reached from the thread states' roots, which hold the value
   roots and spans?  -1 on error. */
static int
in_value_roots(PyObject *op)
{
    int r = _PyGC_TraceLiveRootsOf(_PyThreadState_GET(), (uintptr_t)op);
    return r < 0 ? -1 : (r & _PyGC_TRACE_ROOT_TSTATE) != 0;
}

#define SPAN_EXPECT(op, want, what) \
    do { \
        int _r = in_value_roots(op); \
        if (_r < 0) { \
            goto error; \
        } \
        if (_r != (want)) { \
            PyErr_Format(PyExc_AssertionError, "%s: %s", (what), \
                         (want) ? "not visited" : "still visited"); \
            goto error; \
        } \
    } while (0)

/* The collector visits a span's values from base[0] to base[n - 1]: only
   appended values, NULL and inline ones skipped, a raw box as the box, a
   rebased buffer, and nothing once popped; a one-value root is a span of
   one. */
static PyObject *
test_value_spans(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *a = NULL, *b = NULL, *c = NULL, *box = NULL;
    _PyValueRoot span, one;
    int pushed = 0;
    PyValue *buf = PyMem_Malloc(4 * sizeof(PyValue));
    if (buf == NULL) {
        return PyErr_NoMemory();
    }
    a = PyList_New(0);
    b = PyList_New(0);
    c = PyList_New(0);
    box = PyFloat_FromDouble(1.5);
    if (a == NULL || b == NULL || c == NULL || box == NULL) {
        goto error;
    }
    _PyThreadState_PushValueSpan(tstate, &span, buf);
    pushed = 1;
    _PyValueSpan_Append(&span, PyValue_FromObject(a));
    // Stored past the prefix, not appended: not visited
    buf[1] = PyValue_FromObject(b);
    SPAN_EXPECT(a, 1, "an appended value");
    SPAN_EXPECT(b, 0, "a value past the span");
    _PyValueSpan_Append(&span, PyValue_NULL);
    _PyValueSpan_Append(&span, PyValue_FromInt32(7));
    _PyValueSpan_Append(&span, _PyValue_FromBits((uintptr_t)box));
    if (buf[3].bits != (uintptr_t)box) {
        PyErr_SetString(PyExc_AssertionError, "a raw box was canonicalized");
        goto error;
    }
    SPAN_EXPECT(box, 1, "a raw box");
    PyValue *moved = PyMem_Realloc(buf, 64 * sizeof(PyValue));
    if (moved == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    buf = moved;
    _PyValueSpan_Rebase(&span, buf);
    SPAN_EXPECT(a, 1, "a value after a rebase");
    _PyThreadState_PopValueRoot(tstate, &span);
    pushed = 0;
    SPAN_EXPECT(a, 0, "a popped span's value");

    _PyThreadState_PushValueRoot(tstate, &one);
    one.object = c;
    SPAN_EXPECT(c, 1, "a one-value root");
    _PyThreadState_PopValueRoot(tstate, &one);
    SPAN_EXPECT(c, 0, "a popped one-value root");
    PyMem_Free(buf);
    Py_RETURN_NONE;

error:
    if (pushed) {
        _PyThreadState_PopValueRoot(tstate, &span);
    }
    PyMem_Free(buf);
    return NULL;
}

#undef SPAN_EXPECT

/* The classes of roots that keep the object at an address (an int, so that
   the argument does not keep it), as a _PyGC_TRACE_ROOT_* mask. */
static PyValue
gc_live_roots_of(PyObject *self, PyValue arg)
{
    PyObject *addr = PyValue_Object(arg);
    if (addr == NULL) {
        return PyValue_NULL;
    }
    void *p = PyLong_AsVoidPtr(addr);
    if (p == NULL && PyErr_Occurred()) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(PyLong_FromLong(
        _PyGC_TraceLiveRootsOf(_PyThreadState_GET(), (uintptr_t)p)));
}

static int
byteswriter_expect_root(PyObject *obj, int expected, const char *stage)
{
#ifndef Py_GIL_DISABLED
    PyThreadState *tstate = _PyThreadState_GET();
    _PyValueRoot guard;
    _PyThreadState_PushValueRoot(tstate, &guard);
    guard.object = obj;
    int roots = _PyGC_TraceLiveRootsOf(tstate, (uintptr_t)obj);
    int rc = 0;
    if (roots < 0) {
        PyErr_NoMemory();
        rc = -1;
    }
    else if (((roots & _PyGC_TRACE_ROOT_INTERP) != 0) != expected) {
        // Keep a separate thread root even when the tested registration fails.
        PyErr_Format(PyExc_AssertionError, "%s: writer owner %s registered",
                     stage, expected ? "not" : "still");
        rc = -1;
    }
    _PyThreadState_PopValueRoot(tstate, &guard);
    return rc;
#else
    return 0;
#endif
}

/* The INTERP root class, rather than conservative-stack survival, must own
   the heap buffer.  Finish results get a separate fixture root immediately. */
static PyObject *
gc_byteswriter_roots(PyObject *self, PyObject *args)
{
    int use_bytearray;
    if (!PyArg_ParseTuple(args, "p:gc_byteswriter_roots", &use_bytearray)) {
        return NULL;
    }
    PyThreadState *tstate = _PyThreadState_GET();
    _PyValueRoot result_root;
    _PyThreadState_PushValueRoot(tstate, &result_root);
    PyBytesWriter *writer = NULL;
    PyObject *result = NULL;

    for (int small = 0; small < 2; small++) {
        Py_ssize_t initial = small ? 16 : 512;
        writer = use_bytearray ? _PyBytesWriter_CreateByteArray(initial)
                               : PyBytesWriter_Create(initial);
        if (writer == NULL) {
            goto error;
        }
        memset(PyBytesWriter_GetData(writer), 'a', initial);
        if (!small && byteswriter_expect_root(writer->obj, 1, "create") < 0) {
            goto error;
        }
        if (PyBytesWriter_Resize(writer, 1024) < 0) {
            goto error;
        }
        if (byteswriter_expect_root(writer->obj, 1, "grow") < 0) {
            goto error;
        }
        for (Py_ssize_t i = 0; i < initial; i++) {
            if (_PyBytesWriter_GetData(writer)[i] != 'a') {
                PyErr_SetString(PyExc_AssertionError, "writer lost its prefix");
                goto error;
            }
        }
        memset(PyBytesWriter_GetData(writer), 'a', 1024);
        if (PyBytesWriter_Resize(writer, PY_SSIZE_T_MAX) == 0) {
            PyErr_SetString(PyExc_AssertionError, "oversized resize succeeded");
            goto error;
        }
        if (!PyErr_ExceptionMatches(PyExc_MemoryError)
            && !PyErr_ExceptionMatches(PyExc_OverflowError))
        {
            goto error;
        }
        PyErr_Clear();
        if (byteswriter_expect_root(writer->obj, 1, "failed resize") < 0) {
            goto error;
        }
        (void)PyGC_Collect();
        result = PyBytesWriter_FinishWithSize(writer, 513);
        writer = NULL;
        result_root.object = result;
        if (result == NULL) {
            goto error;
        }
        if (byteswriter_expect_root(result, 0, "finish") < 0) {
            goto error;
        }
        (void)PyGC_Collect();
        if (!Py_IS_TYPE(result, use_bytearray ? &PyByteArray_Type : &PyBytes_Type)) {
            PyErr_SetString(PyExc_AssertionError, "wrong writer result type");
            goto error;
        }
        Py_ssize_t size = use_bytearray ? PyByteArray_GET_SIZE(result)
                                       : PyBytes_GET_SIZE(result);
        const char *data = use_bytearray ? PyByteArray_AS_STRING(result)
                                        : PyBytes_AS_STRING(result);
        if (size != 513) {
            PyErr_SetString(PyExc_AssertionError, "wrong writer result size");
            goto error;
        }
        for (Py_ssize_t i = 0; i < size; i++) {
            if (data[i] != 'a') {
                PyErr_SetString(PyExc_AssertionError, "writer lost its contents");
                goto error;
            }
        }
        result_root.object = NULL;
        Py_CLEAR(result);
    }

    writer = use_bytearray ? _PyBytesWriter_CreateByteArray(512)
                           : PyBytesWriter_Create(512);
    if (writer == NULL || byteswriter_expect_root(writer->obj, 1, "discard") < 0) {
        goto error;
    }
    PyBytesWriter_Discard(writer);
    writer = NULL;
    (void)PyGC_Collect();

    writer = use_bytearray ? _PyBytesWriter_CreateByteArray(512)
                           : PyBytesWriter_Create(512);
    if (writer == NULL) {
        goto error;
    }
    result = PyBytesWriter_FinishWithSize(writer, -1);
    writer = NULL;
    result_root.object = result;
    if (result != NULL || !PyErr_ExceptionMatches(PyExc_ValueError)) {
        PyErr_SetString(PyExc_AssertionError, "invalid finish did not fail");
        goto error;
    }
    PyErr_Clear();
    (void)PyGC_Collect();

    writer = use_bytearray ? _PyBytesWriter_CreateByteArray(PY_SSIZE_T_MAX)
                           : PyBytesWriter_Create(PY_SSIZE_T_MAX);
    if (writer != NULL) {
        PyErr_SetString(PyExc_AssertionError, "oversized creation succeeded");
        goto error;
    }
    if (!PyErr_ExceptionMatches(PyExc_MemoryError)
        && !PyErr_ExceptionMatches(PyExc_OverflowError))
    {
        goto error;
    }
    PyErr_Clear();
    (void)PyGC_Collect();
    _PyThreadState_PopValueRoot(tstate, &result_root);
    Py_RETURN_NONE;

error:
    PyBytesWriter_Discard(writer);
    _PyThreadState_PopValueRoot(tstate, &result_root);
    Py_XDECREF(result);
    return NULL;
}

/* gc_stack_hits([addr]) -> (hits, dropped): the stack hits listed since
   the last call (PYTHON_GCSTACKHITS=1), those of the object at addr if it
   is given, and clears them.  Each hit is (object address, type name, word
   address or 0 for a register, word value, frame owner, the word's offset
   from the frame's sp, the frame's size, "stack" or "regs", collection). */
static PyObject *
gc_stack_hits(PyObject *self, PyObject *args)
{
    PyObject *addr_obj = NULL;
    if (!PyArg_ParseTuple(args, "|O", &addr_obj)) {
        return NULL;
    }
    uintptr_t addr = 0;
    if (addr_obj != NULL) {
        addr = (uintptr_t)PyLong_AsVoidPtr(addr_obj);
        if (addr == 0 && PyErr_Occurred()) {
            return NULL;
        }
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    size_t n;
    int64_t dropped;
    const _PyGCStackHit *hits = _PyGC_TraceStackHits(interp, &n, &dropped);
    size_t count = n;
    PyObject *list = PyList_New(0);
    if (list == NULL) {
        return NULL;
    }
    hits = _PyGC_TraceStackHits(interp, &n, &dropped);
    // Building the list allocates, so a collection may list more hits and
    // move the array: each hit is copied first, the array read again, and
    // the hits listed meanwhile are not reported.
    for (size_t i = 0; i < count; i++) {
        _PyGCStackHit h = hits[i];
        if (addr != 0 && h.op != addr) {
            continue;
        }
        char owner[600];
        _PyGC_TraceOwnerOf(h.pc, owner, sizeof(owner));
        long long offset = h.word != 0 && h.pc != 0
                           ? (long long)(h.word - h.sp) : -1;
        long long size = h.pc != 0 ? (long long)(h.cfa - h.sp) : -1;
        PyObject *item = Py_BuildValue(
            "(KsKKsLLsL)", (unsigned long long)h.op, h.type_name,
            (unsigned long long)h.word, (unsigned long long)h.value,
            owner, offset, size,
            h.scan_class == _PyGC_SCAN_STACK ? "stack" : "regs",
            (long long)h.collection);
        if (item == NULL || PyList_Append(list, item) < 0) {
            Py_XDECREF(item);
            Py_DECREF(list);
            return NULL;
        }
        Py_DECREF(item);
        hits = _PyGC_TraceStackHits(interp, &n, &dropped);
    }
    _PyGC_TraceClearStackHits(interp);
    return Py_BuildValue("(NL)", list, (long long)dropped);
}

/* The address of the object that the live mark finds at an address, or 0. */
static PyObject *
gc_live_lookup(PyObject *self, PyObject *args)
{
    PyObject *addr;
    int interior;
    if (!PyArg_ParseTuple(args, "Op", &addr, &interior)) {
        return NULL;
    }
    void *p = PyLong_AsVoidPtr(addr);
    if (p == NULL && PyErr_Occurred()) {
        return NULL;
    }
    return PyLong_FromVoidPtr((void *)_PyGC_TraceLiveLookup(
        _PyThreadState_GET(), (uintptr_t)p, interior));
}

/* Does the live mark take a raw PyObject_Malloc() block that starts with a
   copy of op's header word for an object?  The block is in an object heap's
   page, but the object map has no bit for it. */
static PyValue
gc_raw_block_is_object(PyObject *self, PyValue arg)
{
    PyObject *op = PyValue_Object(arg);
    if (op == NULL) {
        return PyValue_NULL;
    }
    PyObject *block = PyObject_Malloc(4 * sizeof(PyObject *));
    if (block == NULL) {
        return PyValue_FromResult(PyErr_NoMemory());
    }
    memset(block, 0, 4 * sizeof(PyObject *));
    block->ob_header = op->ob_header;
    uintptr_t found = _PyGC_TraceLiveLookup(_PyThreadState_GET(),
                                            (uintptr_t)block, 0);
    PyObject_Free(block);
    return PyValue_FromResult(PyBool_FromLong(found != 0));
}

/* The mimalloc segment that the collector's segment map holds for an
   address, or 0. */
static PyValue
gc_segment_of(PyObject *self, PyValue arg)
{
    PyObject *addr = PyValue_Object(arg);
    if (addr == NULL) {
        return PyValue_NULL;
    }
    void *p = PyLong_AsVoidPtr(addr);
    if (p == NULL && PyErr_Occurred()) {
        return PyValue_NULL;
    }
    return PyValue_FromResult(
        PyLong_FromVoidPtr((void *)_PyGC_TraceSegmentOf((uintptr_t)p)));
}

/* Addresses in the object's mimalloc segment that hold no block. */
static PyValue
gc_segment_probes(PyObject *self, PyValue arg)
{
    PyObject *op = PyValue_Object(arg);
    if (op == NULL) {
        return PyValue_NULL;
    }
    uintptr_t probes[4];
    _PyGC_TraceSegmentProbes(op, probes);
    return PyValue_FromResult(Py_BuildValue("(KKKK)",
                                            (unsigned long long)probes[0],
                                            (unsigned long long)probes[1],
                                            (unsigned long long)probes[2],
                                            (unsigned long long)probes[3]));
}

/* Call factory() and keep the result only in a C local across a verified
   collection.  Return (holes, id of the object). */
static PyValue
gc_verify_with_c_local(PyObject *self, PyValue arg)
{
    PyObject *factory = PyValue_Object(arg);
    if (factory == NULL) {
        return PyValue_NULL;
    }
    PyObject *obj = PyObject_CallNoArgs(factory);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *holes = verify_and_get_holes();
    PyObject *res = NULL;
    if (holes != NULL) {
        res = Py_BuildValue("(NK)", holes, (unsigned long long)(uintptr_t)obj);
    }
    Py_DECREF(obj);
    return PyValue_FromResult(res);
}

/* Call factory() and keep the result only in a C local while calling
   func(id of the object), which may block in another thread.  Return the
   result of func. */
static PyObject *
call_with_c_local(PyObject *self, PyObject *args)
{
    PyObject *factory, *func;
    if (!PyArg_ParseTuple(args, "OO", &factory, &func)) {
        return NULL;
    }
    PyObject *obj = PyObject_CallNoArgs(factory);
    if (obj == NULL) {
        return NULL;
    }
    PyObject *res = PyObject_CallFunction(func, "K",
                                          (unsigned long long)(uintptr_t)obj);
    Py_DECREF(obj);
    return res;
}

/* The array's address, masked so that no word of memory holds it: the
   verifier scans the PyMem blocks that the C stack points to. */
static uintptr_t hidden_array;
#define HIDE_MASK ((uintptr_t)0x5a5a5a5a5a5a5a5aULL)

/* Store factory() in a new array, keeping its address only in
   hidden_array.  The registers that held it are restored on return. */
static Py_NO_INLINE int
store_in_hidden_array(PyObject *factory)
{
    PyObject **array = PyMem_Calloc(4, sizeof(PyObject *));
    if (array == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    array[2] = PyObject_CallNoArgs(factory);
    if (array[2] == NULL) {
        PyMem_Free(array);
        return -1;
    }
    hidden_array = (uintptr_t)array ^ HIDE_MASK;
    return 0;
}

/* Overwrite the dead stack below the caller, where the call to the
   factory may have left the object's address. */
static Py_NO_INLINE void
clear_dead_stack(void)
{
    // Volatile stores, which the compiler may not remove as dead.
    volatile char buf[16384];
    for (size_t i = 0; i < sizeof(buf); i++) {
        buf[i] = 0;
    }
}

/* Call factory() and keep the result only in a PyMem_Malloc() array across
   a verified collection: the pattern that a tracing collector cannot see,
   which the verifier must report.  Return (holes, the object). */
static PyValue
gc_verify_with_pymem_array(PyObject *self, PyValue arg)
{
    PyObject *factory = PyValue_Object(arg);
    if (factory == NULL) {
        return PyValue_NULL;
    }
    if (store_in_hidden_array(factory) < 0) {
        return PyValue_NULL;
    }
    clear_dead_stack();
    PyObject *holes = verify_and_get_holes();
    PyObject **array = (PyObject **)(hidden_array ^ HIDE_MASK);
    hidden_array = 0;
    PyObject *res = NULL;
    if (holes != NULL) {
        // Pass on the array's reference, so that the caller can keep the
        // object and with it its address.
        res = Py_BuildValue("(NN)", holes, array[2]);
    }
    else {
        Py_DECREF(array[2]);
    }
    PyMem_Free(array);
    return PyValue_FromResult(res);
}

/* --- step 7a: the per-interpreter callback queue (note 13) ------------ */

/* gc_queue_info([interp_id]) -> dict: the queue of the given interpreter,
   the current one by default. */
static PyObject *
gc_queue_info(PyObject *self, PyObject *args)
{
    PyObject *id = NULL;
    if (!PyArg_ParseTuple(args, "|O", &id)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (id != NULL) {
        interp = _PyInterpreterState_LookUpIDObject(id);
        if (interp == NULL) {
            return NULL;
        }
    }
    return _PyGC_LiveQueueInfo(interp);
}

/* gc_queue_never_open_for_test(isolated[, referent, callback]): create an
   interpreter whose initialisation fails just before its queue would open,
   with one call queued (note 13 test 9.5 b).  An isolated interpreter's is
   a finalizer call on one of its objects, discarded at its close; a
   legacy one's is a weak reference callback, callback(ref) for a weak
   reference to referent, which runs on the main interpreter. */
static PyObject *
gc_queue_never_open_for_test(PyObject *self, PyObject *args)
{
    int isolated;
    PyObject *referent = NULL, *callback = NULL;
    if (!PyArg_ParseTuple(args, "p|OO", &isolated, &referent, &callback)) {
        return NULL;
    }
    if (!isolated && (referent == NULL || callback == NULL)) {
        PyErr_SetString(PyExc_TypeError, "a legacy interpreter's call needs "
                        "a referent and a callback");
        return NULL;
    }
    PyInterpreterConfig config = isolated
        ? (PyInterpreterConfig)_PyInterpreterConfig_INIT
        : (PyInterpreterConfig)_PyInterpreterConfig_LEGACY_INIT;
    _PyGC_LiveFailOpenForTest(isolated ? NULL : referent,
                              isolated ? NULL : callback);
    PyThreadState *save = PyThreadState_Get();
    PyThreadState *sub = NULL;
    PyStatus status = Py_NewInterpreterFromConfig(&sub, &config);
    if (PyThreadState_Get() != save) {
        Py_FatalError("gc_queue_never_open_for_test: lost the thread state");
    }
    if (!PyStatus_Exception(status) || sub != NULL) {
        PyErr_SetString(PyExc_AssertionError,
                        "the interpreter's initialisation did not fail");
        return NULL;
    }
    Py_RETURN_NONE;
}

/* gc_collect_after_close(code) -> tuple: run code in a legacy
   subinterpreter, close its collector as _PyGC_Fini() does, enter the
   collector by each entry there (_PyGC_LiveCollectAfterCloseForTest()), and
   end the interpreter.  Returns the hook's six results. */
static PyObject *
gc_collect_after_close(PyObject *self, PyObject *args)
{
    const char *code;
    if (!PyArg_ParseTuple(args, "s", &code)) {
        return NULL;
    }
    PyThreadState *save = PyThreadState_Get();
    PyThreadState *sub = Py_NewInterpreter();
    if (sub == NULL) {
        PyThreadState_Swap(save);
        PyErr_SetString(PyExc_RuntimeError, "Py_NewInterpreter failed");
        return NULL;
    }
    Py_ssize_t out[6] = {0};
    int r = PyRun_SimpleString(code);
    if (r == 0) {
        _PyGC_LiveCollectAfterCloseForTest(sub, out);
    }
    Py_EndInterpreter(sub);
    PyThreadState_Swap(save);
    if (r < 0) {
        PyErr_SetString(PyExc_RuntimeError, "the code raised");
        return NULL;
    }
    return Py_BuildValue("nnnnnn", out[0], out[1], out[2], out[3], out[4],
                         out[5]);
}

/* check_signals_loop(n[, code]) -> list: run code in a legacy
   subinterpreter, if given, and return to this interpreter, then call
   PyErr_CheckSignals() n times without releasing the GIL; returns this
   interpreter's queue length before the first call and after each
   (note 13 test 9.12). */
static PyObject *
check_signals_loop(PyObject *self, PyObject *args)
{
    int n;
    const char *code = NULL;
    if (!PyArg_ParseTuple(args, "i|s", &n, &code)) {
        return NULL;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (code != NULL) {
        PyThreadState *save = PyThreadState_Get();
        PyThreadState *sub = Py_NewInterpreter();
        if (sub == NULL) {
            PyThreadState_Swap(save);
            PyErr_SetString(PyExc_RuntimeError, "Py_NewInterpreter failed");
            return NULL;
        }
        int r = PyRun_SimpleString(code);
        Py_EndInterpreter(sub);
        PyThreadState_Swap(save);
        if (r < 0) {
            PyErr_SetString(PyExc_RuntimeError, "the code raised");
            return NULL;
        }
    }
    PyObject *lengths = PyList_New(0);
    if (lengths == NULL) {
        return NULL;
    }
    for (int i = 0; i <= n; i++) {
        if (i > 0 && PyErr_CheckSignals() < 0) {
            Py_DECREF(lengths);
            return NULL;
        }
        PyObject *info = _PyGC_LiveQueueInfo(interp);
        if (info == NULL) {
            Py_DECREF(lengths);
            return NULL;
        }
        PyObject *len = PyDict_GetItemString(info, "length");
        int rc = len == NULL ? -1 : PyList_Append(lengths, len);
        Py_DECREF(info);
        if (rc < 0) {
            Py_DECREF(lengths);
            return NULL;
        }
    }
    return lengths;
}

/* gc_delete_barrier(on): arm the deletion barrier of note 13 test 9.16
   (_PyGC_LiveDeleteBarrierForTest()); gc_queue_info()["barrier"] reports
   it. */
static PyObject *
gc_delete_barrier(PyObject *self, PyObject *args)
{
    int on;
    if (!PyArg_ParseTuple(args, "p", &on)) {
        return NULL;
    }
    _PyGC_LiveDeleteBarrierForTest(on);
    Py_RETURN_NONE;
}

/* gc_hold_on_stack(factory, func) -> func(): call factory(), hold its result
   in a C local only, call func(), then drop it (note 13 test 9.17). */
static Py_NO_INLINE PyObject *
gc_hold_on_stack(PyObject *self, PyObject *args)
{
    PyObject *factory, *func;
    if (!PyArg_ParseTuple(args, "OO", &factory, &func)) {
        return NULL;
    }
    PyObject *volatile held = PyObject_CallNoArgs(factory);
    if (held == NULL) {
        return NULL;
    }
    PyObject *r = PyObject_CallNoArgs(func);
    // The local is read after the call, so it stays in this frame.
    if (Py_TYPE(held) == NULL) {
        Py_FatalError("unreachable");
    }
    held = NULL;
    return r;
}

/* stash_set(obj), stash_get() -> obj: one object in a C static, a root
   registered by the first stash_set(), which must run on the main
   interpreter; legacy subinterpreters share it (note 13 test 9.17). */
static PyObject *stash_obj = NULL;
static int stash_rooted = 0;

static PyObject *
stash_set(PyObject *self, PyObject *args)
{
    PyObject *obj;
    if (!PyArg_ParseTuple(args, "O", &obj)) {
        return NULL;
    }
    if (!stash_rooted) {
        if (!_Py_IsMainInterpreter(_PyInterpreterState_GET())) {
            PyErr_SetString(PyExc_RuntimeError, "the first stash_set() "
                            "must run on the main interpreter");
            return NULL;
        }
        if (PyGC_AddRoot(&stash_obj) < 0) {
            return NULL;
        }
        stash_rooted = 1;
    }
    stash_obj = obj;
    Py_RETURN_NONE;
}

static PyObject *
stash_get(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    return Py_NewRef(stash_obj != NULL ? stash_obj : Py_None);
}

/* gc_queue_fail_alloc(n) -> int: the nth queue node allocation from now
   fails; returns what was left of the previous countdown, 0 once its
   failure has fired. */
static PyObject *
gc_queue_fail_alloc(PyObject *self, PyObject *args)
{
    int n;
    if (!PyArg_ParseTuple(args, "i", &n)) {
        return NULL;
    }
    return PyLong_FromLong(_PyGC_LiveFailAlloc(n));
}

static PyObject *
gc_fail_order_alloc(PyObject *self, PyObject *args)
{
    int n;
    if (!PyArg_ParseTuple(args, "i:gc_fail_order_alloc", &n)) {
        return NULL;
    }
    if (n < 0) {
        PyErr_SetString(PyExc_ValueError, "a nonnegative allocation count");
        return NULL;
    }
    return PyLong_FromLong(_PyGC_LiveFailOrderAlloc(n));
}

static PyObject *
gc_fail_work_alloc(PyObject *self, PyObject *args)
{
    int n;
    if (!PyArg_ParseTuple(args, "i:gc_fail_work_alloc", &n)) {
        return NULL;
    }
    if (n < 0) {
        PyErr_SetString(PyExc_ValueError, "a nonnegative allocation count");
        return NULL;
    }
    return PyLong_FromLong(_PyGC_LiveFailWorkAlloc(n));
}

static PyObject *
gc_memoryview_export_blocker(PyObject *self, PyObject *args)
{
    PyObject *op, *blocked;
    if (!PyArg_ParseTuple(args, "OO:gc_memoryview_export_blocker", &op, &blocked)) {
        return NULL;
    }
    if (!Py_IS_TYPE(op, &PyMemoryView_Type) ||
        (blocked != Py_True && blocked != Py_False))
    {
        PyErr_SetString(PyExc_TypeError, "an exact memoryview and bool required");
        return NULL;
    }
    PyMemoryViewObject *view = (PyMemoryViewObject *)op;
    if ((view->flags & _Py_MEMORYVIEW_RELEASED) || view->mbuf == NULL ||
        (view->mbuf->flags & _Py_MANAGED_BUFFER_RELEASED))
    {
        PyErr_SetString(PyExc_ValueError, "an active memoryview required");
        return NULL;
    }
    Py_ssize_t expected = blocked == Py_True ? 0 : 1;
    if (view->exports != expected) {
        PyErr_SetString(PyExc_ValueError, "unexpected outstanding export count");
        return NULL;
    }
    /* A synthetic readiness blocker, not a Py_buffer acquisition or root.
       Unblock checks only count==1; the caller must exclude real exports and
       restore the synthetic count before releasing the real view. */
    view->exports = 1 - expected;
    Py_RETURN_NONE;
}

static PyObject *
gc_fail_debug_alloc(PyObject *self, PyObject *args)
{
    int n;
    if (!PyArg_ParseTuple(args, "i:gc_fail_debug_alloc", &n)) {
        return NULL;
    }
    if (n < 0) {
        PyErr_SetString(PyExc_ValueError, "a nonnegative allocation count");
        return NULL;
    }
    return PyLong_FromLong(_PyGC_LiveFailDebugAlloc(n));
}

/* Invoke only the specializer for a word in the calling Python frame.
   Tests can distinguish callbacks during this call from the subsequent generic
   operation, without depending on an adaptive counter reaching its threshold. */
static PyObject *
specialize_current_instruction(PyObject *self, PyObject *args)
{
    int offset;
    PyObject *owner, *operand;
    if (!PyArg_ParseTuple(args, "iOO:specialize_current_instruction",
                          &offset, &owner, &operand)) {
        return NULL;
    }
    _PyInterpreterFrame *frame = _PyThreadState_GET()->current_frame;
    PyCodeObject *code = _PyFrame_GetCode(frame);
    if (offset < 0 || offset >= Py_SIZE(code)
        || _PyCode_InstrFbIndex(code, offset) <= 0)
    {
        PyErr_SetString(PyExc_ValueError, "word has no private feedback entry");
        return NULL;
    }
    int opcode = _PyIR_BaseOpcode(_PyCode_InstrHandler(code, offset));
    int oparg = _PyCode_InstrOparg(code, offset);
    _PyInstr *instr = frame->ir_words + offset;
    PyValue owner_value = PyValue_FromObject(owner);
    switch (opcode) {
        case LOAD_ATTR:
            _Py_Specialize_LoadAttr(owner_value, instr,
                                   PyTuple_GET_ITEM(code->co_names, oparg >> 1));
            break;
        case STORE_ATTR:
            _Py_Specialize_StoreAttr(owner_value, PyValue_FromObject(operand),
                                    instr, PyTuple_GET_ITEM(code->co_names, oparg));
            break;
        case BINARY_OP:
            _Py_Specialize_BinaryOp(owner_value, PyValue_FromObject(operand),
                                   instr, oparg, frame->base);
            break;
        default:
            PyErr_SetString(PyExc_ValueError, "unsupported specialization family");
            return NULL;
    }
    Py_RETURN_NONE;
}

/* Exercise the actual scalar boundaries before their uint16_t casts. */
static PyObject *
ir_scalar_boundary(PyObject *self, PyObject *args)
{
    int rewrite, handler;
    if (!PyArg_ParseTuple(args, "pi:ir_scalar_boundary", &rewrite, &handler)) {
        return NULL;
    }
    _PyIRWord before = IR_WORD(NOP, 1, 2, 3, 4);
    _PyIRWord word = before;
    int accepted;
    if (rewrite) {
        accepted = _PyIR_SetHandler(&word, handler);
    }
    else {
        accepted = _PyIR_MakeWord(handler, 1, 2, 3, 4, &word);
    }
    return Py_BuildValue("(iKK)", accepted,
                         (unsigned long long)before, (unsigned long long)word);
}

static PyMethodDef module_functions[] = {
    {"ir_scalar_boundary", ir_scalar_boundary, METH_VARARGS},
    {"specialize_current_instruction", specialize_current_instruction, METH_VARARGS},
    {"get_configs", get_configs, METH_NOARGS},
    {"gc_queue_info", gc_queue_info, METH_VARARGS},
    {"gc_queue_fail_alloc", gc_queue_fail_alloc, METH_VARARGS},
    {"gc_fail_debug_alloc", gc_fail_debug_alloc, METH_VARARGS},
    {"gc_fail_work_alloc", gc_fail_work_alloc, METH_VARARGS},
    {"gc_memoryview_export_blocker", gc_memoryview_export_blocker, METH_VARARGS},
    {"gc_fail_order_alloc", gc_fail_order_alloc, METH_VARARGS},
    {"gc_queue_never_open_for_test", gc_queue_never_open_for_test, METH_VARARGS},
    {"gc_collect_after_close", gc_collect_after_close, METH_VARARGS},
    {"check_signals_loop", check_signals_loop, METH_VARARGS},
    {"gc_delete_barrier", gc_delete_barrier, METH_VARARGS},
    {"gc_hold_on_stack", gc_hold_on_stack, METH_VARARGS},
    {"stash_set", stash_set, METH_VARARGS},
    {"stash_get", stash_get, METH_NOARGS},
    {"gc_verify", gc_verify, METH_NOARGS},
    {"gc_verify_holes", gc_verify_holes, METH_NOARGS},
    {"gc_verify_count", gc_verify_count, METH_NOARGS},
    {"gc_verify_mode", gc_verify_mode, METH_NOARGS},
    {"gc_live_roots_of", _PyCFunction_CAST(gc_live_roots_of), METH_O},
    {"gc_byteswriter_roots", gc_byteswriter_roots, METH_VARARGS},
    {"gc_stack_hits", gc_stack_hits, METH_VARARGS},
    {"test_value_spans", test_value_spans, METH_NOARGS},
    {"gc_frame_descriptor", _PyCFunction_CAST(gc_frame_descriptor), METH_O},
    {"gc_walk_here", gc_walk_here, METH_NOARGS},
    {"gc_walk_precise_regs", gc_walk_precise_regs, METH_NOARGS},
    {"gc_root_stats", gc_root_stats, METH_NOARGS},
    {"gc_span_stats", gc_span_stats, METH_NOARGS},
    {"gc_span_owned", _PyCFunction_CAST(gc_span_owned), METH_O},
    {"gc_span_storage_test", gc_span_storage_test, METH_NOARGS},
    {"gc_span_realloc_test", gc_span_realloc_test, METH_NOARGS},
    {"gc_span_raw_route", gc_span_raw_route, METH_NOARGS},
    {"gc_span_collect_with_route", gc_span_collect_with_route, METH_NOARGS},
    {"gc_span_set_fault", _PyCFunction_CAST(gc_span_set_fault), METH_O},
    {"gc_span_failure", gc_span_failure, METH_NOARGS},
    {"gc_span_partial_failure", gc_span_partial_failure, METH_NOARGS},
    {"gc_span_quarantine_test", _PyCFunction_CAST(gc_span_quarantine_test), METH_O},
    {"gc_span_address_state", _PyCFunction_CAST(gc_span_address_state), METH_O},
    {"gc_span_invalid_test", gc_span_invalid_test, METH_VARARGS},
    {"gc_span_coro_from_function", gc_span_coro_from_function, METH_VARARGS},
    {"gc_span_with_allocator", gc_span_with_allocator, METH_VARARGS},
    {"gc_collect_with_signal", _PyCFunction_CAST(gc_collect_with_signal), METH_O},
    {"gc_frames_off_chain", gc_frames_off_chain, METH_VARARGS},
    {"gc_hold_in_core_mem", gc_hold_in_core_mem, METH_VARARGS},
    {"gc_verify_carrier_origins", gc_verify_carrier_origins, METH_VARARGS},
    {"gc_borrow_across", gc_borrow_across, METH_VARARGS},
    {"gc_collect_at", _PyCFunction_CAST(gc_collect_at), METH_O},
    {"gc_call_built", _PyCFunction_CAST(gc_call_built), METH_O},
    {"gc_get_stress", gc_get_stress, METH_NOARGS},
    {"gc_set_stress", _PyCFunction_CAST(gc_set_stress), METH_O},
    {"gc_set_young_enabled", _PyCFunction_CAST(gc_set_young_enabled), METH_O},
    {"gc_alloc_in_reftracer", _PyCFunction_CAST(gc_alloc_in_reftracer), METH_O},
    {"gc_collect_inline_then", gc_collect_inline_then, METH_VARARGS},
    {"gc_queue_ready_collect", gc_queue_ready_collect, METH_NOARGS},
    {"gc_queue_ready_receive", gc_queue_ready_receive, METH_NOARGS},
    {"gc_queue_ready_release", gc_queue_ready_release, METH_NOARGS},
    {"gc_ready_static_type", gc_ready_static_type, METH_NOARGS},
    {"gc_live_lookup", gc_live_lookup, METH_VARARGS},
    {"gc_raw_block_is_object", _PyCFunction_CAST(gc_raw_block_is_object), METH_O},
    {"gc_segment_of", _PyCFunction_CAST(gc_segment_of), METH_O},
    {"gc_segment_probes", _PyCFunction_CAST(gc_segment_probes), METH_O},
    {"gc_verify_with_c_local", _PyCFunction_CAST(gc_verify_with_c_local), METH_O},
    {"gc_verify_with_pymem_array", _PyCFunction_CAST(gc_verify_with_pymem_array), METH_O},
    {"call_with_c_local", call_with_c_local, METH_VARARGS},
    {"get_eval_frame_stats", get_eval_frame_stats, METH_NOARGS, NULL},
    {"get_recursion_depth", get_recursion_depth, METH_NOARGS},
    {"get_c_recursion_remaining", get_c_recursion_remaining, METH_NOARGS},
    {"get_stack_pointer", get_stack_pointer, METH_NOARGS},
    {"get_stack_margin", get_stack_margin, METH_NOARGS},
    {"test_stop_the_world", test_stop_the_world, METH_NOARGS},
    {"classify_stack_addresses", classify_stack_addresses, METH_VARARGS},
    {"gnu_backtrace_unwind", gnu_backtrace_unwind, METH_NOARGS},
    {"manual_frame_pointer_unwind", manual_frame_pointer_unwind, METH_NOARGS},
    {"test_bswap", test_bswap, METH_NOARGS},
    {"test_popcount", test_popcount, METH_NOARGS},
    {"test_bit_length", test_bit_length, METH_NOARGS},
    {"test_hashtable", test_hashtable, METH_NOARGS},
    {"reset_path_config", test_reset_path_config, METH_NOARGS},
    {"test_edit_cost", test_edit_cost, METH_NOARGS},
    {"test_bytes_find", test_bytes_find, METH_NOARGS},
    {"normalize_path", _PyCFunction_CAST(normalize_path), METH_O, NULL},
    {"get_getpath_codeobject", get_getpath_codeobject, METH_NOARGS, NULL},
    {"encode_locale", encode_locale, METH_VARARGS},
    {"decode_locale", decode_locale, METH_VARARGS},
    {"set_eval_frame_default", set_eval_frame_default, METH_NOARGS, NULL},
    {"set_eval_frame_interp", set_eval_frame_interp, METH_VARARGS, NULL},
    {"set_eval_frame_record", _PyCFunction_CAST(set_eval_frame_record), METH_O, NULL},
    {"is_specialization_enabled", is_specialization_enabled, METH_NOARGS, NULL},
    _TESTINTERNALCAPI_COMPILER_CLEANDOC_METHODDEF
    _TESTINTERNALCAPI_NEW_INSTRUCTION_SEQUENCE_METHODDEF
    _TESTINTERNALCAPI_COMPILER_CODEGEN_METHODDEF
    _TESTINTERNALCAPI_OPTIMIZE_CFG_METHODDEF
    _TESTINTERNALCAPI_ASSEMBLE_CODE_OBJECT_METHODDEF
    {"get_interp_settings", get_interp_settings, METH_VARARGS, NULL},
    {"clear_extension", clear_extension, METH_VARARGS, NULL},
    {"write_perf_map_entry", write_perf_map_entry, METH_VARARGS},
    {"perf_map_state_teardown", perf_map_state_teardown, METH_NOARGS},
    {"iframe_getcode", _PyCFunction_CAST(iframe_getcode), METH_O, NULL},
    {"iframe_getline", _PyCFunction_CAST(iframe_getline), METH_O, NULL},
    {"iframe_getlasti", _PyCFunction_CAST(iframe_getlasti), METH_O, NULL},
    {"code_returns_only_none", _PyCFunction_CAST(code_returns_only_none), METH_O, NULL},
    {"get_co_framesize", _PyCFunction_CAST(get_co_framesize), METH_O, NULL},
    {"get_co_localskinds", _PyCFunction_CAST(get_co_localskinds), METH_O, NULL},
    {"get_feedback", get_feedback, METH_VARARGS, NULL},
    {"get_ir", get_ir, METH_VARARGS, NULL},
    {"code_safe_addr2line", code_safe_addr2line, METH_VARARGS, NULL},
    {"monitoring_storage_roundtrip", monitoring_storage_roundtrip, METH_VARARGS, NULL},
    {"monitoring_deinstrument", monitoring_deinstrument, METH_VARARGS, NULL},
    {"monitoring_state", monitoring_state, METH_VARARGS, NULL},
    {"set_ir_max_forward", _PyCFunction_CAST(set_ir_max_forward), METH_O, NULL},
    {"get_code_var_counts", _PyCFunction_CAST(get_code_var_counts),
     METH_VARARGS | METH_KEYWORDS, NULL},
    {"verify_stateless_code", _PyCFunction_CAST(verify_stateless_code),
     METH_VARARGS | METH_KEYWORDS, NULL},
    {"pending_threadfunc", _PyCFunction_CAST(pending_threadfunc),
     METH_VARARGS | METH_KEYWORDS},
    {"pending_identify", pending_identify, METH_VARARGS, NULL},
    {"_PyTraceMalloc_GetTraceback", tracemalloc_get_traceback, METH_VARARGS},
    {"test_tstate_capi", test_tstate_capi, METH_NOARGS, NULL},
    {"_PyUnicode_TransformDecimalAndSpaceToASCII", _PyCFunction_CAST(unicode_transformdecimalandspacetoascii), METH_O},
    {"check_pyobject_forbidden_bytes_is_freed",
                            check_pyobject_forbidden_bytes_is_freed, METH_NOARGS},
    {"check_pyobject_freed_is_freed", check_pyobject_freed_is_freed, METH_NOARGS},
    {"check_pyobject_null_is_freed",  check_pyobject_null_is_freed,  METH_NOARGS},
    {"check_pyobject_uninitialized_is_freed",
                              check_pyobject_uninitialized_is_freed, METH_NOARGS},
    {"pymem_getallocatorsname", test_pymem_getallocatorsname, METH_NOARGS},
    {"get_object_shape", _PyCFunction_CAST(get_object_shape), METH_O},
    {"get_type_shape_count", _PyCFunction_CAST(get_type_shape_count), METH_O},
    {"hamt", new_hamt, METH_NOARGS},
    {"dict_getitem_knownhash",  dict_getitem_knownhash,          METH_VARARGS},
    {"check_interpreter_creation_rejected", check_interpreter_creation_rejected,
     METH_VARARGS, NULL},
    {"create_interpreter", _PyCFunction_CAST(create_interpreter),
     METH_VARARGS | METH_KEYWORDS},
    {"destroy_interpreter", _PyCFunction_CAST(destroy_interpreter),
     METH_VARARGS | METH_KEYWORDS},
    {"exec_interpreter", _PyCFunction_CAST(exec_interpreter),
     METH_VARARGS | METH_KEYWORDS},
    {"run_in_subinterp_with_config",
     _PyCFunction_CAST(run_in_subinterp_with_config),
     METH_VARARGS | METH_KEYWORDS},
    {"normalize_interp_id", _PyCFunction_CAST(normalize_interp_id), METH_O},
    {"next_interpreter_id", next_interpreter_id, METH_NOARGS},
    {"unused_interpreter_id", unused_interpreter_id, METH_NOARGS},
    {"interpreter_exists", _PyCFunction_CAST(interpreter_exists), METH_O},
    {"get_interpreter_refcount", _PyCFunction_CAST(get_interpreter_refcount), METH_O},
    {"link_interpreter_refcount", _PyCFunction_CAST(link_interpreter_refcount), METH_O},
    {"unlink_interpreter_refcount", _PyCFunction_CAST(unlink_interpreter_refcount), METH_O},
    {"interpreter_refcount_linked", _PyCFunction_CAST(interpreter_refcount_linked), METH_O},
    {"compile_perf_trampoline_entry", compile_perf_trampoline_entry, METH_VARARGS},
    {"perf_trampoline_set_persist_after_fork", perf_trampoline_set_persist_after_fork, METH_VARARGS},
    {"get_crossinterp_data",    _PyCFunction_CAST(get_crossinterp_data),
     METH_VARARGS | METH_KEYWORDS},
    {"restore_crossinterp_data", restore_crossinterp_data,       METH_VARARGS},
    _TESTINTERNALCAPI_TEST_LONG_NUMBITS_METHODDEF
    {"get_rare_event_counters", get_rare_event_counters, METH_NOARGS},
    {"reset_rare_event_counters", reset_rare_event_counters, METH_NOARGS},
    {"type_assign_specific_version_unsafe", type_assign_specific_version_unsafe, METH_VARARGS,
     PyDoc_STR("forcefully assign type->tp_version_tag")},

    GH_119213_GETARGS_METHODDEF
    {"get_static_builtin_types", get_static_builtin_types, METH_NOARGS},
    {"identify_type_slot_wrappers", identify_type_slot_wrappers, METH_NOARGS},
    {"has_deferred_refcount", _PyCFunction_CAST(has_deferred_refcount), METH_O},
    {"get_tracked_heap_size", get_tracked_heap_size, METH_NOARGS},
    {"is_static_immortal", _PyCFunction_CAST(is_static_immortal), METH_O},
    {"incref_decref_delayed", _PyCFunction_CAST(incref_decref_delayed), METH_O},
    {"value_box_roundtrip", _PyCFunction_CAST(value_box_roundtrip), METH_O},
    {"inline_locals", _PyCFunction_CAST(inline_locals), METH_O},
    GET_NEXT_DICT_KEYS_VERSION_METHODDEF
#ifdef __EMSCRIPTEN__
    {"emscripten_set_up_async_input_device", emscripten_set_up_async_input_device, METH_NOARGS},
#endif
    {"simple_pending_call", _PyCFunction_CAST(simple_pending_call), METH_O},
    {"set_vectorcall_nop", _PyCFunction_CAST(set_vectorcall_nop), METH_O},
    {"module_get_gc_hooks", _PyCFunction_CAST(module_get_gc_hooks), METH_O},
    {"test_threadstate_set_stack_protection",
     test_threadstate_set_stack_protection, METH_NOARGS},
    {"_pyerr_setkeyerror", _PyCFunction_CAST(_pyerr_setkeyerror), METH_O},
    {"test_interp_guard_countdown", test_interp_guard_countdown, METH_NOARGS},
    {"test_interp_view_countdown", test_interp_view_countdown, METH_NOARGS},
    {"test_thread_state_ensure_from_view_interp_switch", test_thread_state_ensure_from_view_interp_switch, METH_NOARGS},
    {"unicodewriter_overflow", unicodewriter_overflow, METH_NOARGS},
    {NULL, NULL} /* sentinel */
};


/* initialization function */

static int
module_exec(PyObject *module)
{
    PyObject *setterbox = PyType_FromModuleAndSpec(module, &setterbox_spec,
                                                   NULL);
    if (PyModule_Add(module, "SetterBox", setterbox) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_Lock(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_PyTime(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_Set(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_Complex(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_CriticalSection(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_Tokenizer(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_Tuple(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_GCWalk(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_UnicodeWriter(module) < 0) {
        return 1;
    }
    if (_PyTestInternalCapi_Init_TypeCache(module) < 0) {
        return 1;
    }

    if (PyModule_Add(module, "SIZEOF_PYOBJECT",
                        PyLong_FromSsize_t(sizeof(PyObject))) < 0) {
        return 1;
    }

    if (PyModule_Add(module, "SIZEOF_TIME_T",
                        PyLong_FromSsize_t(sizeof(time_t))) < 0) {
        return 1;
    }

    if (PyModule_Add(module, "SPECIALIZATION_THRESHOLD",
                        PyLong_FromLong(ADAPTIVE_WARMUP_VALUE + 1)) < 0) {
        return 1;
    }

    if (PyModule_Add(module, "SPECIALIZATION_COOLDOWN",
                        PyLong_FromLong(ADAPTIVE_COOLDOWN_VALUE + 1)) < 0) {
        return 1;
    }

    if (PyModule_Add(module, "SLOT_BOXED", PyLong_FromLong(_Py_SLOT_BOXED)) < 0
        || PyModule_Add(module, "SLOT_I32", PyLong_FromLong(_Py_SLOT_I32)) < 0
        || PyModule_Add(module, "SLOT_F64", PyLong_FromLong(_Py_SLOT_F64)) < 0)
    {
        return 1;
    }
    if (PyModule_Add(module, "SHAPE_MIN_SLOTS",
                        PyLong_FromLong(_Py_SHAPE_MIN_SLOTS)) < 0) {
        return 1;
    }
    if (PyModule_Add(module, "SHAPE_MAX_SLOTS",
                        PyLong_FromLong(_Py_SHAPE_MAX_SLOTS)) < 0) {
        return 1;
    }

    if (PyModule_AddIntMacro(module, _PY_NSMALLPOSINTS) < 0) {
        return 1;
    }

    if (PyModule_AddIntMacro(module, _Py_SHAPE_MAX_PER_TYPE) < 0) {
        return 1;
    }

#ifdef _Py_WITH_FRAME_POINTERS
    if (PyModule_AddIntMacro(module, _Py_WITH_FRAME_POINTERS) < 0) {
        return 1;
    }
#endif

    if (PyType_Ready(&SelfInterruptingContextManager_Type) < 0) {
        return 1;
    }
    PyModule_AddObject(module, "SelfInterruptingContextManager", (PyObject *)&SelfInterruptingContextManager_Type);

    if (PyModule_AddIntMacro(module, _Py_MAX_UNICODE) < 0) {
        return 1;
    }

    return 0;
}

PyABIInfo_VAR(abi_info);

static struct PyModuleDef_Slot module_slots[] = {
    {Py_mod_abi, &abi_info},
    {Py_mod_exec, module_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL},
};

static int
module_traverse(PyObject *module, visitproc visit, void *arg)
{
    module_state *state = get_module_state(module);
    assert(state != NULL);
    traverse_module_state(state, visit, arg);
    return 0;
}

static int
module_clear(PyObject *module)
{
    module_state *state = get_module_state(module);
    assert(state != NULL);
    (void)clear_module_state(state);
    return 0;
}

static void
module_free(void *module)
{
    module_state *state = get_module_state(module);
    assert(state != NULL);
    (void)clear_module_state(state);
}

static struct PyModuleDef _testcapimodule = {
    .m_base = PyModuleDef_HEAD_INIT,
    .m_name = MODULE_NAME,
    .m_doc = NULL,
    .m_size = sizeof(module_state),
    .m_methods = module_functions,
    .m_slots = module_slots,
    .m_traverse = module_traverse,
    .m_clear = module_clear,
    .m_free = module_free,
};


PyMODINIT_FUNC
PyInit__testinternalcapi(void)
{
    return PyModuleDef_Init(&_testcapimodule);
}
