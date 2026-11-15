/******************************************************************************
 * Remote Debugging Module - Asyncio Functions
 *
 * This file contains functions for parsing asyncio tasks, coroutines,
 * and awaited_by relationships from remote process memory.
 ******************************************************************************/

#define Py_VALUE_CORE 1
#include "_remote_debugging.h"
#include "debug_offsets_validation.h"
#include "pycore_list.h"          // PyList_AppendValue()
#include "pycore_long_value.h"    // _PyValue_IntAsVoidPtr()
#include "pycore_pyvalue.h"       // PyValue_IsObject()
#include "pycore_structseq.h"    // PyStructSequence_GET_VALUE()
#include "pycore_value.h"         // PyValue

/* ============================================================================
 * ASYNCIO DEBUG ADDRESS FUNCTIONS
 * ============================================================================ */

uintptr_t
_Py_RemoteDebug_GetAsyncioDebugAddress(proc_handle_t* handle)
{
    uintptr_t address;

#ifdef MS_WINDOWS
    // On Windows, search for asyncio debug in executable or DLL
    address = search_windows_map_for_section(handle, "AsyncioD", L"_asyncio",
                                             NULL);
    if (address == 0) {
        if (!_Py_RemoteDebug_HasPermissionError()) {
            PyObject *exc = PyErr_GetRaisedException();
            PyErr_SetString(PyExc_RuntimeError, "Failed to find the AsyncioDebug section in the process.");
            _PyErr_ChainExceptions1(exc);
        }
    }
#elif defined(__linux__) && HAVE_PROCESS_VM_READV
    // On Linux, search for asyncio debug in executable or DLL
    address = search_linux_map_for_section(handle, "AsyncioDebug", "python",
                                           NULL);
    if (address == 0) {
        if (!_Py_RemoteDebug_HasPermissionError()) {
            PyObject *exc = PyErr_GetRaisedException();
            PyErr_SetString(PyExc_RuntimeError, "Failed to find the AsyncioDebug section in the process.");
            _PyErr_ChainExceptions1(exc);
        }
    }
#elif defined(__APPLE__) && TARGET_OS_OSX
    // On macOS, try libpython first, then fall back to python
    address = search_map_for_section(handle, "AsyncioDebug", "libpython",
                                     NULL);
    if (address == 0 && !_Py_RemoteDebug_HasPermissionError()) {
        PyErr_Clear();
        address = search_map_for_section(handle, "AsyncioDebug", "python",
                                         NULL);
    }
    if (address == 0) {
        if (!_Py_RemoteDebug_HasPermissionError()) {
            PyObject *exc = PyErr_GetRaisedException();
            PyErr_SetString(PyExc_RuntimeError, "Failed to find the AsyncioDebug section in the process.");
            _PyErr_ChainExceptions1(exc);
        }
    }
#else
    Py_UNREACHABLE();
#endif

    return address;
}

int
read_async_debug(RemoteUnwinderObject *unwinder)
{
    uintptr_t async_debug_addr = _Py_RemoteDebug_GetAsyncioDebugAddress(&unwinder->handle);
    if (!async_debug_addr) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to get AsyncioDebug address");
        return -1;
    }

    size_t size = sizeof(struct _Py_AsyncioModuleDebugOffsets);
    int result = _Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, async_debug_addr, size, &unwinder->async_debug_offsets);
    if (result < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read AsyncioDebug offsets");
        return result;
    }
    if (_PyRemoteDebug_ValidateAsyncDebugOffsets(&unwinder->async_debug_offsets) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Invalid AsyncioDebug offsets");
        return PY_REMOTE_DEBUG_INVALID_ASYNC_DEBUG_OFFSETS;
    }
    return 0;
}

int
ensure_async_debug_offsets(RemoteUnwinderObject *unwinder)
{
    // If already available, nothing to do
    if (unwinder->async_debug_offsets_available) {
        return 0;
    }

    // Try to load async debug offsets (the target process may have
    // loaded asyncio since we last checked)
    int result = read_async_debug(unwinder);
    if (result == PY_REMOTE_DEBUG_INVALID_ASYNC_DEBUG_OFFSETS) {
        return -1;
    }
    if (result < 0) {
        if (!_Py_RemoteDebug_HasPermissionError()) {
            PyErr_Clear();
            PyErr_SetString(PyExc_RuntimeError, "AsyncioDebug section not available");
            set_exception_cause(unwinder, PyExc_RuntimeError,
                "AsyncioDebug section unavailable - asyncio module may not be loaded in target process");
        }
        return -1;
    }

    unwinder->async_debug_offsets_available = 1;
    return 0;
}

/* ============================================================================
 * SET ITERATION FUNCTIONS
 * ============================================================================ */

/* A set entry key read from remote memory is a PyValue word, not a PyObject
 * pointer. Return the remote object address, or 0 if the word is empty or
 * holds no object (inline int/float, index): the low tag bit is masked. */
static uintptr_t
remote_value_object_addr(PyValue key)
{
    if (!PyValue_IsObject(key)) {
        return 0;
    }
    return (uintptr_t)CLEAR_PTR_TAG(key.bits);
}

