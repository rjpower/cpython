/*
 * W^X executable code memory, 2 MiB THP chunk promotion, sub-page slab and
 * whole-page allocators, and RW data-page allocation for JIT units and
 * trace slots.
 *
 * Reserves a contiguous virtual range near interpreter text so rel32 calls
 * stay in range, partitions it into hot code, cold code, and permanently-RW
 * data bands, and delegates OS syscalls to core/platform.h.
 *
 * Published code pages stay RX except inside mutex-held patch scopes that
 * restore RX and flush icache before returning; platforms requiring separate
 * RW data pages (Apple Silicon MAP_JIT) allocate data outside the code
 * reservation via _PyJitOs_AllocDataPages().
 */

#include "Python.h"
#include "pycore_jit_memory.h"
#include "pycore_pymem.h"         // _PyMem_DefaultRaw*()
#include "platform.h"

#ifdef _PY_JIT_SUPPORTED

// Candidate addresses are tried at this stride away from the text.
#define SEARCH_STRIDE ((uintptr_t)4 << 20)

#define JIT_PROT_NONE _PyJIT_OS_PROT_NONE
#define JIT_PROT_RW   (_PyJIT_OS_PROT_READ | _PyJIT_OS_PROT_WRITE)
#define JIT_PROT_RX   (_PyJIT_OS_PROT_READ | _PyJIT_OS_PROT_EXEC)

// Transparent huge page granularity (2 MiB) and minimum live hot pages in a
// 2 MiB chunk (64 * 4 KiB = 256 KiB) before promoting it to a unified 2 MiB
// THP mapping.  Cold chunks stay on 4 KiB pages to avoid 2 MiB THP RSS bloat.
#define THP_CHUNK_SIZE ((size_t)2 << 20)
#define THP_MIN_PAGES 64
// Start cold code chunks near hot chunks (32 MiB away instead of 512 MiB) so
// hot+cold code share nearby page-table levels and each cold chunk promotes
// to 2 MiB THP.  Reserve the top chunks for permanently-RW cold data pages
// (e.g. _PyTrace_SlotAlloc) so they never run out of non-THP chunks.
#define COLD_CODE_START_CHUNK 16
#define RESERVED_DATA_CHUNKS 2

#define SUBPAGE_ALIGN 16
#define SLAB_INLINE_FREE 8
#define SLAB_NUM_BUCKETS 8
#define SLAB_BUCKET_SCAN_LIMIT 32
#define JIT_MEM_NPOOLS 2

enum {
    PAGE_FREE = 0,
    PAGE_WHOLE = 1,
    PAGE_SLAB = 2,
    PAGE_COLD_BIT = 4,
    PAGE_RX_BIT = 8,
    PAGE_DATA_BIT = 16,
};

static inline uint8_t
page_kind(uint8_t tag)
{
    return (uint8_t)(tag & ~(PAGE_COLD_BIT | PAGE_RX_BIT | PAGE_DATA_BIT));
}

static inline _PyJitMemPool
page_pool(uint8_t tag)
{
    return (tag & PAGE_COLD_BIT) ? _PyJIT_MEM_COLD : _PyJIT_MEM_HOT;
}

static inline uint8_t
make_page_tag(uint8_t kind, _PyJitMemPool pool, int is_data)
{
    return (uint8_t)(kind
                     | (pool == _PyJIT_MEM_COLD ? PAGE_COLD_BIT : 0)
                     | (is_data ? PAGE_DATA_BIT : 0));
}

typedef struct {
    uint16_t live_pages;          // allocated pages (SLAB + WHOLE) in this 2 MiB chunk
    uint16_t rw_pages;            // currently unsealed (RW) pages in this 2 MiB chunk
    uint16_t whole_pages;         // allocated PAGE_WHOLE pages in this chunk
    uint16_t slab_pages;          // allocated PAGE_SLAB pages in this chunk
    uint16_t hot_pages;           // allocated _PyJIT_MEM_HOT pages in this chunk
    uint16_t cold_pages;          // allocated _PyJIT_MEM_COLD pages in this chunk
    uint16_t data_pages;          // permanently-RW single-page cold data pages
    uint8_t is_thp;               // 1 if chunk is managed as a unified 2 MiB RW/RX region
    uint8_t thp_is_rx;            // when is_thp: 1 if PROT_READ|PROT_EXEC, 0 if RW
    uint8_t thp_advised;          // 1 if _PyJitOs_PromoteThp() succeeded (does not prove collapse)
} JitChunk;

typedef struct {
    uint32_t offset;
    uint32_t size;
} JitSlabFree;

typedef struct JitSlab {
    struct JitSlab *prev;
    struct JitSlab *next;
    uint8_t *page_start;
    size_t page_idx;
    uint32_t bump;                // tail free region is [bump, page_size)
    uint32_t max_free;            // largest contiguous free region in this slab
    uint32_t live_count;          // number of live allocations on this slab
    uint32_t rw_count;            // number of currently unsealed (RW) blocks
    uint16_t nfree;               // entries in free_list
    uint16_t capfree;             // capacity of free_list
    uint8_t bucket;               // current bucket index in memory.buckets[pool]
    uint8_t is_rx;                // 1 if OS page is currently PROT_READ|PROT_EXEC
    uint8_t pool;                 // _PyJIT_MEM_HOT or _PyJIT_MEM_COLD
    JitSlabFree *free_list;       // inline_free or heap-grown array
    JitSlabFree inline_free[SLAB_INLINE_FREE];
    uint64_t unsealed_bits[];     // 1 bit per SUBPAGE_ALIGN granule
} JitSlab;

static struct {
    PyMutex lock;
    int state;                    // 0 = not tried, 1 = ready, -1 = unavailable
    uint8_t *base;
    size_t page_size;
    size_t npages;
    uint8_t *used;                // one byte per page: PAGE_FREE/(WHOLE|SLAB)[|COLD][|RX]
    JitChunk *chunks;             // one entry per 2 MiB THP chunk, or NULL if disabled
    size_t pages_per_chunk;       // THP_CHUNK_SIZE / page_size, or 0 if THP disabled
    size_t nchunks;               // _PyJIT_CODE_RESERVATION_SIZE / THP_CHUNK_SIZE
    size_t cold_code_start;       // starting page index for cold code band
    size_t next_hot;              // upward search cursor for hot code pages [0, npages]
    size_t next_cold;             // upward search cursor for cold code pages [0, npages]
    size_t next_cold_data;        // downward exclusive cursor for cold data pages [0, npages]
    uintptr_t text_low;
    uintptr_t text_high;
    size_t hot_pages_in_use;
    size_t cold_pages_in_use;
    size_t hot_bytes_in_use;
    size_t cold_bytes_in_use;
    uint64_t seal_os_ns;          // cumulative OS seal/mprotect/madvise time
    JitSlab **slab_table;         // open-addressed hash table keyed by page_idx
    size_t slab_table_cap;        // power of 2, or 0
    size_t nslabs;
    JitSlab *buckets[JIT_MEM_NPOOLS][SLAB_NUM_BUCKETS];
} memory;

static int
range_within_span(uintptr_t base, size_t res_size,
                  uintptr_t low, uintptr_t high, uintptr_t max_span)
{
    if (base > UINTPTR_MAX - res_size) {
        return 0;
    }
    uintptr_t end = base + res_size;
    uintptr_t lo = base < low ? base : low;
    uintptr_t hi = end > high ? end : high;
    return (hi - lo) < max_span;
}

/* Reserve address space near interpreter text (above first, then below).
   When _PyJIT_CODE_SPAN_REQUIRED is non-zero, the whole reservation and text
   must lie within _PyJIT_CODE_MAX_SPAN; otherwise near placement is preferred
   and any valid OS mapping (e.g. Darwin arm64 MAP_JIT) is accepted. */
static uint8_t *
reserve_near(uintptr_t low, uintptr_t high)
{
    size_t res_size = _PyJIT_CODE_RESERVATION_SIZE;
    uintptr_t max_span = _PyJIT_CODE_MAX_SPAN;
    uintptr_t above = (high + SEARCH_STRIDE - 1) & ~(SEARCH_STRIDE - 1);
    for (uintptr_t a = above; a + res_size - low < max_span;
         a += SEARCH_STRIDE)
    {
        void *p = _PyJitOs_ReserveRange((void *)a, res_size, 1);
        if (p != NULL) {
            if (range_within_span((uintptr_t)p, res_size, low, high, max_span)) {
                return (uint8_t *)p;
            }
            if ((uintptr_t)p != a) {
                /* OS ignored hint (e.g. Darwin arm64 MAP_JIT): retrying with
                   another hint cannot move the reservation closer. */
                if (!_PyJIT_CODE_SPAN_REQUIRED) {
                    return (uint8_t *)p;
                }
                _PyJitOs_UnmapRange(p, res_size);
                return NULL;
            }
            _PyJitOs_UnmapRange(p, res_size);
        }
    }
    uintptr_t low_aligned = low & ~(SEARCH_STRIDE - 1);
    if (low_aligned >= res_size + SEARCH_STRIDE) {
        uintptr_t below = low_aligned - res_size;
        for (uintptr_t a = below; a >= SEARCH_STRIDE && high - a < max_span;
             a -= SEARCH_STRIDE)
        {
            void *p = _PyJitOs_ReserveRange((void *)a, res_size, 1);
            if (p != NULL) {
                if (range_within_span((uintptr_t)p, res_size, low, high, max_span)) {
                    return (uint8_t *)p;
                }
                if ((uintptr_t)p != a) {
                    if (!_PyJIT_CODE_SPAN_REQUIRED) {
                        return (uint8_t *)p;
                    }
                    _PyJitOs_UnmapRange(p, res_size);
                    return NULL;
                }
                _PyJitOs_UnmapRange(p, res_size);
            }
        }
    }
    if (!_PyJIT_CODE_SPAN_REQUIRED) {
        void *p = _PyJitOs_ReserveRange(NULL, res_size, 1);
        if (p != NULL) {
            return (uint8_t *)p;
        }
    }
    return NULL;
}

