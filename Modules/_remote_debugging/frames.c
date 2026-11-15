/******************************************************************************
 * Remote Debugging Module - Frame Functions
 *
 * This file contains functions for parsing interpreter frames and
 * managing stack chunks from remote process memory.
 ******************************************************************************/

#define Py_VALUE_CORE 1
#include "_remote_debugging.h"
#include "pycore_list.h"          // PyList_AppendValue()
#include "pycore_pyvalue.h"       // Py_PTR_LIMIT
#include "pycore_value.h"         // PyValue_FromObjectBorrow()

/* ============================================================================
 * STACK CHUNK MANAGEMENT FUNCTIONS
 * ============================================================================ */

void
cleanup_stack_chunks(StackChunkList *chunks)
{
    for (size_t i = 0; i < chunks->count; ++i) {
        PyMem_RawFree(chunks->chunks[i].local_copy);
    }
    PyMem_RawFree(chunks->chunks);
}

static int
process_single_stack_chunk(
    RemoteUnwinderObject *unwinder,
    uintptr_t chunk_addr,
    StackChunkInfo *chunk_info
) {
    // Read the target header first; its allocation size is not a local ABI.
    size_t current_size = (size_t)unwinder->debug_offsets.stack_chunk.size;
    if (chunk_addr > UINTPTR_MAX - current_size) {
        PyErr_SetString(PyExc_RuntimeError, "Invalid stack chunk address");
        return -1;
    }

    char *this_chunk = PyMem_RawMalloc(current_size);
    if (!this_chunk) {
        PyErr_NoMemory();
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to allocate stack chunk buffer");
        return -1;
    }

    if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, chunk_addr, current_size, this_chunk) < 0) {
        PyMem_RawFree(this_chunk);
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read stack chunk");
        return -1;
    }

    // Check actual size and reread if necessary
    size_t actual_size = GET_MEMBER(size_t, this_chunk, unwinder->debug_offsets.stack_chunk.chunk_size);
    // Validate even when the allocation happens to equal the header size.
    if (actual_size < current_size || actual_size > MAX_STACK_CHUNK_SIZE ||
        chunk_addr > UINTPTR_MAX - actual_size) {
        PyMem_RawFree(this_chunk);
        PyErr_Format(PyExc_RuntimeError,
            "Invalid stack chunk size %zu (corrupted remote memory)", actual_size);
        set_exception_cause(unwinder, PyExc_RuntimeError,
            "Invalid stack chunk size (corrupted remote memory)");
        return -1;
    }

    if (actual_size != current_size) {
        char *tmp = PyMem_RawRealloc(this_chunk, actual_size);
        if (!tmp) {
            PyMem_RawFree(this_chunk);
            PyErr_NoMemory();
            set_exception_cause(unwinder, PyExc_MemoryError, "Failed to reallocate stack chunk buffer");
            return -1;
        }
        this_chunk = tmp;

        if (_Py_RemoteDebug_PagedReadRemoteMemory(&unwinder->handle, chunk_addr, actual_size, this_chunk) < 0) {
            PyMem_RawFree(this_chunk);
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to reread stack chunk with correct size");
            return -1;
        }
        current_size = actual_size;
    }

    chunk_info->remote_addr = chunk_addr;
    chunk_info->size = current_size;
    chunk_info->data_offset = (size_t)unwinder->debug_offsets.stack_chunk.data;
    chunk_info->local_copy = this_chunk;
    return 0;
}

int
copy_stack_chunks(RemoteUnwinderObject *unwinder,
                  uintptr_t tstate_addr,
                  StackChunkList *out_chunks)
{
    uintptr_t chunk_addr;
    StackChunkInfo *chunks = NULL;
    size_t count = 0;
    size_t max_chunks = 16;

    if (read_ptr(unwinder, tstate_addr + (uintptr_t)unwinder->debug_offsets.thread_state.datastack_chunk, &chunk_addr)) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read initial stack chunk address");
        return -1;
    }

    chunks = PyMem_RawMalloc(max_chunks * sizeof(StackChunkInfo));
    if (!chunks) {
        PyErr_NoMemory();
        set_exception_cause(unwinder, PyExc_MemoryError, "Failed to allocate stack chunks array");
        return -1;
    }

    const size_t MAX_STACK_CHUNKS = 4096;
    while (chunk_addr != 0 && count < MAX_STACK_CHUNKS) {
        // Grow array if needed
        if (count >= max_chunks) {
            max_chunks *= 2;
            StackChunkInfo *new_chunks = PyMem_RawRealloc(chunks, max_chunks * sizeof(StackChunkInfo));
            if (!new_chunks) {
                PyErr_NoMemory();
                set_exception_cause(unwinder, PyExc_MemoryError, "Failed to grow stack chunks array");
                goto error;
            }
            chunks = new_chunks;
        }

        // Process this chunk
        if (process_single_stack_chunk(unwinder, chunk_addr, &chunks[count]) < 0) {
            set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to process stack chunk");
            goto error;
        }

        // Get next chunk address and increment count
        chunk_addr = GET_MEMBER(uintptr_t, chunks[count].local_copy, unwinder->debug_offsets.stack_chunk.previous);
        count++;
    }

    out_chunks->chunks = chunks;
    out_chunks->count = count;
    return 0;

error:
    for (size_t i = 0; i < count; ++i) {
        PyMem_RawFree(chunks[i].local_copy);
    }
    PyMem_RawFree(chunks);
    return -1;
}