static int
iterate_set_entries(
    RemoteUnwinderObject *unwinder,
    uintptr_t set_addr,
    PyObject *awaited_by
) {
    char set_object[SIZEOF_SET_OBJ];
    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, set_addr,
                                              SIZEOF_SET_OBJ, set_object) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read set object");
        return -1;
    }

    Py_ssize_t num_els = GET_MEMBER(Py_ssize_t, set_object, unwinder->debug_offsets.set_object.used);
    Py_ssize_t mask = GET_MEMBER(Py_ssize_t, set_object, unwinder->debug_offsets.set_object.mask);
    uintptr_t table_ptr = GET_MEMBER(uintptr_t, set_object, unwinder->debug_offsets.set_object.table);

    // Validate mask and num_els to prevent huge loop iterations from garbage data
    if (mask < 0 || mask >= MAX_SET_TABLE_SIZE || num_els < 0 || num_els > mask + 1) {
        PyErr_SetString(PyExc_RuntimeError, "Invalid set object (corrupted remote memory)");
        set_exception_cause(unwinder, PyExc_RuntimeError,
            "Invalid set object (corrupted remote memory)");
        return -1;
    }
    Py_ssize_t set_len = mask + 1;

    Py_ssize_t i = 0;
    Py_ssize_t els = 0;
    while (i < set_len && els < num_els) {
        setentry entry;
        if (_Py_RemoteDebug_PagedReadRemoteMemory(
                &unwinder->handle, table_ptr, sizeof(entry), &entry) < 0)
        {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read set entry");
            return -1;
        }

        uintptr_t key_addr = remote_value_object_addr(entry.key);
        if (key_addr != 0 && entry.hash != -1) {
            if (parse_task(unwinder, key_addr, awaited_by) < 0) {
                return -1;
            }
            els++;
        }
        table_ptr += sizeof(entry);
        i++;
    }

    return 0;
}

/* ============================================================================
 * TASK NAME PARSING
 * ============================================================================ */

PyObject *
parse_task_name(
    RemoteUnwinderObject *unwinder,
    uintptr_t task_address
) {
    // Read the entire TaskObj at once
    char task_obj[SIZEOF_TASK_OBJ];
    int err = _Py_RemoteDebug_PagedReadRemoteMemory(
        &unwinder->handle,
        task_address,
        (size_t)unwinder->async_debug_offsets.asyncio_task_object.size,
        task_obj);
    if (err < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read task object");
        return NULL;
    }

    uintptr_t task_name_addr = GET_MEMBER_NO_TAG(uintptr_t, task_obj, unwinder->async_debug_offsets.asyncio_task_object.task_name);

    // The task name can be a long or a string so we need to check the type
    char task_name_obj[SIZEOF_PYOBJECT];
    err = _Py_RemoteDebug_PagedReadRemoteMemory(
        &unwinder->handle,
        task_name_addr,
        SIZEOF_PYOBJECT,
        task_name_obj);
    if (err < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read task name object");
        return NULL;
    }

    // Now read the type object to get the flags
    char type_obj[SIZEOF_TYPE_OBJ];
    err = _Py_RemoteDebug_PagedReadRemoteMemory(
        &unwinder->handle,
        GET_MEMBER(uintptr_t, task_name_obj, unwinder->debug_offsets.pyobject.ob_type),
        SIZEOF_TYPE_OBJ,
        type_obj);
    if (err < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read task name type object");
        return NULL;
    }

    if ((GET_MEMBER(unsigned long, type_obj, unwinder->debug_offsets.type_object.tp_flags) & Py_TPFLAGS_LONG_SUBCLASS)) {
        long res = read_py_long(unwinder, task_name_addr);
        if (res == -1 && PyErr_Occurred()) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Task name PyLong parsing failed");
            return NULL;
        }
        return PyUnicode_FromFormat("Task-%ld", res);
    }

    if(!(GET_MEMBER(unsigned long, type_obj, unwinder->debug_offsets.type_object.tp_flags) & Py_TPFLAGS_UNICODE_SUBCLASS)) {
        PyErr_SetString(PyExc_RuntimeError, "Invalid task name object");
        set_exception_cause(unwinder, PyExc_RuntimeError, "Task name object is neither long nor unicode");
        return NULL;
    }

    return read_py_str(
        unwinder,
        task_name_addr,
        255
    );
}

/* ============================================================================
 * COROUTINE CHAIN PARSING
 * ============================================================================ */

// gh-159620
/* Return in *coro_addr the coroutine or async generator to walk for the
   awaitable at addr, or 0 if it is neither (for example, a future). */
static int
get_coro_like_address(
    RemoteUnwinderObject *unwinder,
    uintptr_t addr,
    uintptr_t *coro_addr
) {
    *coro_addr = 0;

    // Skip user classes that share a name with the generator types below
    uintptr_t type_addr;
    unsigned long tp_flags;
    if (read_ptr(unwinder, addr + (uintptr_t)unwinder->debug_offsets.pyobject.ob_type,
                 &type_addr) < 0
        || _Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle,
                type_addr + (uintptr_t)unwinder->debug_offsets.type_object.tp_flags,
                sizeof(tp_flags), &tp_flags) < 0)
    {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read awaitable type");
        return -1;
    }

    if (tp_flags & Py_TPFLAGS_HEAPTYPE) {
        return 0;
    }

    uintptr_t name_addr;
    char name[32] = {0};
    if (read_ptr(unwinder, type_addr + (uintptr_t)unwinder->debug_offsets.type_object.tp_name,
                 &name_addr) < 0
        || _Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, name_addr,
                                                 sizeof(name) - 1, name) < 0)
    {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read awaitable type name");
        return -1;
    }

    if (strcmp(name, "coroutine") == 0) {
        *coro_addr = addr;
    }
    else if (strcmp(name, "async_generator_asend") == 0
             || strcmp(name, "async_generator_athrow") == 0)
    {
        // asend and athrow are separate wrapper objects: read the pointer
        // to their parent async generator, stored right after PyObject_HEAD
        return read_ptr(unwinder, addr + (uintptr_t)unwinder->debug_offsets.pyobject.size,
                        coro_addr);
    }
    return 0;
}