static int
init_locked(void)
{
    if (memory.state != 0) {
        return memory.state;
    }
    memory.state = -1;
    uintptr_t text_low = 0, text_high = 0;
    if (_PyJitOs_FindTextRange(&text_low, &text_high) < 0) {
        return -1;
    }
    size_t page_size = _PyJitOs_PageSize();
    if (page_size == 0 || (page_size & (SUBPAGE_ALIGN - 1)) != 0) {
        return -1;
    }
    size_t res_size = _PyJIT_CODE_RESERVATION_SIZE;
    uint8_t *base = reserve_near(text_low, text_high);
    if (base == NULL) {
        return -1;
    }
    size_t npages = res_size / page_size;
    uint8_t *used = _PyMem_DefaultRawCalloc(npages, 1);
    if (used == NULL) {
        _PyJitOs_UnmapRange(base, res_size);
        return -1;
    }
    size_t pages_per_chunk = 0;
    size_t nchunks = 0;
    JitChunk *chunks = NULL;
    if (_PyJitOs_SupportsThp() &&
        page_size < THP_CHUNK_SIZE &&
        (THP_CHUNK_SIZE % page_size) == 0 &&
        ((uintptr_t)base & (THP_CHUNK_SIZE - 1)) == 0 &&
        (res_size % THP_CHUNK_SIZE) == 0)
    {
        pages_per_chunk = THP_CHUNK_SIZE / page_size;
        nchunks = res_size / THP_CHUNK_SIZE;
        chunks = _PyMem_DefaultRawCalloc(nchunks, sizeof(JitChunk));
        if (chunks == NULL) {
            _PyMem_DefaultRawFree(used);
            _PyJitOs_UnmapRange(base, res_size);
            return -1;
        }
    }
    size_t cold_code_start = npages / 2;
    if (chunks != NULL && nchunks > COLD_CODE_START_CHUNK + RESERVED_DATA_CHUNKS) {
        cold_code_start = COLD_CODE_START_CHUNK * pages_per_chunk;
    }
    memory.base = base;
    memory.page_size = page_size;
    memory.npages = npages;
    memory.used = used;
    memory.chunks = chunks;
    memory.pages_per_chunk = pages_per_chunk;
    memory.nchunks = nchunks;
    memory.cold_code_start = cold_code_start;
    memory.next_hot = 0;
    memory.next_cold = cold_code_start;
    memory.next_cold_data = npages;
    memory.text_low = text_low;
    memory.text_high = text_high;
    memory.state = 1;
    return 1;
}

int
_PyJitMemory_Init(void)
{
    PyMutex_Lock(&memory.lock);
    int state = init_locked();
    PyMutex_Unlock(&memory.lock);
    return state > 0 ? 0 : -1;
}

/* 2 MiB transparent huge page (THP) chunk helpers. */

static inline size_t
chunk_index(size_t page_idx)
{
    assert(memory.pages_per_chunk > 0);
    return page_idx / memory.pages_per_chunk;
}

static inline uint8_t *
chunk_base_ptr(size_t c)
{
    assert(c < memory.nchunks);
    return memory.base + c * THP_CHUNK_SIZE;
}

/* Restore per-page 4 KiB protections in non-THP chunk c after a failed
   whole-chunk mprotect().  On Linux, mprotect() is non-atomic across
   heterogeneous VMAs: a failed 2 MiB RW transition can leave leading live
   RX pages non-executable.  Revert PAGE_FREE runs to PROT_NONE first (to
   release VmData) and then restore every contiguous live run to RX,
   failing closed if RX restoration cannot complete. */
static void
chunk_restore_4k_protections(size_t c)
{
    size_t page_size = memory.page_size;
    size_t p_start = c * memory.pages_per_chunk;
    size_t p_end = p_start + memory.pages_per_chunk;
    assert(!memory.chunks[c].is_thp && memory.chunks[c].rw_pages == 0);

    size_t p = p_start;
    while (p < p_end) {
        if (memory.used[p] != PAGE_FREE) {
            p++;
            continue;
        }
        size_t run_start = p;
        while (p < p_end && memory.used[p] == PAGE_FREE) {
            p++;
        }
        (void)_PyJitOs_Protect(memory.base + run_start * page_size,
                               (p - run_start) * page_size, JIT_PROT_NONE);
    }

    p = p_start;
    while (p < p_end) {
        if (memory.used[p] == PAGE_FREE) {
            p++;
            continue;
        }
        size_t run_start = p;
        while (p < p_end && memory.used[p] != PAGE_FREE) {
            p++;
        }
        if (_PyJitOs_Protect(memory.base + run_start * page_size,
                             (p - run_start) * page_size, JIT_PROT_RX) < 0)
        {
            PyMutex_Unlock(&memory.lock);
            Py_FatalError("jit memory: failed to restore RX permissions after failed THP promotion");
        }
    }
}

/* Re-back an already-faulted hot-code 2 MiB chunk as a genuine 2 MiB THP by
   saving its live RX pages, discarding the 4 KiB PTEs, advising MADV_HUGEPAGE
   before first write, restoring the live pages (faulting a 2 MiB THP on the
   first write), and sealing the unified 2 MiB chunk back to RX.  Runs under
   memory.lock and the GIL (no other thread can execute JIT code).
   Returns 1 if promoted, 0 on OOM fallback, or -1 if RW protection failed. */
static int
chunk_reback_as_thp(size_t c, JitChunk *chunk)
{
    size_t page_size = memory.page_size;
    size_t ppc = memory.pages_per_chunk;
    size_t p_start = c * ppc;
    size_t p_end = p_start + ppc;
    uint8_t *base = chunk_base_ptr(c);
    size_t nlive = chunk->live_pages;
    uint8_t *backup = _PyMem_DefaultRawMalloc(nlive * page_size);
    if (backup == NULL) {
        return 0;
    }
    size_t copied = 0;
    for (size_t p = p_start; p < p_end; p++) {
        if (memory.used[p] != PAGE_FREE) {
            memcpy(backup + copied * page_size,
                   memory.base + p * page_size, page_size);
            copied++;
        }
    }
    assert(copied == nlive);
    if (_PyJitOs_Protect(base, THP_CHUNK_SIZE, JIT_PROT_RW) < 0) {
        _PyMem_DefaultRawFree(backup);
        chunk_restore_4k_protections(c);
        return -1;
    }
    int discarded = (_PyJitOs_DiscardPages(base, THP_CHUNK_SIZE) == 0);
    int advised = (_PyJitOs_PromoteThp(base, THP_CHUNK_SIZE) == 0) ? 1 : 0;
    /* Always restore every live page from backup, even if DiscardPages failed:
       Linux madvise(MADV_DONTNEED) is non-atomic across VMAs and zeroes leading
       unlocked pages before failing with EINVAL on a locked tail page. */
    _PyJitOs_CodeWriteBegin();
    size_t restored = 0;
    for (size_t p = p_start; p < p_end; p++) {
        if (memory.used[p] != PAGE_FREE) {
            memcpy(memory.base + p * page_size,
                   backup + restored * page_size, page_size);
            restored++;
        }
    }
    assert(restored == copied);
    _PyJitOs_FlushIcache(base, THP_CHUNK_SIZE);
    _PyJitOs_CodeWriteEnd();
    _PyMem_DefaultRawFree(backup);
    if (_PyJitOs_Protect(base, THP_CHUNK_SIZE, JIT_PROT_RX) < 0) {
        PyMutex_Unlock(&memory.lock);
        Py_FatalError(discarded
                      ? "jit memory: failed to restore RX permissions after THP promotion"
                      : "jit memory: failed to restore RX permissions after THP fallback");
    }
    chunk->thp_advised = (uint8_t)advised;
    chunk->is_thp = 1;
    chunk->thp_is_rx = 1;
    return 1;
}

/* Pre-advise a completely empty 2 MiB hot chunk as RW + MADV_HUGEPAGE before
   its first page fault once the process already holds >= THP_MIN_PAGES live
   hot pages, so subsequent hot chunks fault directly into a 2 MiB THP with
   zero copy overhead while tiny processes stay on 4 KiB pages. */
static void
chunk_try_preadvise_hot(size_t c)
{
    if (memory.chunks == NULL || memory.hot_pages_in_use < THP_MIN_PAGES) {
        return;
    }
    size_t code_limit = memory.nchunks > RESERVED_DATA_CHUNKS
        ? memory.nchunks - RESERVED_DATA_CHUNKS : memory.nchunks;
    if (c >= code_limit) {
        return;
    }
    JitChunk *chunk = &memory.chunks[c];
    if (chunk->is_thp || chunk->live_pages != 0 ||
        chunk->cold_pages != 0 || chunk->data_pages != 0)
    {
        return;
    }
    uint8_t *base = chunk_base_ptr(c);
    if (_PyJitOs_Protect(base, THP_CHUNK_SIZE, JIT_PROT_RW) == 0) {
        chunk->thp_advised = (_PyJitOs_PromoteThp(base, THP_CHUNK_SIZE) == 0) ? 1 : 0;
        chunk->is_thp = 1;
        chunk->thp_is_rx = 0;
    }
    else {
        (void)_PyJitOs_Protect(base, THP_CHUNK_SIZE, JIT_PROT_NONE);
    }
}

/* Promote a hot-code-only 2 MiB chunk to a unified RX THP mapping once it
   holds at least THP_MIN_PAGES (256 KiB) live hot pages and has zero
   currently-writable, cold, or permanently-RW data pages.  Keeping cold chunks
   and tiny (<256 KiB) workloads on 4 KiB pages avoids 2 MiB THP RSS waste
   while large hot code working sets get immediate 2 MiB iTLB backing. */
static void
chunk_try_promote(size_t c)
{
    if (memory.chunks == NULL) {
        return;
    }
    JitChunk *chunk = &memory.chunks[c];
    if (chunk->is_thp || chunk->rw_pages != 0 || chunk->data_pages != 0 ||
        chunk->cold_pages != 0 || chunk->hot_pages < THP_MIN_PAGES)
    {
        return;
    }
    if (chunk_reback_as_thp(c, chunk) != 0) {
        return;
    }
    uint8_t *base = chunk_base_ptr(c);
    if (_PyJitOs_Protect(base, THP_CHUNK_SIZE, JIT_PROT_RX) == 0) {
        chunk->thp_advised = (_PyJitOs_PromoteThp(base, THP_CHUNK_SIZE) == 0) ? 1 : 0;
        chunk->is_thp = 1;
        chunk->thp_is_rx = 1;
    }
    else {
        chunk_restore_4k_protections(c);
    }
}