void *
find_frame_in_chunks(StackChunkList *chunks, uintptr_t remote_ptr)
{
    for (size_t i = 0; i < chunks->count; ++i) {
        // Validate size: reject garbage that would cause underflow
        if (chunks->chunks[i].size <= chunks->chunks[i].data_offset) {
            // Skip this chunk - corrupted size from remote memory
            continue;
        }
        uintptr_t base = chunks->chunks[i].remote_addr + chunks->chunks[i].data_offset;
        size_t payload = chunks->chunks[i].size - chunks->chunks[i].data_offset;

        if (payload >= SIZEOF_INTERP_FRAME &&
                remote_ptr >= base &&
                remote_ptr - base <= payload - SIZEOF_INTERP_FRAME) {
            return (char *)chunks->chunks[i].local_copy + (remote_ptr - chunks->chunks[i].remote_addr);
        }
    }
    return NULL;
}

/* ============================================================================
 * FRAME PARSING FUNCTIONS
 * ============================================================================ */

enum { FRAME_PARSE_INTERPRETER = 2, FRAME_PARSE_NOT_IN_CHUNKS = 3 };

/* Membership is nonowning: an even sequence alone never grants a lifetime. */
static int
delegation_error(void)
{
    PyErr_SetString(PyExc_RuntimeError,
                    "Incomplete sample: invalid or transitional generator delegation");
    return -1;
}

static int
read_fresh(RemoteUnwinderObject *unwinder, uintptr_t address,
           size_t size, void *buffer)
{
    if (address == 0 || address >= Py_PTR_LIMIT ||
        size > Py_PTR_LIMIT - address)
    {
        return delegation_error();
    }
    return _Py_RemoteDebug_ReadRemoteMemory(&unwinder->handle,
                                           address, size, buffer);
}

static int
read_membership(RemoteUnwinderObject *unwinder, uintptr_t frame_addr,
                uintptr_t *membership)
{
    size_t frame_offset = (size_t)unwinder->debug_offsets.gen_object.gi_iframe;
    size_t offset = (size_t)unwinder->debug_offsets.gen_object.gi_delegation;
    if (frame_addr < frame_offset || offset > UINTPTR_MAX - (frame_addr - frame_offset)) {
        return delegation_error();
    }
    return read_fresh(unwinder, frame_addr - frame_offset + offset,
                      sizeof(*membership), membership);
}

static int
read_frame_owner(RemoteUnwinderObject *unwinder, uintptr_t address, char *owner)
{
    size_t offset = (size_t)unwinder->debug_offsets.interpreter_frame.owner;
    if (offset > UINTPTR_MAX - address) {
        return delegation_error();
    }
    return read_fresh(unwinder, address + offset, sizeof(*owner), owner);
}

/* Returns a cache miss for a stopped retained member. Its effective PC must
 * be decoded from this stop, rather than reused from an earlier sample. */
int
frame_cache_memberships_valid(RemoteUnwinderObject *unwinder,
                              const FrameCacheEntry *entry)
{
    if (PyList_GET_SIZE(entry->frame_list) > entry->num_addrs) {
        return 0;
    }
    for (Py_ssize_t i = 0; i < entry->num_addrs; i++) {
        uintptr_t address = entry->addrs[i];
        if (address == 0) {
            continue;  /* Synthetic marker. */
        }
        char owner;
        if (read_frame_owner(unwinder, address, &owner) < 0) {
            return -1;
        }
        if (owner != FRAME_OWNED_BY_GENERATOR) {
            continue;
        }
        uintptr_t membership;
        if (read_membership(unwinder, address, &membership) < 0) {
            return -1;
        }
        if (membership != 0) {
            if (!unwinder->threads_stopped) {
                return delegation_error();
            }
            return 0;
        }
    }
    return 1;
}

/* The strong frame code pin owns both the executing image and its immutable
 * plan. Validate that relationship before interpreting any row pointer. */
static int
read_delegation_code(RemoteUnwinderObject *unwinder, const char *frame,
                     char *code, char *exec)
{
    const _Py_DebugOffsets *d = &unwinder->debug_offsets;
    uintptr_t code_addr = GET_MEMBER(uintptr_t, frame, d->interpreter_frame.executable);
    if (code_addr % _Alignof(PyCodeObject) != 0) {
        return delegation_error();
    }
    if (read_fresh(unwinder, code_addr, SIZEOF_CODE_OBJ, code) < 0) {
        return -1;
    }
    uintptr_t exec_addr = GET_MEMBER(uintptr_t, code, d->code_object.exec);
    if (read_fresh(unwinder, exec_addr, SIZEOF_CODE_EXEC, exec) < 0) {
        return -1;
    }
    Py_ssize_t nwords = GET_MEMBER(Py_ssize_t, code, d->code_object.nwords);
    uintptr_t words = GET_MEMBER(uintptr_t, exec, d->code_exec.words);
    int locals = GET_MEMBER(int, code, d->code_object.nlocalsplus);
    int stack = GET_MEMBER(int, code, d->code_object.stacksize);
    if (nwords <= 0 || (uint64_t)nwords > UINT32_MAX ||
        GET_MEMBER(uint32_t, exec, d->code_exec.nwords) != (uint64_t)nwords ||
        words == 0 || words >= Py_PTR_LIMIT ||
        (uint64_t)nwords > (Py_PTR_LIMIT - words) / sizeof(_PyIRWord) ||
        words != GET_MEMBER(uintptr_t, frame, d->interpreter_frame.ir_words) ||
        locals < 0 || stack < 0 || locals >= IR_NO_DST ||
        Py_MAX(stack, 1) > IR_NO_DST - locals ||
        GET_MEMBER(uint32_t, exec, d->code_exec.nlocalsplus) != (uint32_t)locals)
    {
        return delegation_error();
    }
    return 0;
}

static int
add_plan_array(uintptr_t *address, uint32_t count, size_t width)
{
    if (width == 0) {
        return 0;
    }
    if (*address >= Py_PTR_LIMIT || count > (Py_PTR_LIMIT - *address) / width) {
        return delegation_error();
    }
    *address += (size_t)count * width;
    return 0;
}