static int
get_coro_frame_address(RemoteUnwinderObject *unwinder, uintptr_t coro,
                       uintptr_t *frame)
{
    uintptr_t offset = unwinder->debug_offsets.gen_object.gi_active_frame;
    if (coro > UINTPTR_MAX - offset ||
        read_ptr(unwinder, coro + offset, frame) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError,
                            "Failed to read coroutine frame view");
        return -1;
    }
    if (*frame == 0) {
        offset = unwinder->debug_offsets.gen_object.gi_iframe;
        if (coro > UINTPTR_MAX - offset) {
            PyErr_SetString(PyExc_RuntimeError, "Coroutine frame address overflow");
            return -1;
        }
        *frame = coro + offset;
    }
    if (*frame % _Alignof(_PyInterpreterFrame) != 0) {
        PyErr_SetString(PyExc_RuntimeError, "Unaligned coroutine frame view");
        return -1;
    }
    return 0;
}

static int
get_awaited_coro_address(
    RemoteUnwinderObject *unwinder,
    uintptr_t gi_iframe_addr,
    uintptr_t *next_coro
) {
    *next_coro = 0;

    // Read the entire interpreter frame at once
    char iframe[SIZEOF_INTERP_FRAME];
    int err = _Py_RemoteDebug_PagedReadRemoteMemory(
        &unwinder->handle,
        gi_iframe_addr,
        SIZEOF_INTERP_FRAME,
        iframe);
    if (err < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read interpreter frame in yield_from handler");
        return -1;
    }

    char owner = GET_MEMBER(char, iframe, unwinder->debug_offsets.interpreter_frame.owner);
    if (owner == FRAME_OWNED_BY_AWAIT) {
        /* A stable active view is EXECUTING, including its internal waits.
         * Only a detached suspended frame has a public awaited receiver. */
        return 0;
    }
    if (owner != FRAME_OWNED_BY_GENERATOR) {
        PyErr_SetString(
            PyExc_RuntimeError,
            "generator doesn't own its frame \\_o_/");
        set_exception_cause(unwinder, PyExc_RuntimeError, "Frame ownership mismatch in yield_from");
        return -1;
    }

    uint16_t phase = GET_MEMBER(uint16_t, iframe,
        unwinder->debug_offsets.interpreter_frame.phase_state);
    if (phase != _PyIR_PHASE_YIELD_DELEGATED &&
        phase != (_PyIR_PHASE_CAPTURED | _PyIR_PHASE_YIELD_DELEGATED))
    {
        return 0;
    }
    uint16_t return_slot = GET_MEMBER(uint16_t, iframe, unwinder->debug_offsets.interpreter_frame.return_slot);

    uintptr_t code_addr = GET_MEMBER(uintptr_t, iframe,
        unwinder->debug_offsets.interpreter_frame.executable);
    char code[SIZEOF_CODE_OBJ];
    if (code_addr == 0 || code_addr >= Py_PTR_LIMIT ||
        code_addr > UINTPTR_MAX - sizeof(code))
    {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited frame code address");
        return -1;
    }
    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle,
                                            code_addr, sizeof(code), code) < 0)
    {
        return -1;
    }
    int locals = GET_MEMBER(int, code, unwinder->debug_offsets.code_object.nlocalsplus);
    int stack = GET_MEMBER(int, code, unwinder->debug_offsets.code_object.stacksize);
    if (locals < 0 || stack < 0 || locals >= IR_NO_DST ||
        Py_MAX(stack, 1) > IR_NO_DST - locals ||
        (return_slot != IR_NO_DST && return_slot >= locals + Py_MAX(stack, 1)))
    {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited frame return slot");
        return -1;
    }
    uintptr_t exec_addr = GET_MEMBER(uintptr_t, code,
        unwinder->debug_offsets.code_object.exec);
    Py_ssize_t nwords = GET_MEMBER(Py_ssize_t, code,
        unwinder->debug_offsets.code_object.nwords);
    char exec[SIZEOF_CODE_EXEC];
    if (exec_addr == 0 || exec_addr >= Py_PTR_LIMIT ||
        exec_addr > UINTPTR_MAX - sizeof(exec) ||
        nwords <= 0 || (uint64_t)nwords > UINT32_MAX ||
        (uint64_t)nwords > UINTPTR_MAX / sizeof(_PyIRWord))
    {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited executing image");
        return -1;
    }
    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle,
                                            exec_addr, sizeof(exec), exec) < 0)
    {
        return -1;
    }
    uintptr_t words = GET_MEMBER(uintptr_t, exec,
        unwinder->debug_offsets.code_exec.words);
    uintptr_t frame_words = GET_MEMBER(uintptr_t, iframe,
        unwinder->debug_offsets.interpreter_frame.ir_words);
    uintptr_t pc = GET_MEMBER(uintptr_t, iframe,
        unwinder->debug_offsets.interpreter_frame.instr_ptr);
    uint32_t exec_nwords = GET_MEMBER(uint32_t, exec,
        unwinder->debug_offsets.code_exec.nwords);
    if (words == 0 || words >= Py_PTR_LIMIT || words != frame_words ||
        exec_nwords != (uint32_t)nwords || pc < words ||
        pc - words < sizeof(_PyIRWord) ||
        (pc - words) % sizeof(_PyIRWord) != 0 ||
        (pc - words) / sizeof(_PyIRWord) >= (uintptr_t)nwords)
    {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited continuation");
        return -1;
    }
    /* Every canonical delegated site passed positive role admission.
     * The reached marker and matched immutable word retain that finite
     * certificate; the words' contents are never inferred from homes. */
    uintptr_t word_delta = pc - words - sizeof(_PyIRWord);
    size_t words_offset = (size_t)unwinder->debug_offsets.code_object.co_words;
    if (code_addr > UINTPTR_MAX - words_offset - sizeof(_PyIRWord) ||
        word_delta > UINTPTR_MAX - code_addr - words_offset - sizeof(_PyIRWord))
    {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited instruction address");
        return -1;
    }
    uintptr_t word_addr = code_addr + words_offset + word_delta;
    if (word_addr >= Py_PTR_LIMIT) {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited instruction address");
        return -1;
    }
    _PyIRWord word;
    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle,
                                            word_addr, sizeof(word), &word) < 0)
    {
        return -1;
    }
    int handler = IR_HANDLER(word);
    int receiver = (int)IR_D(word);
    if ((handler != YIELD_DELEGATED && handler != INSTRUMENTED_YIELD_DELEGATED) ||
        IR_A(word) != return_slot ||
        IR_B(word) < (uint32_t)locals ||
        IR_B(word) >= (uint32_t)(locals + Py_MAX(stack, 1)) ||
        receiver < locals || receiver >= locals + Py_MAX(stack, 1) ||
        receiver == return_slot ||
        receiver == (int)IR_B(word))
    {
        PyErr_SetString(PyExc_RuntimeError, "Awaited return slot or receiver does not match delegated yield");
        return -1;
    }
    size_t owned_offset = (size_t)unwinder->debug_offsets.interpreter_frame.owned_slots;
    if (gi_iframe_addr > UINTPTR_MAX - owned_offset) {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited frame slots address");
        return -1;
    }
    uintptr_t slots_addr = gi_iframe_addr
        + owned_offset;
    size_t receiver_delta = sizeof(PyValue) * (size_t)receiver;
    if (slots_addr > UINTPTR_MAX - sizeof(PyValue) ||
        receiver_delta > UINTPTR_MAX - sizeof(PyValue) - slots_addr) {
        PyErr_SetString(PyExc_RuntimeError, "Invalid awaited receiver address");
        return -1;
    }
    // The slot holds a PyValue word: only an object has a remote address.
    PyValue slot;
    err = _Py_RemoteDebug_PagedReadRemoteMemory(
        &unwinder->handle,
        slots_addr + receiver_delta,
        sizeof(slot),
        &slot);
    if (err < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read gi_await address");
        return -1;
    }
    if (PyValue_IsObject(slot)) {
        *next_coro = CLEAR_PTR_TAG(slot.bits);
    }

    return 0;
}

