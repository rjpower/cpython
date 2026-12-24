/*
 * Process-wide JIT executable code and writable data allocation interface
 * backed by Python/jit/core/memory.c, and the canonical owner of the
 * _PY_JIT_SUPPORTED platform gate.
 *
 * No reserved page is ever simultaneously writable and executable (W^X), and
 * hot/cold code pools remain within rel32 reach of interpreter text. Target
 * reservation constants are supplied by Python/jit/backends/<arch>/.
 */

#ifndef Py_INTERNAL_JIT_MEMORY_H
#define Py_INTERNAL_JIT_MEMORY_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

/* Code memory of the baseline JIT.

   One reservation of address space per process, placed so that every point
   of it is within +-2 GiB of the text of the object that holds the
   interpreter (the executable, or libpython).  A PC-relative call from
   generated code then reaches every C function of that object.  The
   reservation is private anonymous memory, so a forked child inherits its
   own copy.

   A page is never writable and executable at the same time (W^X).  Blocks
   whose 16-byte-aligned size is at least one page are allocated as whole
   pages; smaller blocks are packed (16-byte aligned) into dedicated sub-page
   slab pages so small traces and trampolines do not burn a page each.  A
   page is only made writable while a block on it is being filled, unsealed
   (_PyJitMemory_Unseal()), or patched (_PyJitMemory_Patch()), under the GIL:
   a thread runs compiled code only while it holds the GIL, and one that
   released it in a call from compiled code takes it again before it returns
   there.  A slab page returns to the reservation once all of its blocks are
   freed.

   The JIT is supported on Linux x86-64 in the GIL build only. */

#if !defined(_PY_JIT_SUPPORTED) && (defined(__linux__) || defined(__APPLE__)) && \
    (defined(__x86_64__) || defined(__aarch64__)) && !defined(Py_GIL_DISABLED)
#  define _PY_JIT_SUPPORTED 1
#endif

#ifdef _PY_JIT_SUPPORTED

#include <stddef.h>
#include <stdint.h>

/* The final location of assembled code: `size` bytes at `start`. */
typedef struct {
    uint8_t *start;
    size_t size;
} _PyJitCode;

/* Executable page pool selector inside the 512 MiB JIT VA reservation.
   Hot and cold allocations never share a 4 KiB page: hot pages grow upward
   from the base of the reservation and cold pages grow downward from the top,
   so hot-code iTLB/L1i density is isolated from cold stubs and every hot<->cold
   jump stays within +-512 MiB (single rel32). */
typedef enum {
    _PyJIT_MEM_HOT = 0,
    _PyJIT_MEM_COLD = 1,
} _PyJitMemPool;

typedef struct {
    uintptr_t reservation;      // first byte of the reservation
    size_t reservation_size;
    uintptr_t text_low;         // the object whose C functions calls reach
    uintptr_t text_high;
    size_t pages_in_use;
    size_t bytes_in_use;        // sum of the sizes of the live blocks
    size_t hot_pages_in_use;
    size_t cold_pages_in_use;
    size_t hot_bytes_in_use;
    size_t cold_bytes_in_use;
    size_t page_size;
} _PyJitMemoryStats;

/* Make the reservation.  Idempotent.  Returns 0, or -1 if no address range
   within reach of the text could be reserved: the JIT is then unavailable,
   because generated code has no other way to call C. */
PyAPI_FUNC(int) _PyJitMemory_Init(void);

/* Allocate `size` bytes of read-write memory from `pool` (16-byte aligned;
   whole pages when the aligned size is at least one page) and set *code.
   Returns -1, with no exception set, if the reservation is exhausted or
   unavailable. */
PyAPI_FUNC(int) _PyJitMemory_Alloc(size_t size, _PyJitMemPool pool,
                                   _PyJitCode *code);

/* Make an allocated block read-execute.  Returns -1 if the system refuses. */
PyAPI_FUNC(int) _PyJitMemory_Seal(const _PyJitCode *code);

/* Make a sealed block read-write again, for a batch of writes that
   _PyJitMemory_Seal() ends.  The caller holds the GIL (see above).  Returns
   -1 if the system refuses. */
PyAPI_FUNC(int) _PyJitMemory_Unseal(const _PyJitCode *code);

/* Write n bytes at `at`, in a sealed block, and seal its pages again.  The
   caller holds the GIL (see above).  Returns -1 if the system refuses. */
PyAPI_FUNC(int) _PyJitMemory_Patch(uint8_t *at, const void *bytes, size_t n);

/* Return the pages of a block, sealed or not, to the reservation. */
PyAPI_FUNC(void) _PyJitMemory_Free(_PyJitCode *code);

/* Allocate/free permanently read-write data pages (e.g. trace loop counters)
 * that executing JIT code updates directly.  On MAP_JIT platforms these live
 * in normal anonymous RW mappings outside the hardware-W^X code region. */
PyAPI_FUNC(int) _PyJitMemory_AllocData(size_t size, _PyJitCode *data);
PyAPI_FUNC(void) _PyJitMemory_FreeData(_PyJitCode *data);

PyAPI_FUNC(void) _PyJitMemory_GetStats(_PyJitMemoryStats *stats);

/* Cumulative OS time (ns) spent in _PyJitMemory_Seal() (mprotect/madvise/icache),
   excluded from Method-JIT compile-cost accounting so kernel latency cannot
   poison spend-band or recompile thresholds. */
PyAPI_FUNC(uint64_t) _PyJitMemory_SealNs(void);

/* True when every byte of the JIT reservation is within rel32 call reach
   of `target` (e.g. a C symbol inside libpython or a nearby extension). */
PyAPI_FUNC(int) _PyJitMemory_InRel32Range(const void *target);

/* Target-supplied code reservation size, maximum PC-relative branch/call
   span, and whether the span constraint is mandatory (defined by the active
   backend in Python/jit/backends/<arch>/unwind.c). */
extern const size_t _PyJIT_CODE_RESERVATION_SIZE;
extern const uintptr_t _PyJIT_CODE_MAX_SPAN;
extern const int _PyJIT_CODE_SPAN_REQUIRED;

#endif  // _PY_JIT_SUPPORTED

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_JIT_MEMORY_H */