static int
read_delegation_loop(RemoteUnwinderObject *unwinder, uintptr_t loop_addr,
                     const char *frame, const char *code, const char *exec,
                     _PyIRDelegationLoop *loop)
{
    const _Py_DebugOffsets *d = &unwinder->debug_offsets;
    uintptr_t plan_addr = GET_MEMBER(uintptr_t, exec, d->code_exec.semantic_plan);
    if (plan_addr % _Alignof(_PyIRCodePlan) != 0 ||
        loop_addr % _Alignof(_PyIRDelegationLoop) != 0)
    {
        return delegation_error();
    }
    char plan[sizeof(_PyIRCodePlan)];
    if (read_fresh(unwinder, plan_addr, sizeof(plan), plan) < 0) {
        return -1;
    }
    uint32_t nsites = GET_MEMBER(uint32_t, plan, d->code_plan.nsites);
    uint32_t nphases = GET_MEMBER(uint32_t, plan, d->code_plan.nphases);
    uint32_t nranges = GET_MEMBER(uint32_t, plan, d->code_plan.nranges);
    uint32_t nloops = GET_MEMBER(uint32_t, plan, d->code_plan.nloops);
    uintptr_t rows = plan_addr + sizeof(plan);
    if (add_plan_array(&rows, nsites, sizeof(uint32_t)) < 0 ||
        add_plan_array(&rows, nphases, sizeof(_PyIRPhaseSite)) < 0 ||
        add_plan_array(&rows, nranges, sizeof(_PyIRPhaseRange)) < 0)
    {
        return -1;
    }
    if (rows > Py_PTR_LIMIT - (sizeof(uint32_t) - 1)) {
        return delegation_error();
    }
    rows = (rows + sizeof(uint32_t) - 1) & ~(uintptr_t)(sizeof(uint32_t) - 1);
    uintptr_t end = rows;
    if (add_plan_array(&end, nloops, sizeof(*loop)) < 0 ||
        loop_addr < rows || loop_addr >= end ||
        (loop_addr - rows) % sizeof(*loop) != 0)
    {
        return delegation_error();
    }
    char row[sizeof(*loop)];
    if (read_fresh(unwinder, loop_addr, sizeof(row), row) < 0) {
        return -1;
    }
#define READ_LOOP(type, field) \
    loop->field = GET_MEMBER(type, row, d->delegation_loop.field)
    READ_LOOP(uint32_t, send);
    READ_LOOP(uint32_t, yield);
    READ_LOOP(uint32_t, resume);
    READ_LOOP(uint32_t, backedge);
    READ_LOOP(uint32_t, first);
    READ_LOOP(uint32_t, count);
    READ_LOOP(uint16_t, receiver);
    READ_LOOP(uint16_t, transfer);
    READ_LOOP(uint16_t, resume_input);
    READ_LOOP(uint16_t, flags);
#undef READ_LOOP
    uint32_t nwords = GET_MEMBER(uint32_t, exec, d->code_exec.nwords);
    int locals = GET_MEMBER(int, code, d->code_object.nlocalsplus);
    int stack = GET_MEMBER(int, code, d->code_object.stacksize);
    if (loop->send >= nwords || nwords - loop->send <= 3 ||
        loop->yield != loop->send + 1 || loop->resume != loop->send + 2 ||
        loop->backedge != loop->send + 3 ||
        loop->flags != _PyIR_DELEGATION_NULL_CONTROL ||
        loop->first > nranges || loop->count == 0 || loop->count > nranges - loop->first ||
        loop->receiver < locals || loop->transfer != (uint32_t)loop->receiver + 2 ||
        loop->transfer >= locals + Py_MAX(stack, 1) ||
        loop->resume_input != loop->transfer)
    {
        return delegation_error();
    }
    uintptr_t code_addr = GET_MEMBER(uintptr_t, frame, d->interpreter_frame.executable);
    uintptr_t words_addr = code_addr;
    if (add_plan_array(&words_addr, 1, (size_t)d->code_object.co_words) < 0 ||
        add_plan_array(&words_addr, loop->send, sizeof(_PyIRWord)) < 0)
    {
        return -1;
    }
    /* Check pristine words, since specialization may rewrite the running copy. */
    _PyIRWord words[4];
    if (read_fresh(unwinder, words_addr, sizeof(words), words) < 0) {
        return -1;
    }
    if (IR_HANDLER(words[0]) != SEND || IR_B(words[0]) != loop->receiver ||
        IR_HANDLER(words[1]) != YIELD_DELEGATED ||
        IR_A(words[1]) != loop->transfer || IR_B(words[1]) != loop->transfer ||
        IR_D(words[1]) != loop->receiver || IR_HANDLER(words[2]) != RESUME ||
        IR_HANDLER(words[3]) != JUMP_BACKWARD_NO_INTERRUPT ||
        IR_CD(words[3]) != loop->send)
    {
        return delegation_error();
    }
    return 0;
}

/* Only called while all target threads remain stopped. No retry can make an
 * odd record commit while its writer is stopped. */