static int
parse_coro_chain(
    RemoteUnwinderObject *unwinder,
    uintptr_t coro_address,
    PyObject *render_to
) {
    assert((void*)coro_address != NULL);

    for (size_t depth = 0; (void*)coro_address != NULL; depth++) {
        if (depth >= MAX_FRAME_CHAIN_DEPTH) {
            PyErr_SetString(PyExc_RuntimeError,
                "Too many coroutine frames (possible infinite loop)");
            set_exception_cause(unwinder, PyExc_RuntimeError,
                "Coroutine chain depth limit exceeded");
            return -1;
        }

        if (get_coro_like_address(unwinder, coro_address, &coro_address) < 0) {
            return -1;
        }
        if ((void*)coro_address == NULL) {
            return 0;
        }

        // Read the entire generator object at once
        char gen_object[SIZEOF_GEN_OBJ];
        int err = _Py_RemoteDebug_PagedReadRemoteMemory(
            &unwinder->handle,
            coro_address,
            SIZEOF_GEN_OBJ,
            gen_object);
        if (err < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read generator object in coro chain");
            return -1;
        }

        int8_t frame_state = GET_MEMBER(int8_t, gen_object, unwinder->debug_offsets.gen_object.gi_frame_state);
        if (frame_state == FRAME_CLEARED) {
            return 0;
        }

        PyObject* name = NULL;

        // Active identities view stable arena storage; suspended ones embed it.
        uintptr_t prev_frame;
        uintptr_t gi_iframe_addr;
        if (get_coro_frame_address(unwinder, coro_address, &gi_iframe_addr) < 0) {
            return -1;
        }
        uintptr_t address_of_code_object = 0;
        if (parse_frame_object(unwinder, &name, gi_iframe_addr, &address_of_code_object, &prev_frame) < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to parse frame object in coro chain");
            return -1;
        }

        if (!name) {
            return 0;
        }

        if (PyList_AppendValue(render_to, PyValue_FromObjectBorrow(name))) {
            Py_DECREF(name);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append frame to coro chain");
            return -1;
        }
        Py_DECREF(name);

        if (frame_state != FRAME_SUSPENDED_YIELD_FROM) {
            return 0;
        }

        if (get_awaited_coro_address(unwinder, gi_iframe_addr, &coro_address) < 0) {
            return -1;
        }
    }

    return 0;
}

/* ============================================================================
 * TASK PARSING FUNCTIONS
 * ============================================================================ */