static int
chunk_ensure_rw(size_t c)
{
    JitChunk *chunk = &memory.chunks[c];
    assert(chunk->is_thp);
    if (!chunk->thp_is_rx) {
        return 0;
    }
    if (_PyJitOs_Protect(chunk_base_ptr(c), THP_CHUNK_SIZE, JIT_PROT_RW) < 0) {
        /* Non-atomic mprotect across split VMAs (e.g. partial mlock) could
           leave a leading sub-VMA RW; restore RX before returning failure. */
        if (_PyJitOs_Protect(chunk_base_ptr(c), THP_CHUNK_SIZE, JIT_PROT_RX) < 0) {
            PyMutex_Unlock(&memory.lock);
            Py_FatalError("jit memory: failed to restore RX permissions after failed THP RW transition");
        }
        return -1;
    }
    chunk->thp_is_rx = 0;
    return 0;
}

static int
chunk_ensure_rx(size_t c)
{
    JitChunk *chunk = &memory.chunks[c];
    assert(chunk->is_thp);
    if (chunk->thp_is_rx) {
        return 0;
    }
    if (_PyJitOs_Protect(chunk_base_ptr(c), THP_CHUNK_SIZE, JIT_PROT_RX) < 0) {
        return -1;
    }
    chunk->thp_is_rx = 1;
    return 0;
}

typedef enum {
    CHUNK_FILTER_ANY = 0,
    CHUNK_FILTER_HOT_ONLY = 1,         // non-reserved, no cold/data pages
    CHUNK_FILTER_COLD_CODE_ONLY = 2,   // non-reserved, no hot/data pages
    CHUNK_FILTER_CODE_NO_DATA_RES = 3, // non-reserved, no data pages
    CHUNK_FILTER_CODE_NO_DATA = 4,     // any chunk with no data pages
    CHUNK_FILTER_DATA_CLEAN = 5,       // no slab/hot pages and not THP
    CHUNK_FILTER_DATA_NO_THP = 6,      // hard safety floor: never enter is_thp
} ChunkFilter;

static int
chunk_page_allowed(size_t page_idx, ChunkFilter filter)
{
    if (filter == CHUNK_FILTER_ANY || memory.chunks == NULL) {
        return 1;
    }
    size_t c = chunk_index(page_idx);
    const JitChunk *chunk = &memory.chunks[c];
    size_t code_limit = memory.nchunks > RESERVED_DATA_CHUNKS
        ? memory.nchunks - RESERVED_DATA_CHUNKS : memory.nchunks;
    switch (filter) {
    case CHUNK_FILTER_HOT_ONLY:
        return c < code_limit && chunk->cold_pages == 0 && chunk->data_pages == 0;
    case CHUNK_FILTER_COLD_CODE_ONLY:
        return c < code_limit && chunk->hot_pages == 0 && chunk->data_pages == 0;
    case CHUNK_FILTER_CODE_NO_DATA_RES:
        return c < code_limit && chunk->data_pages == 0;
    case CHUNK_FILTER_CODE_NO_DATA:
        return chunk->data_pages == 0;
    case CHUNK_FILTER_DATA_CLEAN:
        return chunk->slab_pages == 0 && chunk->hot_pages == 0 && !chunk->is_thp;
    case CHUNK_FILTER_DATA_NO_THP:
        return !chunk->is_thp && chunk->slab_pages == 0 &&
               chunk->hot_pages == 0 && chunk->cold_pages == chunk->data_pages;
    case CHUNK_FILTER_ANY:
        return 1;
    }
    Py_UNREACHABLE();
}

/* Search upward (downward == 0) or downward (downward == 1) from start_cursor
   wrapping once for a contiguous run of `count` free pages allowed by `filter`.
   Returns npages if none is available. */
static size_t
find_run_with_filter(size_t count, int downward, size_t start_cursor,
                     ChunkFilter filter)
{
    size_t npages = memory.npages;
    if (count == 0 || count > npages) {
        return npages;
    }
    if (!downward) {
        size_t start = start_cursor <= npages ? start_cursor : 0;
        for (int pass = 0; pass < 2; pass++) {
            size_t end = pass == 0 ? npages : Py_MIN(start + count, npages);
            size_t i = pass == 0 ? start : 0;
            size_t run = 0;
            for (; i < end; i++) {
                if (memory.used[i] || !chunk_page_allowed(i, filter)) {
                    run = 0;
                }
                else {
                    run++;
                    if (run == count) {
                        return i + 1 - count;
                    }
                }
            }
        }
        return npages;
    }
    size_t start = start_cursor <= npages ? start_cursor : npages;
    for (int pass = 0; pass < 2; pass++) {
        size_t hi = pass == 0 ? start : npages;
        size_t floor = pass == 0 ? 0 : (start >= count ? start - count : 0);
        size_t run = 0;
        for (size_t i = hi; i > floor; i--) {
            size_t p = i - 1;
            if (memory.used[p] || !chunk_page_allowed(p, filter)) {
                run = 0;
            }
            else {
                run++;
                if (run == count) {
                    return p;
                }
            }
        }
    }
    return npages;
}

static size_t
find_run(size_t count, _PyJitMemPool pool, int is_data)
{
    if (is_data) {
        /* Permanently-RW single-page cold data (e.g. _PyTrace_SlotAlloc) grows
           downward from the reserved top chunks and must NEVER enter an active
           2 MiB THP chunk, or whole_range_make_rw() would strip PROT_EXEC from
           live RX code in that chunk. */
        size_t first = find_run_with_filter(count, 1, memory.next_cold_data,
                                            CHUNK_FILTER_DATA_CLEAN);
        if (first < memory.npages) {
            return first;
        }
        return find_run_with_filter(count, 1, memory.next_cold_data,
                                    CHUNK_FILTER_DATA_NO_THP);
    }
    size_t cursor = (pool == _PyJIT_MEM_HOT) ? memory.next_hot : memory.next_cold;
    ChunkFilter primary = (pool == _PyJIT_MEM_HOT)
        ? CHUNK_FILTER_HOT_ONLY
        : CHUNK_FILTER_COLD_CODE_ONLY;
    size_t first = find_run_with_filter(count, 0, cursor, primary);
    if (first < memory.npages) {
        return first;
    }
    first = find_run_with_filter(count, 0, cursor, CHUNK_FILTER_CODE_NO_DATA_RES);
    if (first < memory.npages) {
        return first;
    }
    first = find_run_with_filter(count, 0, cursor, CHUNK_FILTER_CODE_NO_DATA);
    if (first < memory.npages) {
        return first;
    }
    return find_run_with_filter(count, 0, cursor, CHUNK_FILTER_ANY);
}

static size_t
slab_bitmap_words(void)
{
    size_t nslots = memory.page_size / SUBPAGE_ALIGN;
    return (nslots + 63) / 64;
}

static int
slab_bit_get(const JitSlab *slab, size_t slot)
{
    return (int)((slab->unsealed_bits[slot >> 6] >> (slot & 63)) & 1u);
}

static void
slab_bit_set(JitSlab *slab, size_t slot)
{
    slab->unsealed_bits[slot >> 6] |= (uint64_t)1 << (slot & 63);
}

static void
slab_bit_clear(JitSlab *slab, size_t slot)
{
    slab->unsealed_bits[slot >> 6] &= ~((uint64_t)1 << (slot & 63));
}

/* Bucket index for a free-region size:
   0: 0 (full; never searched), 1: 16..63, 2: 64..127, 3: 128..255,
   4: 256..511, 5: 512..1023, 6: 1024..2047, 7: >= 2048. */
static uint8_t
slab_bucket_for(size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (n < 64) {
        return 1;
    }
    if (n < 128) {
        return 2;
    }
    if (n < 256) {
        return 3;
    }
    if (n < 512) {
        return 4;
    }
    if (n < 1024) {
        return 5;
    }
    if (n < 2048) {
        return 6;
    }
    return 7;
}

static void
slab_bucket_link(JitSlab *slab, uint8_t b)
{
    uint8_t p = slab->pool;
    slab->bucket = b;
    slab->prev = NULL;
    slab->next = memory.buckets[p][b];
    if (memory.buckets[p][b] != NULL) {
        memory.buckets[p][b]->prev = slab;
    }
    memory.buckets[p][b] = slab;
}

static void
slab_bucket_unlink(JitSlab *slab)
{
    uint8_t p = slab->pool;
    if (slab->prev != NULL) {
        slab->prev->next = slab->next;
    }
    else {
        memory.buckets[p][slab->bucket] = slab->next;
    }
    if (slab->next != NULL) {
        slab->next->prev = slab->prev;
    }
    slab->prev = NULL;
    slab->next = NULL;
}

static void
slab_rebin(JitSlab *slab)
{
    uint8_t b = slab_bucket_for(slab->max_free);
    if (b != slab->bucket) {
        slab_bucket_unlink(slab);
        slab_bucket_link(slab, b);
    }
}

static size_t
slab_hash(size_t page_idx, size_t mask)
{
    size_t h = page_idx;
    h ^= h >> 16;
    h *= 0x45d9f3bu;
    h ^= h >> 16;
    return h & mask;
}

static int
slab_table_ensure_capacity(void)
{
    if (memory.slab_table_cap != 0 &&
        (memory.nslabs + 1) * 10 <= memory.slab_table_cap * 7)
    {
        return 0;
    }
    size_t new_cap = memory.slab_table_cap == 0 ? 64 : memory.slab_table_cap * 2;
    JitSlab **new_table = _PyMem_DefaultRawCalloc(new_cap, sizeof(JitSlab *));
    if (new_table == NULL) {
        return -1;
    }
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < memory.slab_table_cap; i++) {
        JitSlab *s = memory.slab_table[i];
        if (s != NULL) {
            size_t idx = slab_hash(s->page_idx, mask);
            while (new_table[idx] != NULL) {
                idx = (idx + 1) & mask;
            }
            new_table[idx] = s;
        }
    }
    _PyMem_DefaultRawFree(memory.slab_table);
    memory.slab_table = new_table;
    memory.slab_table_cap = new_cap;
    return 0;
}