static int
resolve_delegation(RemoteUnwinderObject *unwinder, uintptr_t record_addr,
                   uintptr_t frame_addr, char *frame, int8_t *frame_state)
{
    const _Py_DebugOffsets *d = &unwinder->debug_offsets;
    assert(unwinder->threads_stopped);
    char record[sizeof(_PyGenDelegation)];
    if (read_fresh(unwinder, record_addr, sizeof(record), record) < 0) {
        return -1;
    }
#define RECORD(type, field) GET_MEMBER(type, record, d->gen_delegation.field)
    uint64_t sequence = RECORD(uint64_t, sequence);
    uint16_t count = RECORD(uint16_t, count);
    uint16_t capacity = RECORD(uint16_t, capacity);
    uint16_t debt = RECORD(uint16_t, recursion_debt);
    uint8_t state = RECORD(uint8_t, state);
    if (d->free_threaded || record_addr % _Alignof(_PyGenDelegation) != 0 ||
        RECORD(uintptr_t, links) % _Alignof(_PyGenDelegationLink) != 0 ||
        (sequence & 1) || RECORD(uint8_t, flags) != 0 ||
        (state != _Py_GEN_DELEGATION_SUSPENDED && state != _Py_GEN_DELEGATION_RUNNING) ||
        count == 0 || count > _Py_GEN_DELEGATION_MAX_MEMBERS || count > capacity ||
        (capacity != 4 && capacity != 8 && capacity != 16 && capacity != 32 && capacity != 64) ||
        debt != (state == _Py_GEN_DELEGATION_RUNNING ? count : 0) ||
        (state == _Py_GEN_DELEGATION_SUSPENDED &&
         (RECORD(uintptr_t, external_frame) != 0 || RECORD(uintptr_t, external_exc) != 0)) ||
        (state == _Py_GEN_DELEGATION_RUNNING &&
         (RECORD(uintptr_t, external_frame) == 0 || RECORD(uintptr_t, external_exc) == 0 ||
          RECORD(uintptr_t, external_frame) >= Py_PTR_LIMIT || RECORD(uintptr_t, external_exc) >= Py_PTR_LIMIT)))
    {
        return delegation_error();
    }
    char links[_Py_GEN_DELEGATION_MAX_MEMBERS * sizeof(_PyGenDelegationLink)];
    if (read_fresh(unwinder, RECORD(uintptr_t, links),
                   count * sizeof(_PyGenDelegationLink), links) < 0)
    {
        return -1;
    }
    uintptr_t previous = RECORD(uintptr_t, external_frame);
    int found = 0;
    for (uint16_t i = 0; i < count; i++) {
        const char *link = links + i * sizeof(_PyGenDelegationLink);
        uintptr_t gen_addr = GET_MEMBER(uintptr_t, link, d->delegation_link.generator);
        uintptr_t loop_addr = GET_MEMBER(uintptr_t, link, d->delegation_link.loop);
        if (gen_addr % _Alignof(PyGenObject) != 0) {
            return delegation_error();
        }
        for (uint16_t j = 0; j < i; j++) {
            if (GET_MEMBER(uintptr_t, links + j * sizeof(_PyGenDelegationLink),
                           d->delegation_link.generator) == gen_addr)
            {
                return delegation_error();
            }
        }
        char gen[SIZEOF_GEN_OBJ];
        if (read_fresh(unwinder, gen_addr, sizeof(gen), gen) < 0) {
            return -1;
        }
        if (GET_MEMBER(uintptr_t, gen, d->gen_object.gi_delegation) != record_addr ||
            (i == 0 && gen_addr != RECORD(uintptr_t, root)) ||
            (i + 1 == count && (gen_addr != RECORD(uintptr_t, leaf) || loop_addr != 0)))
        {
            return delegation_error();
        }
        uintptr_t member_addr = gen_addr + d->gen_object.gi_iframe;
        char *member = gen + d->gen_object.gi_iframe;
        if (GET_MEMBER(char, member, d->interpreter_frame.owner) != FRAME_OWNED_BY_GENERATOR ||
            GET_MEMBER(uintptr_t, member, d->interpreter_frame.previous) != previous)
        {
            return delegation_error();
        }
        previous = member_addr;
        char code[SIZEOF_CODE_OBJ], exec[SIZEOF_CODE_EXEC];
        if (read_delegation_code(unwinder, member, code, exec) < 0) {
            return -1;
        }
        int8_t effective_state;
        if (i + 1 != count) {
            _PyIRDelegationLoop loop;
            if (read_delegation_loop(unwinder, loop_addr, member, code, exec, &loop) < 0) {
                return -1;
            }
            uintptr_t homes_addr = member_addr + d->interpreter_frame.owned_slots;
            if (add_plan_array(&homes_addr, loop.receiver, sizeof(PyValue)) < 0) {
                return -1;
            }
            PyValue homes[3];
            if (read_fresh(unwinder, homes_addr, sizeof(homes), homes) < 0) {
                return -1;
            }
            uintptr_t next_gen = GET_MEMBER(uintptr_t,
                links + (i + 1) * sizeof(_PyGenDelegationLink), d->delegation_link.generator);
            if (!PyValue_IsObject(homes[0]) || homes[0].bits != next_gen ||
                !PyValue_IsNull(homes[1]) || !PyValue_IsNull(homes[2]))
            {
                return delegation_error();
            }
            uintptr_t words = GET_MEMBER(uintptr_t, exec, d->code_exec.words);
            uintptr_t pc = words + sizeof(_PyIRWord) *
                (state == _Py_GEN_DELEGATION_RUNNING ? loop.send : loop.resume);
            uint16_t slot = state == _Py_GEN_DELEGATION_RUNNING ? loop.transfer : loop.resume_input;
            uint16_t phase = state == _Py_GEN_DELEGATION_RUNNING ? _PyIR_PHASE_CHILD_WAIT : _PyIR_PHASE_YIELD_DELEGATED;
            memcpy(member + d->interpreter_frame.instr_ptr, &pc, sizeof(pc));
            memcpy(member + d->interpreter_frame.return_slot, &slot, sizeof(slot));
            memcpy(member + d->interpreter_frame.phase_state, &phase, sizeof(phase));
            effective_state = state == _Py_GEN_DELEGATION_RUNNING ? FRAME_EXECUTING : FRAME_SUSPENDED_YIELD_FROM;
        }
        else {
            effective_state = GET_MEMBER(int8_t, gen, d->gen_object.gi_frame_state);
            uintptr_t pc = GET_MEMBER(uintptr_t, member, d->interpreter_frame.instr_ptr);
            uintptr_t words = GET_MEMBER(uintptr_t, exec, d->code_exec.words);
            uint32_t nwords = GET_MEMBER(uint32_t, exec, d->code_exec.nwords);
            uint16_t slot = GET_MEMBER(uint16_t, member, d->interpreter_frame.return_slot);
            int locals = GET_MEMBER(int, code, d->code_object.nlocalsplus);
            int stack = GET_MEMBER(int, code, d->code_object.stacksize);
            if ((state == _Py_GEN_DELEGATION_RUNNING && effective_state != FRAME_EXECUTING) ||
                (state == _Py_GEN_DELEGATION_SUSPENDED &&
                 effective_state != FRAME_SUSPENDED && effective_state != FRAME_SUSPENDED_YIELD_FROM) ||
                (slot != IR_NO_DST && slot >= locals + Py_MAX(stack, 1)) ||
                pc < words || (pc - words) % sizeof(_PyIRWord) != 0 ||
                (pc - words) / sizeof(_PyIRWord) >= nwords)
            {
                return delegation_error();
            }
        }
        if (member_addr == frame_addr) {
            memcpy(frame, member, SIZEOF_INTERP_FRAME);
            *frame_state = effective_state;
            found = 1;
        }
    }
    uint64_t final_sequence;
    if (read_fresh(unwinder, record_addr + d->gen_delegation.sequence,
                   sizeof(final_sequence), &final_sequence) < 0)
    {
        return -1;
    }
#undef RECORD
    if (!found || final_sequence != sequence) {
        return delegation_error();
    }
    return 0;
}