static PyObject*
create_task_result(
    RemoteUnwinderObject *unwinder,
    uintptr_t task_address
) {
    PyObject* result = NULL;
    PyObject *call_stack = NULL;
    PyObject *tn = NULL;
    char task_obj[SIZEOF_TASK_OBJ];
    uintptr_t coro_addr;

    // Create call_stack first since it's the first tuple element
    call_stack = PyList_New(0);
    if (call_stack == NULL) {
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create call stack list");
        goto error;
    }

    // Create task name/address for second tuple element
    tn = PyLong_FromUnsignedLongLong(task_address);
    if (tn == NULL) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to create task name/address");
        goto error;
    }

    // Parse coroutine chain
    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, task_address,
                                              (size_t)unwinder->async_debug_offsets.asyncio_task_object.size,
                                              task_obj) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read task object for coro chain");
        goto error;
    }

    coro_addr = GET_MEMBER_NO_TAG(uintptr_t, task_obj, unwinder->async_debug_offsets.asyncio_task_object.task_coro);

    if ((void*)coro_addr != NULL) {
        if (parse_coro_chain(unwinder, coro_addr, call_stack) < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to parse coroutine chain");
            goto error;
        }

        if (PyList_Reverse(call_stack)) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to reverse call stack");
            goto error;
        }
    }

    // Create final CoroInfo result
    RemoteDebuggingState *state = RemoteDebugging_GetStateFromObject((PyObject*)unwinder);
    result = PyStructSequence_New(state->CoroInfo_Type);
    if (result == NULL) {
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create CoroInfo");
        goto error;
    }

    // PyStructSequence_SetItem steals references, so we don't need to DECREF on success
    PyStructSequence_SET_VALUE(result, 0, PyValue_PrepareOwned(call_stack));  // This steals the reference
    PyStructSequence_SET_VALUE(result, 1, PyValue_PrepareOwned(tn));  // This steals the reference

    return result;

error:
    Py_XDECREF(result);
    Py_XDECREF(call_stack);
    Py_XDECREF(tn);
    return NULL;
}

int
parse_task(
    RemoteUnwinderObject *unwinder,
    uintptr_t task_address,
    PyObject *render_to
) {
    char is_task;
    PyObject* result = NULL;
    int err;

    err = read_char(
        unwinder,
        task_address + (uintptr_t)unwinder->async_debug_offsets.asyncio_task_object.task_is_task,
        &is_task);
    if (err) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read is_task flag");
        goto error;
    }

    if (is_task) {
        result = create_task_result(unwinder, task_address);
        if (!result) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to create task result");
            goto error;
        }
    } else {
        // Create an empty CoroInfo for non-task objects
        RemoteDebuggingState *state = RemoteDebugging_GetStateFromObject((PyObject*)unwinder);
        result = PyStructSequence_New(state->CoroInfo_Type);
        if (result == NULL) {
            set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create empty CoroInfo");
            goto error;
        }
        PyObject *empty_list = PyList_New(0);
        if (empty_list == NULL) {
            set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create empty list");
            goto error;
        }
        PyObject *task_name = PyLong_FromUnsignedLongLong(task_address);
        if (task_name == NULL) {
            Py_DECREF(empty_list);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to create task name");
            goto error;
        }
        PyStructSequence_SET_VALUE(result, 0, PyValue_PrepareOwned(empty_list));  // This steals the reference
        PyStructSequence_SET_VALUE(result, 1, PyValue_PrepareOwned(task_name));  // This steals the reference
    }
    if (PyList_AppendValue(render_to, PyValue_FromObjectBorrow(result))) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append task result to render list");
        goto error;
    }

    Py_DECREF(result);
    return 0;

error:
    Py_XDECREF(result);
    return -1;
}

/* ============================================================================
 * TASK AWAITED_BY PROCESSING
 * ============================================================================ */

static int
parse_task_awaited_by(
    RemoteUnwinderObject *unwinder,
    uintptr_t task_address,
    PyObject *awaited_by
) {
    // Read the entire TaskObj at once
    char task_obj[SIZEOF_TASK_OBJ];
    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, task_address,
                                              (size_t)unwinder->async_debug_offsets.asyncio_task_object.size,
                                              task_obj) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read task object");
        return -1;
    }

    uintptr_t task_ab_addr = GET_MEMBER_NO_TAG(uintptr_t, task_obj, unwinder->async_debug_offsets.asyncio_task_object.task_awaited_by);
    if ((void*)task_ab_addr == NULL) {
        return 0;  // No tasks waiting for this one
    }

    char awaited_by_is_a_set = GET_MEMBER(char, task_obj, unwinder->async_debug_offsets.asyncio_task_object.task_awaited_by_is_set);

    if (awaited_by_is_a_set) {
        return iterate_set_entries(unwinder, task_ab_addr, awaited_by);
    } else {
        // Single task waiting
        return parse_task(unwinder, task_ab_addr, awaited_by);
    }
}