static void
slab_table_insert(JitSlab *slab)
{
    assert(memory.slab_table_cap > 0);
    size_t mask = memory.slab_table_cap - 1;
    size_t idx = slab_hash(slab->page_idx, mask);
    while (memory.slab_table[idx] != NULL) {
        assert(memory.slab_table[idx]->page_idx != slab->page_idx);
        idx = (idx + 1) & mask;
    }
    memory.slab_table[idx] = slab;
    memory.nslabs++;
}

static JitSlab *
slab_table_find(size_t page_idx)
{
    if (memory.slab_table_cap == 0) {
        return NULL;
    }
    size_t mask = memory.slab_table_cap - 1;
    size_t idx = slab_hash(page_idx, mask);
    for (;;) {
        JitSlab *s = memory.slab_table[idx];
        if (s == NULL || s->page_idx == page_idx) {
            return s;
        }
        idx = (idx + 1) & mask;
    }
}

static void
slab_table_remove(size_t page_idx)
{
    size_t mask = memory.slab_table_cap - 1;
    size_t idx = slab_hash(page_idx, mask);
    while (memory.slab_table[idx] != NULL) {
        if (memory.slab_table[idx]->page_idx == page_idx) {
            size_t hole = idx;
            size_t next = (hole + 1) & mask;
            while (memory.slab_table[next] != NULL) {
                size_t ideal = slab_hash(memory.slab_table[next]->page_idx, mask);
                if (((hole - ideal) & mask) < ((next - ideal) & mask)) {
                    memory.slab_table[hole] = memory.slab_table[next];
                    hole = next;
                }
                next = (next + 1) & mask;
            }
            memory.slab_table[hole] = NULL;
            memory.nslabs--;
            return;
        }
        idx = (idx + 1) & mask;
    }
    assert(0 && "slab_table_remove: page not found");
}

static void
slab_recompute_max_free(JitSlab *slab)
{
    uint32_t m = (uint32_t)(memory.page_size - slab->bump);
    for (uint16_t i = 0; i < slab->nfree; i++) {
        if (slab->free_list[i].size > m) {
            m = slab->free_list[i].size;
        }
    }
    slab->max_free = m;
}

static void
slab_destroy(JitSlab *slab)
{
    if (slab->free_list != slab->inline_free) {
        _PyMem_DefaultRawFree(slab->free_list);
    }
    _PyMem_DefaultRawFree(slab);
}

static JitSlab *
slab_create_locked(_PyJitMemPool pool)
{
    if (slab_table_ensure_capacity() < 0) {
        return NULL;
    }
    size_t first = find_run(1, pool, 0);
    if (first >= memory.npages) {
        return NULL;
    }
    size_t alloc_size = sizeof(JitSlab) + slab_bitmap_words() * sizeof(uint64_t);
    JitSlab *slab = _PyMem_DefaultRawCalloc(1, alloc_size);
    if (slab == NULL) {
        return NULL;
    }
    uint8_t *page_start = memory.base + first * memory.page_size;
    JitChunk *chunk = memory.chunks != NULL ? &memory.chunks[chunk_index(first)] : NULL;
    if (chunk != NULL && !chunk->is_thp && pool == _PyJIT_MEM_HOT) {
        chunk_try_preadvise_hot(chunk_index(first));
    }
    if (chunk != NULL && chunk->is_thp) {
        if (chunk_ensure_rw(chunk_index(first)) < 0) {
            _PyMem_DefaultRawFree(slab);
            return NULL;
        }
    }
    else {
        if (_PyJitOs_Protect(page_start, memory.page_size, JIT_PROT_RW) < 0) {
            _PyMem_DefaultRawFree(slab);
            return NULL;
        }
    }
    memory.used[first] = make_page_tag(PAGE_SLAB, pool, 0);
    if (chunk != NULL) {
        chunk->live_pages++;
        chunk->slab_pages++;
        chunk->rw_pages++;
        if (pool == _PyJIT_MEM_HOT) {
            chunk->hot_pages++;
        }
        else {
            chunk->cold_pages++;
        }
    }
    if (pool == _PyJIT_MEM_HOT) {
        memory.next_hot = first + 1;
        memory.hot_pages_in_use += 1;
    }
    else {
        memory.next_cold = first + 1;
        memory.cold_pages_in_use += 1;
    }

    slab->page_start = page_start;
    slab->page_idx = first;
    slab->bump = 0;
    slab->max_free = (uint32_t)memory.page_size;
    slab->capfree = SLAB_INLINE_FREE;
    slab->free_list = slab->inline_free;
    slab->is_rx = 0;
    slab->pool = (uint8_t)pool;

    slab_table_insert(slab);
    slab_bucket_link(slab, slab_bucket_for(slab->max_free));
    return slab;
}

static JitSlab *
slab_find_with_space(size_t aligned, _PyJitMemPool pool)
{
    uint8_t min_b = slab_bucket_for(aligned);
    size_t scanned = 0;
    for (JitSlab *s = memory.buckets[pool][min_b];
         s != NULL && scanned < SLAB_BUCKET_SCAN_LIMIT;
         s = s->next, scanned++)
    {
        if (s->max_free >= aligned) {
            return s;
        }
    }
    for (uint8_t b = min_b + 1; b < SLAB_NUM_BUCKETS; b++) {
        if (memory.buckets[pool][b] != NULL) {
            assert(memory.buckets[pool][b]->max_free >= aligned);
            return memory.buckets[pool][b];
        }
    }
    return NULL;
}

static uint32_t
slab_take_space(JitSlab *slab, uint32_t aligned)
{
    int best = -1;
    uint32_t best_size = UINT32_MAX;
    for (uint16_t i = 0; i < slab->nfree; i++) {
        uint32_t fsize = slab->free_list[i].size;
        if (fsize >= aligned && fsize < best_size) {
            best = (int)i;
            best_size = fsize;
            if (fsize == aligned) {
                break;
            }
        }
    }
    uint32_t offset;
    if (best >= 0) {
        offset = slab->free_list[best].offset;
        if (slab->free_list[best].size == aligned) {
            if ((uint16_t)(best + 1) < slab->nfree) {
                memmove(&slab->free_list[best], &slab->free_list[best + 1],
                        (slab->nfree - (uint16_t)best - 1) * sizeof(JitSlabFree));
            }
            slab->nfree--;
        }
        else {
            slab->free_list[best].offset += aligned;
            slab->free_list[best].size -= aligned;
        }
    }
    else {
        assert(memory.page_size - slab->bump >= aligned);
        offset = slab->bump;
        slab->bump += aligned;
    }
    slab_recompute_max_free(slab);
    return offset;
}

static void
slab_free_space(JitSlab *slab, uint32_t offset, uint32_t aligned)
{
    assert(offset + aligned <= slab->bump);
    if (offset + aligned == slab->bump) {
        slab->bump = offset;
        while (slab->nfree > 0) {
            JitSlabFree *last = &slab->free_list[slab->nfree - 1];
            if (last->offset + last->size == slab->bump) {
                slab->bump = last->offset;
                slab->nfree--;
            }
            else {
                break;
            }
        }
        slab_recompute_max_free(slab);
        return;
    }

    uint16_t pos = 0;
    while (pos < slab->nfree && slab->free_list[pos].offset < offset) {
        pos++;
    }
    if (pos > 0) {
        assert(slab->free_list[pos - 1].offset + slab->free_list[pos - 1].size <= offset);
    }
    if (pos < slab->nfree) {
        assert(offset + aligned <= slab->free_list[pos].offset);
    }

    int merge_prev = pos > 0 &&
        slab->free_list[pos - 1].offset + slab->free_list[pos - 1].size == offset;
    int merge_next = pos < slab->nfree &&
        offset + aligned == slab->free_list[pos].offset;

    if (merge_prev && merge_next) {
        slab->free_list[pos - 1].size += aligned + slab->free_list[pos].size;
        if ((uint16_t)(pos + 1) < slab->nfree) {
            memmove(&slab->free_list[pos], &slab->free_list[pos + 1],
                    (slab->nfree - pos - 1) * sizeof(JitSlabFree));
        }
        slab->nfree--;
    }
    else if (merge_prev) {
        slab->free_list[pos - 1].size += aligned;
    }
    else if (merge_next) {
        slab->free_list[pos].offset = offset;
        slab->free_list[pos].size += aligned;
    }
    else {
        if (slab->nfree == slab->capfree && slab->capfree <= UINT16_MAX / 2) {
            uint16_t new_cap = (uint16_t)(slab->capfree * 2);
            JitSlabFree *new_buf;
            if (slab->free_list == slab->inline_free) {
                new_buf = _PyMem_DefaultRawMalloc((size_t)new_cap * sizeof(JitSlabFree));
                if (new_buf != NULL) {
                    memcpy(new_buf, slab->inline_free,
                           (size_t)slab->nfree * sizeof(JitSlabFree));
                }
            }
            else {
                new_buf = _PyMem_DefaultRawRealloc(slab->free_list,
                                                   (size_t)new_cap * sizeof(JitSlabFree));
            }
            if (new_buf != NULL) {
                slab->free_list = new_buf;
                slab->capfree = new_cap;
            }
        }
        if (slab->nfree < slab->capfree) {
            if (pos < slab->nfree) {
                memmove(&slab->free_list[pos + 1], &slab->free_list[pos],
                        (slab->nfree - pos) * sizeof(JitSlabFree));
            }
            slab->free_list[pos].offset = offset;
            slab->free_list[pos].size = aligned;
            slab->nfree++;
        }
    }
    slab_recompute_max_free(slab);
}