/* Fresh membership surrounds every raw generator frame read, including frames
 * first discovered in a copied stack chunk or a prefetch. A nonblocking read
 * makes only the existing racy-sample guarantee, with no record dereference. */
int
read_frame_snapshot(RemoteUnwinderObject *unwinder, uintptr_t address,
                    char *frame, int8_t *frame_state)
{
    char owner;
    uintptr_t before = 0, after = 0;
    *frame_state = FRAME_EXECUTING;
    if (read_frame_owner(unwinder, address, &owner) < 0) {
        return -1;
    }
    if (owner == FRAME_OWNED_BY_GENERATOR) {
        if (read_membership(unwinder, address, &before) < 0) {
            return -1;
        }
        if (before && !unwinder->threads_stopped) {
            return delegation_error();
        }
    }
    if (read_fresh(unwinder, address, SIZEOF_INTERP_FRAME, frame) < 0) {
        return -1;
    }
    char after_owner;
    if (read_frame_owner(unwinder, address, &after_owner) < 0) {
        return -1;
    }
    if (owner != after_owner ||
        GET_MEMBER(char, frame, unwinder->debug_offsets.interpreter_frame.owner) != owner)
    {
        return delegation_error();
    }
    if (owner != FRAME_OWNED_BY_GENERATOR) {
        return 0;
    }
    if (read_membership(unwinder, address, &after) < 0) {
        return -1;
    }
    if (before != after || (after && !unwinder->threads_stopped)) {
        return delegation_error();
    }
    if (after) {
        return resolve_delegation(unwinder, after, address, frame, frame_state);
    }
    size_t frame_offset = (size_t)unwinder->debug_offsets.gen_object.gi_iframe;
    size_t state_offset = (size_t)unwinder->debug_offsets.gen_object.gi_frame_state;
    if (read_fresh(unwinder, address - frame_offset + state_offset,
                   sizeof(*frame_state), frame_state) < 0 ||
        read_membership(unwinder, address, &after) < 0)
    {
        return -1;
    }
    if (after != 0) {
        return delegation_error();
    }
    return 0;
}

int
is_frame_valid(
    RemoteUnwinderObject *unwinder,
    uintptr_t frame_addr,
    uintptr_t code_object_addr
) {
    // A code pin is a direct object pointer. An address outside pointer
    // space can mean a popped frame now holds another frame's values.
    if (code_object_addr >= Py_PTR_LIMIT) {
        return 0;
    }

    void* frame = (void*)frame_addr;
    char owner = GET_MEMBER(char, frame, unwinder->debug_offsets.interpreter_frame.owner);
    if (owner == FRAME_OWNED_BY_INTERPRETER) {
        return FRAME_PARSE_INTERPRETER;  // C frame or sentinel base frame
    }

    if ((void*)code_object_addr == NULL) {
        return 0;  // Frame being cleared
    }
    if (owner != FRAME_OWNED_BY_GENERATOR && owner != FRAME_OWNED_BY_THREAD) {
        PyErr_Format(PyExc_RuntimeError, "Unhandled frame owner %d.\n", owner);
        set_exception_cause(unwinder, PyExc_RuntimeError, "Unhandled frame owner type in async frame");
        return -1;
    }
    return 1;
}

static int
parse_frame_buffer(
    RemoteUnwinderObject *unwinder,
    PyObject** result,
    const char *frame,
    uintptr_t remote_address,
    uintptr_t* address_of_code_object,
    uintptr_t* previous_frame
) {
    *address_of_code_object = 0;
    char owner;
    char resolved[SIZEOF_INTERP_FRAME];
    if (read_frame_owner(unwinder, remote_address, &owner) < 0) {
        return -1;
    }
    if (owner == FRAME_OWNED_BY_GENERATOR ||
        GET_MEMBER(char, frame, unwinder->debug_offsets.interpreter_frame.owner) == FRAME_OWNED_BY_GENERATOR)
    {
        int8_t state;
        if (read_frame_snapshot(unwinder, remote_address, resolved, &state) < 0) {
            return -1;
        }
        frame = resolved;
    }

    *previous_frame = GET_MEMBER(uintptr_t, frame, unwinder->debug_offsets.interpreter_frame.previous);
    uintptr_t code_object = GET_MEMBER(uintptr_t, frame, unwinder->debug_offsets.interpreter_frame.executable);
    int frame_valid = is_frame_valid(unwinder, (uintptr_t)frame, code_object);
    if (frame_valid != 1) {
        return frame_valid;
    }

    uintptr_t instruction_pointer = GET_MEMBER(uintptr_t, frame, unwinder->debug_offsets.interpreter_frame.instr_ptr);
    uintptr_t ir_words = GET_MEMBER(uintptr_t, frame, unwinder->debug_offsets.interpreter_frame.ir_words);

    *address_of_code_object = code_object;

    CodeObjectContext code_ctx = {
        .code_addr = code_object,
        .instruction_pointer = instruction_pointer,
        .ir_words = ir_words,
    };
    return parse_code_object(unwinder, result, &code_ctx);
}