int
process_single_task_node(
    RemoteUnwinderObject *unwinder,
    uintptr_t task_addr,
    PyObject **task_info,
    PyObject *result
) {
    PyObject *tn = NULL;
    PyObject *current_awaited_by = NULL;
    PyObject *task_id = NULL;
    PyObject *result_item = NULL;
    PyObject *coroutine_stack = NULL;

    tn = parse_task_name(unwinder, task_addr);
    if (tn == NULL) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to parse task name in single task node");
        goto error;
    }

    current_awaited_by = PyList_New(0);
    if (current_awaited_by == NULL) {
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create awaited_by list in single task node");
        goto error;
    }

    // Extract the coroutine stack for this task
    coroutine_stack = PyList_New(0);
    if (coroutine_stack == NULL) {
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create coroutine stack list in single task node");
        goto error;
    }

    if (parse_task(unwinder, task_addr, coroutine_stack) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to parse task coroutine stack in single task node");
        goto error;
    }

    task_id = PyLong_FromUnsignedLongLong(task_addr);
    if (task_id == NULL) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to create task ID in single task node");
        goto error;
    }

    RemoteDebuggingState *state = RemoteDebugging_GetStateFromObject((PyObject*)unwinder);
    result_item = PyStructSequence_New(state->TaskInfo_Type);
    if (result_item == NULL) {
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create TaskInfo in single task node");
        goto error;
    }

    PyStructSequence_SET_VALUE(result_item, 0, PyValue_PrepareOwned(task_id));  // steals ref
    PyStructSequence_SET_VALUE(result_item, 1, PyValue_PrepareOwned(tn));  // steals ref
    PyStructSequence_SET_VALUE(result_item, 2, PyValue_PrepareOwned(coroutine_stack));  // steals ref
    PyStructSequence_SET_VALUE(result_item, 3, PyValue_PrepareOwned(current_awaited_by));  // steals ref

    // References transferred to tuple
    task_id = NULL;
    tn = NULL;
    coroutine_stack = NULL;
    current_awaited_by = NULL;

    if (PyList_AppendValue(result, PyValue_FromObjectBorrow(result_item))) {
        Py_DECREF(result_item);
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append result item in single task node");
        return -1;
    }
    if (task_info != NULL) {
        *task_info = result_item;
    }
    Py_DECREF(result_item);

    // Get back current_awaited_by reference for parse_task_awaited_by
    PyValue current_awaited_by_v = PyValue_DUP(PyStructSequence_GET_VALUE(result_item, 3));
    current_awaited_by = PyValue_IsNull(current_awaited_by_v) ? NULL : _PyValue_AsObjectStealAt(current_awaited_by_v, BOX_SITE_FIELD);
    if (current_awaited_by == NULL) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to get awaited_by in single task node");
        return -1;
    }
    int rc = parse_task_awaited_by(unwinder, task_addr, current_awaited_by);
    Py_DECREF(current_awaited_by);
    if (rc < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to parse awaited_by in single task node");
        // No cleanup needed here since all references were transferred to result_item
        // and result_item was already added to result list and decreffed
        return -1;
    }

    return 0;

error:
    Py_XDECREF(tn);
    Py_XDECREF(current_awaited_by);
    Py_XDECREF(task_id);
    Py_XDECREF(result_item);
    Py_XDECREF(coroutine_stack);
    return -1;
}

static int
process_task_waiters(
    RemoteUnwinderObject *unwinder,
    PyObject *result
) {
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(result); i++) {
        PyValue task_info_v = PyList_GetValue(result, i);
        PyObject *task_info = PyValue_IsNull(task_info_v) ? NULL : _PyValue_AsObjectStealAt(task_info_v, BOX_SITE_FIELD);
        if (task_info == NULL) {
            return -1;
        }
        PyValue waiters_v = PyValue_DUP(PyStructSequence_GET_VALUE(task_info, 3));
        PyObject *waiters = PyValue_IsNull(waiters_v) ? NULL : _PyValue_AsObjectStealAt(waiters_v, BOX_SITE_FIELD);
        Py_DECREF(task_info);
        if (waiters == NULL) {
            return -1;
        }
        for (Py_ssize_t j = 0; j < PyList_GET_SIZE(waiters); j++) {
            if (PyList_GET_SIZE(result) >= MAX_TASK_WAITER_WALK_TASKS) {
                PyErr_SetString(PyExc_RuntimeError,
                    "Too many task waiters (possible infinite loop)");
                set_exception_cause(unwinder, PyExc_RuntimeError,
                    "Task waiter walk size limit exceeded");
                Py_DECREF(waiters);
                return -1;
            }
            PyValue waiter_v = PyList_GetValue(waiters, j);
            PyObject *waiter = PyValue_IsNull(waiter_v) ? NULL : _PyValue_AsObjectStealAt(waiter_v, BOX_SITE_FIELD);
            if (waiter == NULL) {
                Py_DECREF(waiters);
                return -1;
            }
            // CoroInfo item 1 holds the waiter task address stored by parse_task().
            PyValue task_id_v = PyValue_DUP(PyStructSequence_GET_VALUE(waiter, 1));
            PyObject *task_id = PyValue_IsNull(task_id_v) ? NULL : _PyValue_AsObjectStealAt(task_id_v, BOX_SITE_FIELD);
            Py_DECREF(waiter);
            if (task_id == NULL) {
                Py_DECREF(waiters);
                return -1;
            }
            void *task_ptr = _PyValue_IntAsVoidPtr(PyValue_FromObjectBorrow(task_id));
            Py_DECREF(task_id);
            if (task_ptr == NULL && PyErr_Occurred()) {
                set_exception_cause(unwinder, PyExc_RuntimeError,
                                    "Failed to parse waiter task ID");
                Py_DECREF(waiters);
                return -1;
            }
            if (process_single_task_node(
                    unwinder, (uintptr_t)task_ptr, NULL, result) < 0)
            {
                Py_DECREF(waiters);
                return -1;
            }
        }
        Py_DECREF(waiters);
    }

    return 0;
}

/* ============================================================================
 * RUNNING TASK FUNCTIONS
 * ============================================================================ */

int
find_running_task_in_thread(
    RemoteUnwinderObject *unwinder,
    uintptr_t thread_state_addr,
    uintptr_t *running_task_addr
) {
    *running_task_addr = (uintptr_t)NULL;

    uintptr_t address_of_running_loop;
    int bytes_read = read_py_ptr(
        unwinder,
        thread_state_addr + (uintptr_t)unwinder->async_debug_offsets.asyncio_thread_state.asyncio_running_loop,
        &address_of_running_loop);
    if (bytes_read == -1) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read running loop address");
        return -1;
    }

    // no asyncio loop is now running
    if ((void*)address_of_running_loop == NULL) {
        return 0;
    }

    int err = read_ptr(
        unwinder,
        thread_state_addr + (uintptr_t)unwinder->async_debug_offsets.asyncio_thread_state.asyncio_running_task,
        running_task_addr);
    if (err) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read running task address");
        return -1;
    }

    return 0;
}