static int
slab_alloc_locked(size_t size, size_t aligned, _PyJitMemPool pool, _PyJitCode *code)
{
    JitSlab *slab = slab_find_with_space(aligned, pool);
    if (slab == NULL) {
        slab = slab_create_locked(pool);
        if (slab == NULL) {
            return -1;
        }
    }
    if (slab->is_rx) {
        assert(slab->rw_count == 0);
        JitChunk *chunk = memory.chunks != NULL ? &memory.chunks[chunk_index(slab->page_idx)] : NULL;
        if (chunk != NULL && chunk->is_thp) {
            if (chunk_ensure_rw(chunk_index(slab->page_idx)) < 0) {
                return -1;
            }
        }
        else {
            if (_PyJitOs_Protect(slab->page_start, memory.page_size,
                                 JIT_PROT_RW) < 0)
            {
                return -1;
            }
        }
        slab->is_rx = 0;
        if (chunk != NULL) {
            chunk->rw_pages++;
        }
    }
    uint32_t offset = slab_take_space(slab, (uint32_t)aligned);
    size_t slot = (size_t)offset / SUBPAGE_ALIGN;
    assert(!slab_bit_get(slab, slot));
    slab_bit_set(slab, slot);
    slab->live_count++;
    slab->rw_count++;
    slab_rebin(slab);
    if (pool == _PyJIT_MEM_HOT) {
        memory.hot_bytes_in_use += size;
    }
    else {
        memory.cold_bytes_in_use += size;
    }
    code->start = slab->page_start + offset;
    code->size = size;
    return 0;
}

static void
whole_range_rollback_rw(size_t first, size_t end, size_t c_first, size_t c_fail)
{
    size_t page_size = memory.page_size;
    size_t ppc = memory.pages_per_chunk;
    for (size_t r = c_first; r < c_fail; r++) {
        JitChunk *chunk = &memory.chunks[r];
        if (chunk->is_thp) {
            if (chunk->rw_pages == 0 && !chunk->thp_is_rx) {
                (void)chunk_ensure_rx(r);
            }
            continue;
        }
        size_t p0 = Py_MAX(first, r * ppc);
        size_t p1 = Py_MIN(end, (r + 1) * ppc);
        for (size_t p = p0; p < p1; p++) {
            uint8_t tag = memory.used[p];
            if (page_kind(tag) == PAGE_FREE) {
                (void)_PyJitOs_Protect(memory.base + p * page_size, page_size, JIT_PROT_NONE);
            }
            else if (tag & PAGE_RX_BIT) {
                (void)_PyJitOs_Protect(memory.base + p * page_size, page_size, JIT_PROT_RX);
            }
        }
    }
}

static int
whole_range_make_rw(size_t first, size_t count)
{
    size_t page_size = memory.page_size;
    if (memory.chunks == NULL) {
        if (_PyJitOs_Protect(memory.base + first * page_size,
                             count * page_size, JIT_PROT_RW) < 0)
        {
            for (size_t p = first; p < first + count; p++) {
                uint8_t tag = memory.used[p];
                if (page_kind(tag) == PAGE_FREE) {
                    (void)_PyJitOs_Protect(memory.base + p * page_size,
                                           page_size, JIT_PROT_NONE);
                }
                else if (tag & PAGE_RX_BIT) {
                    (void)_PyJitOs_Protect(memory.base + p * page_size,
                                           page_size, JIT_PROT_RX);
                }
            }
            return -1;
        }
        return 0;
    }
    size_t ppc = memory.pages_per_chunk;
    size_t end = first + count;
    size_t c_first = chunk_index(first);
    size_t c_last = chunk_index(end - 1);
    for (size_t c = c_first; c <= c_last; c++) {
        size_t p0 = Py_MAX(first, c * ppc);
        size_t p1 = Py_MIN(end, (c + 1) * ppc);
        if (memory.chunks[c].is_thp) {
            if (chunk_ensure_rw(c) < 0) {
                whole_range_rollback_rw(first, end, c_first, c);
                return -1;
            }
        }
        else {
            if (_PyJitOs_Protect(memory.base + p0 * page_size,
                                 (p1 - p0) * page_size, JIT_PROT_RW) < 0)
            {
                /* Linux mprotect can partially flip leading VMAs in [p0, p1)
                 * before failing; include the failing chunk `c` in rollback. */
                whole_range_rollback_rw(first, end, c_first, c + 1);
                return -1;
            }
        }
    }
    return 0;
}

static int
whole_range_restore_rx_pages(size_t p0, size_t p1)
{
    size_t page_size = memory.page_size;
    int rc = 0;
    size_t p = p0;
    while (p < p1) {
        if (!(memory.used[p] & PAGE_RX_BIT)) {
            p++;
            continue;
        }
        size_t run_start = p;
        while (p < p1 && (memory.used[p] & PAGE_RX_BIT)) {
            p++;
        }
        if (_PyJitOs_Protect(memory.base + run_start * page_size,
                             (p - run_start) * page_size, JIT_PROT_RX) < 0)
        {
            for (size_t q = run_start; q < p; q++) {
                memory.used[q] &= (uint8_t)~PAGE_RX_BIT;
                if (memory.chunks != NULL) {
                    memory.chunks[chunk_index(q)].rw_pages++;
                }
            }
            rc = -1;
        }
    }
    return rc;
}

static int
whole_range_seal(size_t first, size_t count)
{
    size_t page_size = memory.page_size;
    size_t end = first + count;
    if (memory.chunks == NULL) {
        int rc = _PyJitOs_Protect(memory.base + first * page_size,
                                  count * page_size, JIT_PROT_RX);
        if (rc == 0) {
            for (size_t p = first; p < end; p++) {
                memory.used[p] |= PAGE_RX_BIT;
            }
        }
        return rc;
    }
    size_t ppc = memory.pages_per_chunk;
    size_t c_first = chunk_index(first);
    size_t c_last = chunk_index(end - 1);
    for (size_t c = c_first; c <= c_last; c++) {
        size_t p0 = Py_MAX(first, c * ppc);
        size_t p1 = Py_MIN(end, (c + 1) * ppc);
        size_t nrw = 0;
        for (size_t p = p0; p < p1; p++) {
            if (!(memory.used[p] & PAGE_RX_BIT)) {
                nrw++;
            }
        }
        JitChunk *chunk = &memory.chunks[c];
        if (chunk->is_thp) {
            assert(chunk->rw_pages >= nrw);
            if (chunk->rw_pages == nrw && chunk_ensure_rx(c) < 0) {
                return -1;
            }
            for (size_t p = p0; p < p1; p++) {
                memory.used[p] |= PAGE_RX_BIT;
            }
            chunk->rw_pages -= (uint16_t)nrw;
        }
        else {
            if (_PyJitOs_Protect(memory.base + p0 * page_size,
                                 (p1 - p0) * page_size, JIT_PROT_RX) < 0)
            {
                return -1;
            }
            for (size_t p = p0; p < p1; p++) {
                memory.used[p] |= PAGE_RX_BIT;
            }
            assert(chunk->rw_pages >= nrw);
            chunk->rw_pages -= (uint16_t)nrw;
            if (chunk->rw_pages == 0) {
                chunk_try_promote(c);
            }
        }
    }
    return 0;
}

static int
whole_range_unseal(size_t first, size_t count)
{
    if (whole_range_make_rw(first, count) < 0) {
        return -1;
    }
    size_t end = first + count;
    for (size_t p = first; p < end; p++) {
        if (memory.used[p] & PAGE_RX_BIT) {
            memory.used[p] &= (uint8_t)~PAGE_RX_BIT;
            if (memory.chunks != NULL) {
                memory.chunks[chunk_index(p)].rw_pages++;
            }
        }
    }
    return 0;
}

#ifndef NDEBUG
static inline void
jit_memory_assert_no_thp(size_t first, size_t count)
{
    if (memory.chunks == NULL) {
        return;
    }
    for (size_t p = first; p < first + count; p++) {
        assert(!memory.chunks[chunk_index(p)].is_thp);
    }
}
#else
static inline void
jit_memory_assert_no_thp(size_t Py_UNUSED(first), size_t Py_UNUSED(count))
{
}
#endif

static int
alloc_locked(size_t size, _PyJitMemPool pool, int is_data, _PyJitCode *code)
{
    size_t page_size = memory.page_size;
    int result = -1;
    if (size <= _PyJIT_CODE_RESERVATION_SIZE) {
        size_t aligned = (size + SUBPAGE_ALIGN - 1) & ~(size_t)(SUBPAGE_ALIGN - 1);
        if (!is_data && aligned < page_size) {
            result = slab_alloc_locked(size, aligned, pool, code);
            if (result == 0) {
                _PyJitOs_CodeWriteBegin();
            }
        }
        else {
            size_t count = (size + page_size - 1) / page_size;
            size_t first = find_run(count, pool, is_data);
            if (first < memory.npages) {
                if (is_data) {
                    jit_memory_assert_no_thp(first, count);
                }
                else if (pool == _PyJIT_MEM_HOT && memory.chunks != NULL &&
                         count < memory.pages_per_chunk &&
                         chunk_index(first) == chunk_index(first + count - 1))
                {
                    chunk_try_preadvise_hot(chunk_index(first));
                }
                uint8_t *start = memory.base + first * page_size;
                if (whole_range_make_rw(first, count) == 0) {
                    memset(memory.used + first,
                           make_page_tag(PAGE_WHOLE, pool, is_data), count);
                    if (memory.chunks != NULL) {
                        uint16_t is_hot = (pool == _PyJIT_MEM_HOT) ? 1u : 0u;
                        uint16_t is_cold = (pool == _PyJIT_MEM_COLD) ? 1u : 0u;
                        uint16_t is_data_u = is_data ? 1u : 0u;
                        for (size_t p = first; p < first + count; p++) {
                            JitChunk *chunk = &memory.chunks[chunk_index(p)];
                            chunk->live_pages++;
                            chunk->whole_pages++;
                            chunk->rw_pages++;
                            chunk->hot_pages += is_hot;
                            chunk->cold_pages += is_cold;
                            chunk->data_pages += is_data_u;
                        }
                    }
                    if (pool == _PyJIT_MEM_HOT) {
                        memory.next_hot = first + count;
                        memory.hot_pages_in_use += count;
                        memory.hot_bytes_in_use += size;
                    }
                    else {
                        if (is_data) {
                            memory.next_cold_data = first;
                        }
                        else {
                            memory.next_cold = first + count;
                        }
                        memory.cold_pages_in_use += count;
                        memory.cold_bytes_in_use += size;
                    }
                    code->start = start;
                    code->size = size;
                    if (!is_data) {
                        _PyJitOs_CodeWriteBegin();
                    }
                    result = 0;
                }
            }
        }
    }
    return result;
}