int
parse_frame_object(
    RemoteUnwinderObject *unwinder,
    PyObject** result,
    uintptr_t address,
    uintptr_t* address_of_code_object,
    uintptr_t* previous_frame
) {
    char frame[SIZEOF_INTERP_FRAME];
    Py_ssize_t bytes_read = _Py_RemoteDebug_ReadRemoteMemory(
        &unwinder->handle,
        address,
        SIZEOF_INTERP_FRAME,
        frame
    );
    if (bytes_read < 0) {
        set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to read interpreter frame");
        return -1;
    }
    STATS_INC(unwinder, memory_reads);
    STATS_ADD(unwinder, memory_bytes_read, SIZEOF_INTERP_FRAME);

    return parse_frame_buffer(unwinder, result, frame, address, address_of_code_object, previous_frame);
}

int
parse_frame_from_chunks(
    RemoteUnwinderObject *unwinder,
    PyObject **result,
    uintptr_t address,
    uintptr_t *previous_frame,
    StackChunkList *chunks
) {
    void *frame_ptr = find_frame_in_chunks(chunks, address);
    if (!frame_ptr) {
        return FRAME_PARSE_NOT_IN_CHUNKS;
    }
    uintptr_t code_object;
    return parse_frame_buffer(unwinder, result, frame_ptr, address,
                              &code_object, previous_frame);
}

/* ============================================================================
 * FRAME CHAIN PROCESSING
 * ============================================================================ */

int
process_frame_chain(
    RemoteUnwinderObject *unwinder,
    FrameWalkContext *ctx)
{
    uintptr_t frame_addr = ctx->frame_addr;
    uintptr_t prev_frame_addr = 0;
    uintptr_t last_frame_addr = 0;
    size_t frame_count = 0;

    ctx->stopped_at_cached_frame = 0;
    ctx->last_frame_visited = 0;

    while ((void*)frame_addr != NULL) {
        int parse_result = 0;
        PyObject *frame = NULL;
        uintptr_t next_frame_addr = 0;
        last_frame_addr = frame_addr;

        if (++frame_count > MAX_FRAME_CHAIN_DEPTH) {
            PyErr_SetString(PyExc_RuntimeError, "Too many stack frames (possible infinite loop)");
            set_exception_cause(unwinder, PyExc_RuntimeError, "Frame chain iteration limit exceeded");
            return -1;
        }
        assert(frame_count <= MAX_FRAME_CHAIN_DEPTH);

        if (ctx->chunks && ctx->chunks->count > 0) {
            parse_result = parse_frame_from_chunks(
                unwinder, &frame, frame_addr, &next_frame_addr, ctx->chunks);
            if (parse_result == 0) {
                goto parsed_frame;
            }
            if (parse_result < 0) {
                return -1;
            }
        }
        {
            uintptr_t address_of_code_object = 0;
            if (ctx->prefetch.frame && ctx->prefetch.frame_addr == frame_addr) {
                parse_result = parse_frame_buffer(
                    unwinder, &frame, ctx->prefetch.frame, frame_addr,
                    &address_of_code_object, &next_frame_addr);
            }
            else {
                parse_result = parse_frame_object(
                    unwinder, &frame, frame_addr,
                    &address_of_code_object, &next_frame_addr);
            }
            if (parse_result < 0) {
                set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to parse frame object in chain");
                return -1;
            }
        }

parsed_frame:
        // Skip first frame if requested (used for cache miss continuation)
        if (ctx->skip_first_frame && frame_count == 1) {
            Py_XDECREF(frame);
            frame_addr = next_frame_addr;
            continue;
        }

        PyObject *extra_frame = NULL;
        if (unwinder->gc && frame_addr == ctx->gc_frame) {
            _Py_DECLARE_STR(gc, "<GC>");
            extra_frame = &_Py_STR(gc);
        }
        // A leading frame without Python code marks no transition between
        // Python frames: it is a frame being popped or C code the thread is
        // returning into.
        else if (unwinder->native &&
                 frame == NULL &&
                 parse_result == FRAME_PARSE_INTERPRETER &&
                 next_frame_addr &&
                 PyList_GET_SIZE(ctx->frame_info) > 0 &&
                 !(unwinder->gc && next_frame_addr == ctx->gc_frame))
        {
            _Py_DECLARE_STR(native, "<native>");
            extra_frame = &_Py_STR(native);
        }
        if (extra_frame) {
            PyObject *extra_frame_info = make_frame_info(
                unwinder, _Py_LATIN1_CHR('~'), Py_None, extra_frame, Py_None);
            if (extra_frame_info == NULL) {
                Py_XDECREF(frame);
                return -1;
            }
            if (PyList_AppendValue(ctx->frame_info, PyValue_FromObjectBorrow(extra_frame_info)) < 0) {
                Py_DECREF(extra_frame_info);
                Py_XDECREF(frame);
                set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append extra frame");
                return -1;
            }
            if (ctx->frame_addrs && ctx->num_addrs < ctx->max_addrs) {
                assert(ctx->num_addrs >= 0);
                ctx->frame_addrs[ctx->num_addrs++] = 0;
            }
            Py_DECREF(extra_frame_info);
        }
        if (frame) {
            if (prev_frame_addr && frame_addr != prev_frame_addr) {
                const char *f = "Broken frame chain: expected frame at 0x%lx, got 0x%lx";
                PyErr_Format(PyExc_RuntimeError, f, prev_frame_addr, frame_addr);
                Py_DECREF(frame);
                set_exception_cause(unwinder, PyExc_RuntimeError, "Frame chain consistency check failed");
                return -1;
            }

            if (PyList_AppendValue(ctx->frame_info, PyValue_FromObjectBorrow(frame)) < 0) {
                Py_DECREF(frame);
                set_exception_cause(unwinder, PyExc_RuntimeError, "Failed to append frame");
                return -1;
            }
            if (ctx->frame_addrs && ctx->num_addrs < ctx->max_addrs) {
                assert(ctx->num_addrs >= 0);
                ctx->frame_addrs[ctx->num_addrs++] = frame_addr;
            }
            Py_DECREF(frame);
        }

        if (ctx->last_profiled.frame != 0 && frame_addr == ctx->last_profiled.frame) {
            if (require_frame_cache_anchor(unwinder, ctx->thread_state_addr,
                                            ctx->last_profiled) < 0)
            {
                return -1;
            }
            ctx->stopped_at_cached_frame = 1;
            break;
        }

        prev_frame_addr = next_frame_addr;
        frame_addr = next_frame_addr;
    }

    if (!ctx->stopped_at_cached_frame && ctx->base_frame_addr != 0 && last_frame_addr != ctx->base_frame_addr) {
        PyErr_Format(PyExc_RuntimeError,
            "Incomplete sample: did not reach base frame (expected 0x%lx, got 0x%lx)",
            ctx->base_frame_addr, last_frame_addr);
        return -1;
    }

    ctx->last_frame_visited = last_frame_addr;

    return 0;
}