int
get_task_frame(RemoteUnwinderObject *unwinder, uintptr_t task_addr, uintptr_t *frame_addr) {
    uintptr_t running_coro_addr = 0;

    if(read_py_ptr(
        unwinder,
        task_addr + (uintptr_t)unwinder->async_debug_offsets.asyncio_task_object.task_coro,
        &running_coro_addr) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Running task coro read failed");
        return -1;
    }

    if (running_coro_addr == 0) {
        PyErr_SetString(PyExc_RuntimeError, "Running task coro is NULL");
        set_exception_cause(unwinder, PyExc_RuntimeError, "Running task coro address is NULL");
        return -1;
    }

    if (get_coro_like_address(unwinder, running_coro_addr, &running_coro_addr) < 0) {
        return -1;
    }

    return get_coro_frame_address(unwinder, running_coro_addr, frame_addr);
}

/* ============================================================================
 * ASYNC FRAME CHAIN PARSING
 * ============================================================================ */

int
parse_async_frame_chain(
    RemoteUnwinderObject *unwinder,
    PyObject *calls,
    uintptr_t address_of_thread,
    uintptr_t running_task_frame
) {
    uintptr_t address_of_current_frame;
    if (find_running_frame(unwinder, address_of_thread, &address_of_current_frame) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Running frame search failed in async chain");
        return -1;
    }

    size_t frame_count = 0;
    while ((void*)address_of_current_frame != NULL) {
        if (++frame_count > MAX_FRAME_CHAIN_DEPTH) {
            PyErr_SetString(PyExc_RuntimeError, "Too many async stack frames (possible infinite loop)");
            set_exception_cause(unwinder, PyExc_RuntimeError, "Async frame chain iteration limit exceeded");
            return -1;
        }
        PyObject* frame_info = NULL;
        uintptr_t address_of_code_object;

        uintptr_t this_frame = address_of_current_frame;
        int res = parse_frame_object(
            unwinder,
            &frame_info,
            address_of_current_frame,
            &address_of_code_object,
            &address_of_current_frame
        );

        if (res < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Async frame object parsing failed in chain");
            return -1;
        }

        if (!frame_info) {
            continue;
        }

        if (PyList_AppendValue(calls, PyValue_FromObjectBorrow(frame_info)) == -1) {
            Py_DECREF(frame_info);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append frame info to async chain");
            return -1;
        }

        Py_DECREF(frame_info);

        // Stop at the task's own frame. Code objects are shared by
        // recursive calls, so they cannot identify it.
        if (this_frame == running_task_frame) {
            break;
        }
    }

    return 0;
}

/* ============================================================================
 * AWAITED BY PARSING FUNCTIONS
 * ============================================================================ */

static int
append_awaited_by_for_thread(
    RemoteUnwinderObject *unwinder,
    uintptr_t head_addr,
    PyObject *result
) {
    char task_node[SIZEOF_LLIST_NODE];

    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, head_addr,
                                              sizeof(task_node), task_node) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read task node head");
        return -1;
    }

    size_t iteration_count = 0;
    const size_t MAX_ITERATIONS = 2 << 15;  // A reasonable upper bound

    while (GET_MEMBER(uintptr_t, task_node, unwinder->debug_offsets.llist_node.next) != head_addr) {
        if (++iteration_count > MAX_ITERATIONS) {
            PyErr_SetString(PyExc_RuntimeError, "Task list appears corrupted");
            set_exception_cause(unwinder, PyExc_RuntimeError, "Task list iteration limit exceeded");
            return -1;
        }

        uintptr_t next_node = GET_MEMBER(uintptr_t, task_node, unwinder->debug_offsets.llist_node.next);
        if (next_node == 0) {
            PyErr_SetString(PyExc_RuntimeError,
                           "Invalid linked list structure reading remote memory");
            set_exception_cause(unwinder, PyExc_RuntimeError, "NULL pointer in task linked list");
            return -1;
        }

        uintptr_t task_addr = next_node
            - (uintptr_t)unwinder->async_debug_offsets.asyncio_task_object.task_node;

        if (process_single_task_node(unwinder, task_addr, NULL, result) < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to process task node in awaited_by");
            return -1;
        }

        // Read next node
        if (_Py_RemoteDebug_PagedReadRemoteMemory(
                &unwinder->handle,
                next_node,
                sizeof(task_node),
                task_node) < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read next task node in awaited_by");
            return -1;
        }
    }

    return 0;
}

int
append_awaited_by(
    RemoteUnwinderObject *unwinder,
    unsigned long tid,
    uintptr_t head_addr,
    PyObject *result)
{
    PyObject *tid_py = PyLong_FromUnsignedLong(tid);
    if (tid_py == NULL) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to create thread ID object");
        return -1;
    }

    PyObject* awaited_by_for_thread = PyList_New(0);
    if (awaited_by_for_thread == NULL) {
        Py_DECREF(tid_py);
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create awaited_by thread list");
        return -1;
    }

    RemoteDebuggingState *state = RemoteDebugging_GetStateFromObject((PyObject*)unwinder);
    PyObject *result_item = PyStructSequence_New(state->AwaitedInfo_Type);
    if (result_item == NULL) {
        Py_DECREF(tid_py);
        Py_DECREF(awaited_by_for_thread);
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create AwaitedInfo");
        return -1;
    }

    PyStructSequence_SET_VALUE(result_item, 0, PyValue_PrepareOwned(tid_py));  // steals ref
    PyStructSequence_SET_VALUE(result_item, 1, PyValue_PrepareOwned(awaited_by_for_thread));  // steals ref
    if (PyList_AppendValue(result, PyValue_FromObjectBorrow(result_item))) {
        Py_DECREF(result_item);
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append awaited_by result item");
        return -1;
    }
    Py_DECREF(result_item);

    if (append_awaited_by_for_thread(unwinder, head_addr, awaited_by_for_thread))
    {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append awaited_by for thread");
        return -1;
    }

    return 0;
}