int
_PyJitMemory_Alloc(size_t size, _PyJitMemPool pool, _PyJitCode *code)
{
    if (_PyJitMemory_Init() < 0 || size == 0) {
        return -1;
    }
    assert(pool == _PyJIT_MEM_HOT || pool == _PyJIT_MEM_COLD);
    PyMutex_Lock(&memory.lock);
    int result = alloc_locked(size, pool, 0, code);
    PyMutex_Unlock(&memory.lock);
    return result;
}

int
_PyJitMemory_Seal(const _PyJitCode *code)
{
    PyTime_t seal_t0 = 0;
    (void)PyTime_MonotonicRaw(&seal_t0);
    PyMutex_Lock(&memory.lock);
    size_t page_size = memory.page_size;
    size_t first = (size_t)(code->start - memory.base) / page_size;
    assert(first < memory.npages);
    assert(!(memory.used[first] & PAGE_DATA_BIT));
    int rc;
    uint8_t kind = page_kind(memory.used[first]);
    if (kind == PAGE_SLAB) {
        JitSlab *slab = slab_table_find(first);
        assert(slab != NULL);
        size_t offset = (size_t)(code->start - slab->page_start);
        size_t slot = offset / SUBPAGE_ALIGN;
        assert((offset & (SUBPAGE_ALIGN - 1)) == 0);
        assert(slab_bit_get(slab, slot));
        assert(slab->rw_count > 0 && !slab->is_rx);
        if (slab->rw_count == 1) {
            if (memory.chunks != NULL) {
                size_t c = chunk_index(first);
                JitChunk *chunk = &memory.chunks[c];
                if (chunk->is_thp) {
                    assert(chunk->rw_pages > 0);
                    rc = (chunk->rw_pages == 1) ? chunk_ensure_rx(c) : 0;
                    if (rc == 0) {
                        chunk->rw_pages--;
                        slab->is_rx = 1;
                        slab_bit_clear(slab, slot);
                        slab->rw_count = 0;
                    }
                }
                else {
                    rc = _PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RX);
                    if (rc == 0) {
                        slab->is_rx = 1;
                        slab_bit_clear(slab, slot);
                        slab->rw_count = 0;
                        assert(chunk->rw_pages > 0);
                        chunk->rw_pages--;
                        if (chunk->rw_pages == 0) {
                            chunk_try_promote(c);
                        }
                    }
                }
            }
            else {
                rc = _PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RX);
                if (rc == 0) {
                    slab->is_rx = 1;
                    slab_bit_clear(slab, slot);
                    slab->rw_count = 0;
                }
            }
        }
        else {
            slab_bit_clear(slab, slot);
            slab->rw_count--;
            rc = 0;
        }
    }
    else {
        assert(kind == PAGE_WHOLE);
        size_t count = (code->size + page_size - 1) / page_size;
        rc = whole_range_seal(first, count);
    }
    if (rc == 0) {
        _PyJitOs_FlushIcache(code->start, code->size);
        _PyJitOs_CodeWriteEnd();
    }
    PyTime_t seal_t1 = 0;
    if (PyTime_MonotonicRaw(&seal_t1) == 0 && seal_t1 > seal_t0) {
        memory.seal_os_ns += (uint64_t)(seal_t1 - seal_t0);
    }
    PyMutex_Unlock(&memory.lock);
    return rc;
}

int
_PyJitMemory_Unseal(const _PyJitCode *code)
{
    PyMutex_Lock(&memory.lock);
    size_t page_size = memory.page_size;
    size_t first = (size_t)(code->start - memory.base) / page_size;
    assert(first < memory.npages);
    int rc;
    uint8_t kind = page_kind(memory.used[first]);
    if (kind == PAGE_SLAB) {
        JitSlab *slab = slab_table_find(first);
        assert(slab != NULL);
        size_t offset = (size_t)(code->start - slab->page_start);
        size_t slot = offset / SUBPAGE_ALIGN;
        assert((offset & (SUBPAGE_ALIGN - 1)) == 0);
        assert(!slab_bit_get(slab, slot));
        if (slab->is_rx) {
            assert(slab->rw_count == 0);
            JitChunk *chunk = memory.chunks != NULL ? &memory.chunks[chunk_index(first)] : NULL;
            if (chunk != NULL && chunk->is_thp) {
                rc = chunk_ensure_rw(chunk_index(first));
            }
            else {
                rc = _PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RW);
            }
            if (rc == 0) {
                slab->is_rx = 0;
                if (chunk != NULL) {
                    chunk->rw_pages++;
                }
                slab_bit_set(slab, slot);
                slab->rw_count = 1;
            }
        }
        else {
            slab_bit_set(slab, slot);
            slab->rw_count++;
            rc = 0;
        }
    }
    else {
        assert(kind == PAGE_WHOLE);
        size_t count = (code->size + page_size - 1) / page_size;
        rc = whole_range_unseal(first, count);
    }
    if (rc == 0) {
        _PyJitOs_CodeWriteBegin();
    }
    PyMutex_Unlock(&memory.lock);
    return rc;
}

#ifndef NDEBUG
static inline void
jit_memory_assert_range(const uint8_t *at, size_t n, size_t first)
{
    size_t last = (size_t)((at + n - 1) - memory.base) / memory.page_size;
    assert(first <= last && last < memory.npages);
}

static inline void
jit_memory_assert_single_page(const uint8_t *at, size_t n, size_t first)
{
    size_t last = (size_t)((at + n - 1) - memory.base) / memory.page_size;
    assert(first == last);
}
#else
static inline void
jit_memory_assert_range(const uint8_t *Py_UNUSED(at), size_t Py_UNUSED(n),
                        size_t Py_UNUSED(first))
{
}

static inline void
jit_memory_assert_single_page(const uint8_t *Py_UNUSED(at),
                              size_t Py_UNUSED(n), size_t Py_UNUSED(first))
{
}
#endif

int
_PyJitMemory_Patch(uint8_t *at, const void *bytes, size_t n)
{
    if (n == 0) {
        return 0;
    }
    PyMutex_Lock(&memory.lock);
    size_t page_size = memory.page_size;
    size_t region_bytes = memory.npages * page_size;
    if (memory.base == NULL || page_size == 0 || at < memory.base ||
        (size_t)(at - memory.base) > region_bytes ||
        n > region_bytes - (size_t)(at - memory.base))
    {
        PyMutex_Unlock(&memory.lock);
        return -1;
    }
    size_t first = (size_t)(at - memory.base) / page_size;
    size_t last = (size_t)((at + n - 1) - memory.base) / page_size;
    jit_memory_assert_range(at, n, first);
    int rc;
    uint8_t kind = page_kind(memory.used[first]);
    if (kind == PAGE_FREE) {
        rc = -1;
    }
    else if (kind == PAGE_SLAB) {
        jit_memory_assert_single_page(at, n, first);
        if (first != last) {
            PyMutex_Unlock(&memory.lock);
            return -1;
        }
        JitSlab *slab = slab_table_find(first);
        if (slab == NULL) {
            PyMutex_Unlock(&memory.lock);
            return -1;
        }
        JitChunk *chunk = memory.chunks != NULL ? &memory.chunks[chunk_index(first)] : NULL;
        if (chunk != NULL && chunk->is_thp) {
            if (!chunk->thp_is_rx) {
                _PyJitOs_CodeWriteBegin();
                memcpy(at, bytes, n);
                _PyJitOs_FlushIcache(at, n);
                _PyJitOs_CodeWriteEnd();
                rc = 0;
            }
            else if (chunk_ensure_rw(chunk_index(first)) == 0) {
                _PyJitOs_CodeWriteBegin();
                memcpy(at, bytes, n);
                _PyJitOs_FlushIcache(at, n);
                _PyJitOs_CodeWriteEnd();
                /* Post-write RX restoration failure on a published THP chunk
                 * cannot return recoverably without leaving modified executable
                 * pages non-RX while caller metadata stays stale. */
                if (chunk_ensure_rx(chunk_index(first)) < 0) {
                    PyMutex_Unlock(&memory.lock);
                    Py_FatalError("jit memory: failed to restore RX permissions after THP patch");
                }
                rc = 0;
            }
            else if (_PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RW) == 0) {
                /* Whole-chunk 2 MiB RW transition failed (e.g. tight RLIMIT_DATA);
                 * patch only the single target page and restore it to RX. */
                _PyJitOs_CodeWriteBegin();
                memcpy(at, bytes, n);
                _PyJitOs_FlushIcache(at, n);
                _PyJitOs_CodeWriteEnd();
                if (_PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RX) < 0) {
                    PyMutex_Unlock(&memory.lock);
                    Py_FatalError("jit memory: failed to restore RX permissions after THP page patch");
                }
                rc = 0;
            }
            else {
                rc = -1;
            }
        }
        else if (!slab->is_rx) {
            _PyJitOs_CodeWriteBegin();
            memcpy(at, bytes, n);
            _PyJitOs_FlushIcache(at, n);
            _PyJitOs_CodeWriteEnd();
            rc = 0;
        }
        else if (_PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RW) < 0) {
            rc = -1;
        }
        else {
            _PyJitOs_CodeWriteBegin();
            memcpy(at, bytes, n);
            _PyJitOs_FlushIcache(at, n);
            _PyJitOs_CodeWriteEnd();
            /* Strict W^X contract: bytes are already mutated on a published
             * slab; fail closed if RX restoration fails. */
            if (_PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RX) < 0) {
                slab->is_rx = 0;
                if (chunk != NULL) {
                    chunk->rw_pages++;
                }
                PyMutex_Unlock(&memory.lock);
                Py_FatalError("jit memory: failed to restore RX permissions after slab patch");
            }
            rc = 0;
        }
    }
    else {
        assert(kind == PAGE_WHOLE);
        size_t count = last - first + 1;
        if (whole_range_make_rw(first, count) == 0) {
            _PyJitOs_CodeWriteBegin();
            memcpy(at, bytes, n);
            _PyJitOs_FlushIcache(at, n);
            _PyJitOs_CodeWriteEnd();
            rc = 0;
            if (memory.chunks == NULL) {
                rc = whole_range_restore_rx_pages(first, first + count);
            }
            else {
                size_t ppc = memory.pages_per_chunk;
                size_t end = first + count;
                size_t c_first = chunk_index(first);
                size_t c_last = chunk_index(end - 1);
                for (size_t c = c_first; c <= c_last; c++) {
                    JitChunk *chunk = &memory.chunks[c];
                    if (chunk->is_thp) {
                        if (chunk->rw_pages == 0 && chunk_ensure_rx(c) < 0) {
                            rc = -1;
                        }
                    }
                    else {
                        size_t p0 = Py_MAX(first, c * ppc);
                        size_t p1 = Py_MIN(end, (c + 1) * ppc);
                        if (whole_range_restore_rx_pages(p0, p1) < 0) {
                            rc = -1;
                        }
                    }
                }
            }
            if (rc < 0) {
                PyMutex_Unlock(&memory.lock);
                Py_FatalError("jit memory: failed to restore RX permissions after whole-page patch");
            }
        }
        else if (memory.chunks != NULL &&
                 _PyJitOs_Protect(memory.base + first * page_size,
                                  count * page_size, JIT_PROT_RW) == 0)
        {
            /* Whole-chunk 2 MiB RW transition failed (e.g. tight RLIMIT_DATA);
             * patch only the target pages [first, first + count) and restore
             * their RX permissions per chunk. */
            _PyJitOs_CodeWriteBegin();
            memcpy(at, bytes, n);
            _PyJitOs_FlushIcache(at, n);
            _PyJitOs_CodeWriteEnd();
            rc = 0;
            size_t ppc = memory.pages_per_chunk;
            size_t end = first + count;
            size_t c_first = chunk_index(first);
            size_t c_last = chunk_index(end - 1);
            for (size_t c = c_first; c <= c_last; c++) {
                size_t p0 = Py_MAX(first, c * ppc);
                size_t p1 = Py_MIN(end, (c + 1) * ppc);
                JitChunk *chunk = &memory.chunks[c];
                if (chunk->is_thp) {
                    if (chunk->rw_pages == 0 &&
                        _PyJitOs_Protect(memory.base + p0 * page_size,
                                         (p1 - p0) * page_size, JIT_PROT_RX) < 0)
                    {
                        rc = -1;
                    }
                }
                else if (whole_range_restore_rx_pages(p0, p1) < 0) {
                    rc = -1;
                }
            }
            if (rc < 0) {
                PyMutex_Unlock(&memory.lock);
                Py_FatalError("jit memory: failed to restore RX permissions after whole-page fallback patch");
            }
        }
        else {
            if (memory.chunks != NULL && count > 1) {
                /* Best-effort RX rollback if multi-page fallback mprotect
                 * partially flipped leading pages to RW before failing. */
                size_t ppc = memory.pages_per_chunk;
                size_t end = first + count;
                size_t c_first = chunk_index(first);
                size_t c_last = chunk_index(end - 1);
                for (size_t c = c_first; c <= c_last; c++) {
                    size_t p0 = Py_MAX(first, c * ppc);
                    size_t p1 = Py_MIN(end, (c + 1) * ppc);
                    JitChunk *chunk = &memory.chunks[c];
                    if (chunk->is_thp) {
                        if (chunk->thp_is_rx &&
                            _PyJitOs_Protect(memory.base + p0 * page_size,
                                             (p1 - p0) * page_size, JIT_PROT_RX) < 0)
                        {
                            PyMutex_Unlock(&memory.lock);
                            Py_FatalError("jit memory: failed to restore RX permissions after failed whole-page fallback patch");
                        }
                    }
                    else if (whole_range_restore_rx_pages(p0, p1) < 0) {
                        PyMutex_Unlock(&memory.lock);
                        Py_FatalError("jit memory: failed to restore RX permissions after failed whole-page fallback patch");
                    }
                }
            }
            rc = -1;
        }
    }
    PyMutex_Unlock(&memory.lock);
    return rc;
}