int
set_last_profiled_frame(RemoteUnwinderObject *unwinder, uintptr_t tstate_addr,
                        uintptr_t frame_addr)
{
    uintptr_t lpf_addr = tstate_addr +
        (uintptr_t)unwinder->debug_offsets.thread_state.last_profiled_frame;
    return _Py_RemoteDebug_WriteRemoteMemory(&unwinder->handle, lpf_addr,
                                             sizeof(uintptr_t), &frame_addr);
}

// Clear the profiler anchor frame for all threads in the target process.  The
// sequence is intentionally preserved: a zero frame disables cache lookup, and
// the next profiler-owned anchor should use the target's current generation.
int
clear_last_profiled_frames(RemoteUnwinderObject *unwinder)
{
    uintptr_t current_interp = unwinder->interpreter_addr;
    const size_t MAX_INTERPRETERS = 256;
    size_t interp_count = 0;

    while (current_interp != 0 && interp_count < MAX_INTERPRETERS) {
        interp_count++;
        // Get first thread in this interpreter
        uintptr_t tstate_addr;
        if (_Py_RemoteDebug_PagedReadRemoteMemory(
                &unwinder->handle,
                current_interp + unwinder->debug_offsets.interpreter_state.threads_head,
                sizeof(void*),
                &tstate_addr) < 0) {
            // Non-fatal: just skip clearing
            PyErr_Clear();
            return 0;
        }

        // Iterate all threads in this interpreter
        const size_t MAX_THREADS_PER_INTERP = 8192;
        size_t thread_count = 0;
        while (tstate_addr != 0 && thread_count < MAX_THREADS_PER_INTERP) {
            thread_count++;
            uintptr_t no_frame = 0;
            if (set_last_profiled_frame(unwinder, tstate_addr, no_frame) < 0) {
                PyErr_Clear();
            }

            // Move to next thread
            if (_Py_RemoteDebug_PagedReadRemoteMemory(
                    &unwinder->handle,
                    tstate_addr + unwinder->debug_offsets.thread_state.next,
                    sizeof(void*),
                    &tstate_addr) < 0) {
                PyErr_Clear();
                break;
            }
        }

        // Move to next interpreter
        if (_Py_RemoteDebug_PagedReadRemoteMemory(
                &unwinder->handle,
                current_interp + unwinder->debug_offsets.interpreter_state.next,
                sizeof(void*),
                &current_interp) < 0) {
            PyErr_Clear();
            break;
        }
    }

    return 0;
}