/* ============================================================================
 * THREAD PROCESSOR FUNCTIONS FOR ASYNCIO
 * ============================================================================ */

int
process_thread_for_awaited_by(
    RemoteUnwinderObject *unwinder,
    uintptr_t thread_state_addr,
    unsigned long tid,
    void *context
) {
    PyObject *result = (PyObject *)context;
    uintptr_t head_addr = thread_state_addr + (uintptr_t)unwinder->async_debug_offsets.asyncio_thread_state.asyncio_tasks_head;
    return append_awaited_by(unwinder, tid, head_addr, result);
}

static int
process_running_task_chain(
    RemoteUnwinderObject *unwinder,
    uintptr_t running_task_addr,
    uintptr_t thread_state_addr,
    PyObject *result
) {
    uintptr_t running_task_frame = 0;
    if(get_task_frame(unwinder, running_task_addr, &running_task_frame) < 0) {
        return -1;
    }

    // First, add this task to the result
    PyObject *task_info = NULL;
    if (process_single_task_node(unwinder, running_task_addr, &task_info, result) < 0) {
        return -1;
    }

    // Get the chain from the current frame to this task
    PyValue coro_chain_v = PyValue_DUP(PyStructSequence_GET_VALUE(task_info, 2));
    PyObject *coro_chain = PyValue_IsNull(coro_chain_v) ? NULL : _PyValue_AsObjectStealAt(coro_chain_v, BOX_SITE_FIELD);
    if (coro_chain == NULL) {
        return -1;
    }
    PyObject *coro_info = NULL;
    PyObject *frame_chain = NULL;
    if (PyList_GET_SIZE(coro_chain) != 1) {
        PyErr_Format(PyExc_RuntimeError,
            "Expected single-item coro chain, got %zd items",
            PyList_GET_SIZE(coro_chain));
        set_exception_cause(unwinder, PyExc_RuntimeError, "Coro chain is not a single item");
        goto error;
    }
    PyValue coro_info_v = PyList_GetValue(coro_chain, 0);
    coro_info = PyValue_IsNull(coro_info_v) ? NULL : _PyValue_AsObjectStealAt(coro_info_v, BOX_SITE_FIELD);
    if (coro_info == NULL) {
        goto error;
    }
    PyValue frame_chain_v = PyValue_DUP(PyStructSequence_GET_VALUE(coro_info, 0));
    frame_chain = PyValue_IsNull(frame_chain_v) ? NULL : _PyValue_AsObjectStealAt(frame_chain_v, BOX_SITE_FIELD);
    if (frame_chain == NULL) {
        goto error;
    }

    // Clear the coro_chain
    if (PyList_Clear(frame_chain) < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to clear coroutine chain");
        goto error;
    }

    // Add the chain from the current frame to this task
    if (parse_async_frame_chain(unwinder, frame_chain, thread_state_addr, running_task_frame) < 0) {
        goto error;
    }

    // Now find all tasks that are waiting for this task and process them
    if (process_task_waiters(unwinder, result) < 0) {
        goto error;
    }

    Py_DECREF(frame_chain);
    Py_DECREF(coro_info);
    Py_DECREF(coro_chain);
    return 0;

error:
    Py_XDECREF(frame_chain);
    Py_XDECREF(coro_info);
    Py_DECREF(coro_chain);
    return -1;
}

int
process_thread_for_async_stack_trace(
    RemoteUnwinderObject *unwinder,
    uintptr_t thread_state_addr,
    unsigned long tid,
    void *context
) {
    PyObject *result = (PyObject *)context;

    // Find running task in this thread
    uintptr_t running_task_addr;
    if (find_running_task_in_thread(unwinder, thread_state_addr, &running_task_addr) < 0) {
        return 0;
    }

    // If we found a running task, process it and its waiters
    if ((void*)running_task_addr != NULL) {
        PyObject *task_list = PyList_New(0);
        if (task_list == NULL) {
            set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create task list for thread");
            return -1;
        }

        if (process_running_task_chain(unwinder, running_task_addr, thread_state_addr, task_list) < 0) {
            Py_DECREF(task_list);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to process running task chain");
            return -1;
        }

        // Create AwaitedInfo structure for this thread
        PyObject *tid_py = PyLong_FromUnsignedLong(tid);
        if (tid_py == NULL) {
            Py_DECREF(task_list);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to create thread ID");
            return -1;
        }

        RemoteDebuggingState *state = RemoteDebugging_GetStateFromObject((PyObject*)unwinder);
        PyObject *awaited_info = PyStructSequence_New(state->AwaitedInfo_Type);
        if (awaited_info == NULL) {
            Py_DECREF(tid_py);
            Py_DECREF(task_list);
            set_exception_cause(unwinder, PyExc_MemoryError, "Failed to create AwaitedInfo");
            return -1;
        }

        PyStructSequence_SET_VALUE(awaited_info, 0, PyValue_PrepareOwned(tid_py));  // steals ref
        PyStructSequence_SET_VALUE(awaited_info, 1, PyValue_PrepareOwned(task_list));  // steals ref

        if (PyList_AppendValue(result, PyValue_FromObjectBorrow(awaited_info))) {
            Py_DECREF(awaited_info);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append AwaitedInfo to result");
            return -1;
        }
        Py_DECREF(awaited_info);
    }

    return 0;
}