static void
free_pool_pages_update(_PyJitMemPool pool, int is_data, size_t p0, size_t n)
{
    if (pool == _PyJIT_MEM_HOT) {
        memory.next_hot = Py_MIN(memory.next_hot, p0);
        memory.hot_pages_in_use -= n;
        return;
    }
    if (is_data) {
        memory.next_cold_data = Py_MAX(memory.next_cold_data, p0 + n);
    }
    else if (p0 >= memory.cold_code_start) {
        memory.next_cold = Py_MIN(memory.next_cold, p0);
    }
    memory.cold_pages_in_use -= n;
}

/* Drop physical backing on a best-effort basis and revoke all access.
   madvise(MADV_DONTNEED) can fail on VM_LOCKED (mlock'd) pages on kernels
   without MADV_DONTNEED_LOCKED; revoking access with PROT_NONE still reclaims
   the virtual reservation pages cleanly. */
static int
release_pages_to_none(void *addr, size_t len)
{
    (void)_PyJitOs_DiscardPages(addr, len);
    return _PyJitOs_Protect(addr, len, JIT_PROT_NONE) == 0;
}

static int
chunk_drop_if_empty(size_t c, JitChunk *chunk)
{
    if (chunk->live_pages != 0) {
        if (chunk->rw_pages == 0 && !chunk->thp_is_rx) {
            if (chunk_ensure_rx(c) < 0) {
                PyMutex_Unlock(&memory.lock);
                Py_FatalError("jit memory: failed to restore RX permissions after THP free");
            }
        }
        return 1;
    }
    uint8_t *cbase = chunk_base_ptr(c);
    int dropped = release_pages_to_none(cbase, THP_CHUNK_SIZE);
    if (dropped) {
        chunk->is_thp = 0;
        chunk->thp_is_rx = 0;
        chunk->thp_advised = 0;
    }
    else if (!chunk->thp_is_rx) {
        /* PROT_NONE failed on an unsealed THP chunk; seal it back to RX so
           the chunk never stays permanently RW if reused later. */
        if (chunk_ensure_rx(c) < 0) {
            PyMutex_Unlock(&memory.lock);
            Py_FatalError("jit memory: failed to restore RX permissions after failed THP drop");
        }
    }
    return dropped;
}

static void
slab_free_empty_page(size_t first, uint8_t *page_start, int was_slab_rw,
                     _PyJitMemPool pool)
{
    JitChunk *chunk = memory.chunks != NULL ? &memory.chunks[chunk_index(first)] : NULL;
    if (chunk != NULL && chunk->is_thp) {
        size_t c = chunk_index(first);
        assert(chunk->live_pages > 0 && chunk->slab_pages > 0);
        chunk->live_pages--;
        chunk->slab_pages--;
        if (pool == _PyJIT_MEM_HOT) {
            assert(chunk->hot_pages > 0);
            chunk->hot_pages--;
        }
        else {
            assert(chunk->cold_pages > 0);
            chunk->cold_pages--;
        }
        if (was_slab_rw) {
            assert(chunk->rw_pages > 0);
            chunk->rw_pages--;
        }
        if (chunk_drop_if_empty(c, chunk)) {
            memory.used[first] = PAGE_FREE;
            free_pool_pages_update(pool, 0, first, 1);
        }
        else {
            /* chunk_drop_if_empty() kept the THP chunk RX; park the page
               permanently as RX without re-incrementing rw_pages so future
               allocations in this chunk still seal to RX. */
            memory.used[first] = make_page_tag(PAGE_WHOLE, pool, 0) | PAGE_RX_BIT;
            chunk->live_pages++;
            chunk->whole_pages++;
            if (pool == _PyJIT_MEM_HOT) {
                chunk->hot_pages++;
            }
            else {
                chunk->cold_pages++;
            }
        }
        return;
    }
    // Drop the contents (best-effort), then revoke access.  The page stays
    // marked as used if PROT_NONE refuses, so that it is never handed out again.
    int dropped = release_pages_to_none(page_start, memory.page_size);
    if (dropped) {
        memory.used[first] = PAGE_FREE;
        if (chunk != NULL) {
            assert(chunk->live_pages > 0 && chunk->slab_pages > 0);
            chunk->live_pages--;
            chunk->slab_pages--;
            if (pool == _PyJIT_MEM_HOT) {
                assert(chunk->hot_pages > 0);
                chunk->hot_pages--;
            }
            else {
                assert(chunk->cold_pages > 0);
                chunk->cold_pages--;
            }
            if (was_slab_rw) {
                assert(chunk->rw_pages > 0);
                chunk->rw_pages--;
                if (chunk->rw_pages == 0) {
                    chunk_try_promote(chunk_index(first));
                }
            }
        }
        free_pool_pages_update(pool, 0, first, 1);
    }
    else {
        memory.used[first] = make_page_tag(PAGE_WHOLE, pool, 0)
            | (was_slab_rw ? 0 : PAGE_RX_BIT);
        if (chunk != NULL) {
            chunk->slab_pages--;
            chunk->whole_pages++;
        }
    }
}