// Fast path: check if we have a full cache hit (parent stack unchanged)
// A "full hit" means current frame == last profiled frame, so we can reuse
// cached parent frames. We always read the current frame from memory to get
// updated line numbers (the line within a frame can change between samples).
// Returns: 1 if full hit (frame_info populated with current frame + cached parents),
//          0 if miss, -1 on error
static int
try_full_cache_hit(
    RemoteUnwinderObject *unwinder,
    const FrameWalkContext *ctx,
    uint64_t thread_id)
{
    if (!unwinder->frame_cache || ctx->last_profiled.frame == 0) {
        return 0;
    }
    if (ctx->frame_addr != ctx->last_profiled.frame) {
        return 0;
    }

    FrameCacheEntry *entry = frame_cache_find(unwinder, thread_id);
    if (!entry || !entry->frame_list) {
        return 0;
    }
    if (entry->thread_state_addr != ctx->thread_state_addr) {
        return 0;
    }

    if (entry->num_addrs == 0 || entry->addrs[0] != ctx->frame_addr) {
        return 0;
    }
    if (entry->last_profiled_frame_seq != ctx->last_profiled.seq) {
        return 0;
    }

    int memberships_valid = frame_cache_memberships_valid(unwinder, entry);
    if (memberships_valid <= 0) {
        return memberships_valid;
    }

    PyObject *current_frame = NULL;
    uintptr_t code_object_addr = 0;
    uintptr_t previous_frame = 0;
    int parse_result;
    if (ctx->prefetch.frame && ctx->prefetch.frame_addr == ctx->frame_addr) {
        parse_result = parse_frame_buffer(unwinder, &current_frame,
                                          ctx->prefetch.frame, ctx->frame_addr,
                                          &code_object_addr, &previous_frame);
    }
    else {
        parse_result = parse_frame_object(unwinder, &current_frame, ctx->frame_addr,
                                          &code_object_addr, &previous_frame);
    }
    if (parse_result < 0) {
        return -1;
    }
    if (!frame_cache_anchor_matches(unwinder, ctx->thread_state_addr,
                                    ctx->last_profiled)) {
        Py_XDECREF(current_frame);
        return 0;
    }

    memberships_valid = frame_cache_memberships_valid(unwinder, entry);
    if (memberships_valid <= 0) {
        Py_XDECREF(current_frame);
        return memberships_valid;
    }

    if (current_frame != NULL) {
        if (PyList_AppendValue(ctx->frame_info, PyValue_FromObjectBorrow(current_frame)) < 0) {
            Py_DECREF(current_frame);
            return -1;
        }
        Py_DECREF(current_frame);
        STATS_ADD(unwinder, frames_read_from_memory, 1);
    }

    Py_ssize_t cached_size = PyList_GET_SIZE(entry->frame_list);
    for (Py_ssize_t i = 1; i < cached_size; i++) {
        PyValue cached_frame = PyList_GetValue(entry->frame_list, i);
        if (PyValue_IsNull(cached_frame)) {
            return -1;
        }
        int rc = PyList_AppendValue(ctx->frame_info, cached_frame);
        PyValue_CLOSE(cached_frame);
        if (rc < 0) {
            return -1;
        }
    }
    STATS_ADD(unwinder, frames_read_from_cache, cached_size > 1 ? cached_size - 1 : 0);

    if (require_frame_cache_anchor(unwinder, ctx->thread_state_addr,
                                   ctx->last_profiled) < 0 ||
        frame_cache_memberships_valid(unwinder, entry) != 1)
    {
        if (PyErr_Occurred()) {
            return -1;
        }
        return delegation_error();
    }
    STATS_INC(unwinder, frame_cache_hits);
    return 1;
}

// High-level helper: collect frames with cache optimization
// Returns complete frame_info list, handling all cache logic internally
int
collect_frames_with_cache(
    RemoteUnwinderObject *unwinder,
    FrameWalkContext *ctx,
    uint64_t thread_id)
{
    if (ctx->last_profiled.frame != 0 &&
        require_frame_cache_anchor(unwinder, ctx->thread_state_addr,
                                   ctx->last_profiled) < 0)
    {
        return -1;
    }
    int full_hit = try_full_cache_hit(unwinder, ctx, thread_id);
    if (full_hit != 0) {
        return full_hit < 0 ? -1 : 0;
    }

    assert(ctx->chunks != NULL);

    // Cache misses copy stack chunks before walking. Frames found there are
    // parsed from a stable snapshot, which keeps moving stacks from seeding the
    // cache with an impossible parent chain.
    if (ctx->chunks->count == 0) {
        if (copy_stack_chunks(unwinder, ctx->thread_state_addr, ctx->chunks) < 0) {
            return -1;
        }
    }

    Py_ssize_t frames_before = PyList_GET_SIZE(ctx->frame_info);

    if (process_frame_chain(unwinder, ctx) < 0) {
        return -1;
    }

    STATS_ADD(unwinder, frames_read_from_memory, PyList_GET_SIZE(ctx->frame_info) - frames_before);

    if (ctx->stopped_at_cached_frame) {
        Py_ssize_t frames_before_cache = PyList_GET_SIZE(ctx->frame_info);
        int cache_result = frame_cache_lookup_and_extend(unwinder, thread_id,
                                                         ctx->thread_state_addr,
                                                         ctx->last_profiled,
                                                         ctx->frame_info, ctx->frame_addrs, &ctx->num_addrs,
                                                         ctx->max_addrs);
        if (cache_result < 0) {
            return -1;
        }
        if (cache_result == 0) {
            if (require_frame_cache_anchor(unwinder, ctx->thread_state_addr,
                                            ctx->last_profiled) < 0)
            {
                return -1;
            }
            STATS_INC(unwinder, frame_cache_misses);

            // Continue walking from last_profiled_frame, skipping it (already processed)
            Py_ssize_t frames_before_walk = PyList_GET_SIZE(ctx->frame_info);
            FrameWalkContext continue_ctx = {
                .frame_addr = ctx->last_profiled.frame,
                .base_frame_addr = ctx->base_frame_addr,
                .gc_frame = ctx->gc_frame,
                .chunks = ctx->chunks,
                .skip_first_frame = 1,
                .frame_info = ctx->frame_info,
                .frame_addrs = ctx->frame_addrs,
                .num_addrs = ctx->num_addrs,
                .max_addrs = ctx->max_addrs,
            };
            if (process_frame_chain(unwinder, &continue_ctx) < 0) {
                return -1;
            }
            ctx->num_addrs = continue_ctx.num_addrs;
            ctx->last_frame_visited = continue_ctx.last_frame_visited;
            STATS_ADD(unwinder, frames_read_from_memory, PyList_GET_SIZE(ctx->frame_info) - frames_before_walk);
        } else {
            // Partial cache hit - cached stack was validated as complete when stored,
            // so set last_frame_visited to base_frame_addr for validation in frame_cache_store
            ctx->last_frame_visited = ctx->base_frame_addr;
            STATS_INC(unwinder, frame_cache_partial_hits);
            STATS_ADD(unwinder, frames_read_from_cache, PyList_GET_SIZE(ctx->frame_info) - frames_before_cache);
        }
    } else {
        if (ctx->last_profiled.frame == 0) {
            STATS_INC(unwinder, frame_cache_misses);
        }
    }

    if (frame_cache_store(unwinder, thread_id, ctx->frame_info, ctx->frame_addrs,
                          ctx->num_addrs, ctx->thread_state_addr,
                          ctx->last_profiled.seq, ctx->base_frame_addr,
                          ctx->last_frame_visited) < 0) {
        return -1;
    }

    return 0;
}