static void
slab_free_locked(const _PyJitCode *code, size_t first, _PyJitMemPool pool)
{
    size_t page_size = memory.page_size;
    JitSlab *slab = slab_table_find(first);
    assert(slab != NULL);
    assert(slab->pool == (uint8_t)pool);
    size_t offset = (size_t)(code->start - slab->page_start);
    size_t aligned = (code->size + SUBPAGE_ALIGN - 1) & ~(size_t)(SUBPAGE_ALIGN - 1);
    size_t slot = offset / SUBPAGE_ALIGN;
    assert((offset & (SUBPAGE_ALIGN - 1)) == 0);
    assert(offset + aligned <= page_size);
    assert(slab->live_count > 0);
    int was_unsealed = slab_bit_get(slab, slot);
    if (was_unsealed) {
        assert(slab->rw_count > 0);
        slab_bit_clear(slab, slot);
        slab->rw_count--;
        _PyJitOs_CodeWriteEnd();
    }
    slab->live_count--;
    if (pool == _PyJIT_MEM_HOT) {
        memory.hot_bytes_in_use -= code->size;
    }
    else {
        memory.cold_bytes_in_use -= code->size;
    }
    if (slab->live_count == 0) {
        uint8_t *page_start = slab->page_start;
        int was_slab_rw = !slab->is_rx;
        slab_bucket_unlink(slab);
        slab_table_remove(first);
        slab_destroy(slab);
        slab_free_empty_page(first, page_start, was_slab_rw, pool);
        return;
    }
    slab_free_space(slab, (uint32_t)offset, (uint32_t)aligned);
    slab_rebin(slab);
    if (!was_unsealed || slab->rw_count != 0 || slab->is_rx) {
        return;
    }
    JitChunk *chunk = memory.chunks != NULL ? &memory.chunks[chunk_index(first)] : NULL;
    if (chunk != NULL && chunk->is_thp) {
        assert(chunk->rw_pages > 0);
        if (chunk->rw_pages == 1 && chunk_ensure_rx(chunk_index(first)) < 0) {
            PyMutex_Unlock(&memory.lock);
            Py_FatalError("jit memory: failed to restore RX permissions after THP slab free");
        }
        chunk->rw_pages--;
        slab->is_rx = 1;
        return;
    }
    if (_PyJitOs_Protect(slab->page_start, page_size, JIT_PROT_RX) < 0) {
        PyMutex_Unlock(&memory.lock);
        Py_FatalError("jit memory: failed to restore RX permissions after slab free");
    }
    slab->is_rx = 1;
    if (chunk != NULL) {
        assert(chunk->rw_pages > 0);
        chunk->rw_pages--;
        if (chunk->rw_pages == 0) {
            chunk_try_promote(chunk_index(first));
        }
    }
}

static void
whole_free_chunk_slice(size_t c, size_t p0, size_t p1, _PyJitMemPool pool)
{
    size_t n = p1 - p0;
    size_t nrw = 0;
    size_t ndata = 0;
    for (size_t p = p0; p < p1; p++) {
        if (!(memory.used[p] & PAGE_RX_BIT)) {
            nrw++;
        }
        if (memory.used[p] & PAGE_DATA_BIT) {
            ndata++;
        }
    }
    JitChunk *chunk = &memory.chunks[c];
    assert(chunk->live_pages >= n && chunk->whole_pages >= n &&
           chunk->rw_pages >= nrw && chunk->data_pages >= ndata);
    if (pool == _PyJIT_MEM_HOT) {
        assert(chunk->hot_pages >= n);
    }
    else {
        assert(chunk->cold_pages >= n);
    }
    if (chunk->is_thp) {
        chunk->live_pages -= (uint16_t)n;
        chunk->whole_pages -= (uint16_t)n;
        chunk->rw_pages -= (uint16_t)nrw;
        chunk->data_pages -= (uint16_t)ndata;
        if (pool == _PyJIT_MEM_HOT) {
            chunk->hot_pages -= (uint16_t)n;
        }
        else {
            chunk->cold_pages -= (uint16_t)n;
        }
        if (chunk_drop_if_empty(c, chunk)) {
            memset(memory.used + p0, PAGE_FREE, n);
            free_pool_pages_update(pool, ndata > 0, p0, n);
        }
        else {
            /* chunk_drop_if_empty() kept the THP chunk RX; park the pages
               permanently as RX without re-adding nrw to chunk->rw_pages. */
            for (size_t p = p0; p < p1; p++) {
                memory.used[p] |= PAGE_RX_BIT;
            }
            chunk->live_pages += (uint16_t)n;
            chunk->whole_pages += (uint16_t)n;
            chunk->data_pages += (uint16_t)ndata;
            if (pool == _PyJIT_MEM_HOT) {
                chunk->hot_pages += (uint16_t)n;
            }
            else {
                chunk->cold_pages += (uint16_t)n;
            }
        }
        return;
    }
    uint8_t *sub_start = memory.base + p0 * memory.page_size;
    int dropped = release_pages_to_none(sub_start, n * memory.page_size);
    if (dropped) {
        memset(memory.used + p0, PAGE_FREE, n);
        chunk->live_pages -= (uint16_t)n;
        chunk->whole_pages -= (uint16_t)n;
        chunk->rw_pages -= (uint16_t)nrw;
        chunk->data_pages -= (uint16_t)ndata;
        if (pool == _PyJIT_MEM_HOT) {
            chunk->hot_pages -= (uint16_t)n;
        }
        else {
            chunk->cold_pages -= (uint16_t)n;
        }
        free_pool_pages_update(pool, ndata > 0, p0, n);
        if ((nrw > 0 || ndata > 0) && chunk->rw_pages == 0) {
            chunk_try_promote(c);
        }
    }
}

static void
whole_free_locked(const _PyJitCode *code, size_t first, _PyJitMemPool pool)
{
    size_t page_size = memory.page_size;
    size_t count = (code->size + page_size - 1) / page_size;
    assert(first + count <= memory.npages);
    if (memory.chunks == NULL) {
        int is_data = (memory.used[first] & PAGE_DATA_BIT) != 0;
        int was_unsealed = !is_data && !(memory.used[first] & PAGE_RX_BIT);
        int dropped = release_pages_to_none(code->start, count * page_size);
        /* Balance the per-thread W^X write scope opened when this allocation
         * was left unsealed, even if page discard/protect fails. */
        if (was_unsealed) {
            _PyJitOs_CodeWriteEnd();
        }
        if (dropped) {
            memset(memory.used + first, PAGE_FREE, count);
            free_pool_pages_update(pool, is_data, first, count);
        }
    }
    else {
        size_t ppc = memory.pages_per_chunk;
        size_t end = first + count;
        size_t c_first = chunk_index(first);
        size_t c_last = chunk_index(end - 1);
        for (size_t c = c_first; c <= c_last; c++) {
            size_t p0 = Py_MAX(first, c * ppc);
            size_t p1 = Py_MIN(end, (c + 1) * ppc);
            whole_free_chunk_slice(c, p0, p1, pool);
        }
    }
    if (pool == _PyJIT_MEM_HOT) {
        memory.hot_bytes_in_use -= code->size;
    }
    else {
        memory.cold_bytes_in_use -= code->size;
    }
}

void
_PyJitMemory_Free(_PyJitCode *code)
{
    if (code == NULL || code->start == NULL || code->size == 0) {
        if (code != NULL) {
            code->start = NULL;
            code->size = 0;
        }
        return;
    }
    PyMutex_Lock(&memory.lock);
    size_t first = (size_t)(code->start - memory.base) / memory.page_size;
    assert(first < memory.npages);
    uint8_t tag = memory.used[first];
    uint8_t kind = page_kind(tag);
    _PyJitMemPool pool = page_pool(tag);
    if (kind == PAGE_SLAB) {
        slab_free_locked(code, first, pool);
    }
    else {
        assert(kind == PAGE_WHOLE);
        whole_free_locked(code, first, pool);
    }
    PyMutex_Unlock(&memory.lock);
    code->start = NULL;
    code->size = 0;
}

int
_PyJitMemory_AllocData(size_t size, _PyJitCode *data)
{
    if (size == 0 || data == NULL) {
        return -1;
    }
    if (!_PyJitOs_NeedsSeparateDataPages()) {
        if (_PyJitMemory_Init() < 0) {
            return -1;
        }
        PyMutex_Lock(&memory.lock);
        int result = alloc_locked(size, _PyJIT_MEM_COLD, 1, data);
        PyMutex_Unlock(&memory.lock);
        return result;
    }
    size_t page_size = _PyJitOs_PageSize();
    if (page_size == 0) {
        return -1;
    }
    size_t alloc_size = _Py_SIZE_ROUND_UP(size, page_size);
    void *p = _PyJitOs_AllocDataPages(alloc_size);
    if (p == NULL) {
        return -1;
    }
    data->start = (uint8_t *)p;
    data->size = alloc_size;
    return 0;
}

void
_PyJitMemory_FreeData(_PyJitCode *data)
{
    if (data == NULL || data->start == NULL || data->size == 0) {
        if (data != NULL) {
            data->start = NULL;
            data->size = 0;
        }
        return;
    }
    if (!_PyJitOs_NeedsSeparateDataPages()) {
        _PyJitMemory_Free(data);
        return;
    }
    _PyJitOs_FreeDataPages(data->start, data->size);
    data->start = NULL;
    data->size = 0;
}

void
_PyJitMemory_GetStats(_PyJitMemoryStats *stats)
{
    PyMutex_Lock(&memory.lock);
    *stats = (_PyJitMemoryStats){
        .reservation = (uintptr_t)memory.base,
        .reservation_size = memory.base != NULL ? _PyJIT_CODE_RESERVATION_SIZE : 0,
        .text_low = memory.text_low,
        .text_high = memory.text_high,
        .pages_in_use = memory.hot_pages_in_use + memory.cold_pages_in_use,
        .bytes_in_use = memory.hot_bytes_in_use + memory.cold_bytes_in_use,
        .hot_pages_in_use = memory.hot_pages_in_use,
        .cold_pages_in_use = memory.cold_pages_in_use,
        .hot_bytes_in_use = memory.hot_bytes_in_use,
        .cold_bytes_in_use = memory.cold_bytes_in_use,
        .page_size = memory.page_size,
    };
    PyMutex_Unlock(&memory.lock);
}

uint64_t
_PyJitMemory_SealNs(void)
{
    PyMutex_Lock(&memory.lock);
    uint64_t ns = memory.seal_os_ns;
    PyMutex_Unlock(&memory.lock);
    return ns;
}

int
_PyJitMemory_InRel32Range(const void *target)
{
    if (memory.base == NULL || target == NULL) {
        return 0;
    }
    uintptr_t lo = (uintptr_t)memory.base;
    uintptr_t hi = lo + _PyJIT_CODE_RESERVATION_SIZE;
    uintptr_t t = (uintptr_t)target;
    uintptr_t d_lo = t >= lo ? t - lo : lo - t;
    uintptr_t d_hi = t >= hi ? t - hi : hi - t;
    return d_lo <= _PyJIT_CODE_MAX_SPAN && d_hi <= _PyJIT_CODE_MAX_SPAN;
}

#endif  // _PY_JIT_SUPPORTED
