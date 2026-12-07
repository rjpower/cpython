/* Code memory of the method and tracing JITs; see pycore_jit_memory.h. */

#include "Python.h"
#include "pycore_jit_memory.h"

#ifdef _PY_JIT_SUPPORTED

#include <link.h>                 // dl_iterate_phdr()
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#  define MAP_FIXED_NOREPLACE 0x100000
#endif

#define RESERVATION_SIZE ((size_t)512 << 20)
// Every call from the reservation to the text must stay below 2 GiB.  The
// slack covers the rel32 field's own offset and rounding.
#define MAX_SPAN (((uintptr_t)1 << 31) - ((uintptr_t)1 << 20))
// Candidate addresses are tried at this stride away from the text.
#define SEARCH_STRIDE ((uintptr_t)4 << 20)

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
};

static inline uint8_t
page_kind(uint8_t tag)
{
    return (uint8_t)(tag & ~PAGE_COLD_BIT);
}

static inline _PyJitMemPool
page_pool(uint8_t tag)
{
    return (tag & PAGE_COLD_BIT) ? _PyJIT_MEM_COLD : _PyJIT_MEM_HOT;
}

static inline uint8_t
make_page_tag(uint8_t kind, _PyJitMemPool pool)
{
    return (uint8_t)(kind | (pool == _PyJIT_MEM_COLD ? PAGE_COLD_BIT : 0));
}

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
    uint8_t *used;                // one byte per page: PAGE_FREE/(WHOLE|SLAB)[|COLD]
    size_t next_hot;              // upward search cursor for hot pages [0, npages]
    size_t next_cold;             // downward exclusive cursor for cold pages [0, npages]
    uintptr_t text_low;
    uintptr_t text_high;
    size_t hot_pages_in_use;
    size_t cold_pages_in_use;
    size_t hot_bytes_in_use;
    size_t cold_bytes_in_use;
    JitSlab **slab_table;         // open-addressed hash table keyed by page_idx
    size_t slab_table_cap;        // power of 2, or 0
    size_t nslabs;
    JitSlab *buckets[JIT_MEM_NPOOLS][SLAB_NUM_BUCKETS];
} memory;

typedef struct {
    uintptr_t symbol;
    uintptr_t low;
    uintptr_t high;
} TextSearch;

/* The extent of the loaded object that contains the symbol: the span of its
   PT_LOAD segments. */
static int
find_text(struct dl_phdr_info *info, size_t size, void *data)
{
    TextSearch *search = (TextSearch *)data;
    uintptr_t low = UINTPTR_MAX, high = 0;
    int contains = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
        if (phdr->p_type != PT_LOAD) {
            continue;
        }
        uintptr_t start = info->dlpi_addr + phdr->p_vaddr;
        uintptr_t end = start + phdr->p_memsz;
        low = Py_MIN(low, start);
        high = Py_MAX(high, end);
        contains |= start <= search->symbol && search->symbol < end;
    }
    if (!contains) {
        return 0;
    }
    search->low = low;
    search->high = high;
    return 1;
}

static uint8_t *
try_reserve(uintptr_t address)
{
    void *p = mmap((void *)address, RESERVATION_SIZE, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE
                   | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) {
        return NULL;
    }
    if ((uintptr_t)p != address) {
        // A kernel that ignores MAP_FIXED_NOREPLACE treats it as a hint.
        munmap(p, RESERVATION_SIZE);
        return NULL;
    }
    return p;
}

/* Reserve address space such that the whole reservation and the text lie in
   a window of less than MAX_SPAN: above the text first, then below. */
static uint8_t *
reserve_near(uintptr_t low, uintptr_t high)
{
    uintptr_t above = (high + SEARCH_STRIDE - 1) & ~(SEARCH_STRIDE - 1);
    for (uintptr_t a = above; a + RESERVATION_SIZE - low < MAX_SPAN;
         a += SEARCH_STRIDE)
    {
        uint8_t *p = try_reserve(a);
        if (p != NULL) {
            return p;
        }
    }
    uintptr_t below = (low & ~(SEARCH_STRIDE - 1)) - RESERVATION_SIZE;
    for (uintptr_t a = below; a >= SEARCH_STRIDE && high - a < MAX_SPAN;
         a -= SEARCH_STRIDE)
    {
        uint8_t *p = try_reserve(a);
        if (p != NULL) {
            return p;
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
    TextSearch search = {.symbol = (uintptr_t)&_PyJitMemory_Init};
    if (!dl_iterate_phdr(find_text, &search)) {
        return -1;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || ((size_t)page_size & (SUBPAGE_ALIGN - 1)) != 0) {
        return -1;
    }
    uint8_t *base = reserve_near(search.low, search.high);
    if (base == NULL) {
        return -1;
    }
    size_t npages = RESERVATION_SIZE / (size_t)page_size;
    uint8_t *used = PyMem_RawCalloc(npages, 1);
    if (used == NULL) {
        munmap(base, RESERVATION_SIZE);
        return -1;
    }
    memory.base = base;
    memory.page_size = (size_t)page_size;
    memory.npages = npages;
    memory.used = used;
    memory.next_hot = 0;
    memory.next_cold = npages;
    memory.text_low = search.low;
    memory.text_high = search.high;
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

/* The first run of `count` free pages in `pool`'s search direction (upward
   from memory.next_hot for hot, downward from memory.next_cold for cold),
   wrapping once; returns npages if there is none. */
static size_t
find_run(size_t count, _PyJitMemPool pool)
{
    size_t npages = memory.npages;
    if (count == 0 || count > npages) {
        return npages;
    }
    if (pool == _PyJIT_MEM_HOT) {
        size_t start = memory.next_hot;
        if (start > npages) {
            start = 0;
        }
        for (int pass = 0; pass < 2; pass++) {
            size_t end = pass == 0 ? npages : Py_MIN(start + count, npages);
            size_t i = pass == 0 ? start : 0;
            size_t run = 0;
            for (; i < end; i++) {
                run = memory.used[i] ? 0 : run + 1;
                if (run == count) {
                    return i + 1 - count;
                }
            }
        }
        return npages;
    }
    size_t start = memory.next_cold;
    if (start > npages) {
        start = npages;
    }
    for (int pass = 0; pass < 2; pass++) {
        size_t hi = pass == 0 ? start : npages;
        size_t floor = pass == 0 ? 0 : (start >= count ? start - count : 0);
        size_t run = 0;
        for (size_t i = hi; i > floor; i--) {
            size_t p = i - 1;
            run = memory.used[p] ? 0 : run + 1;
            if (run == count) {
                return p;
            }
        }
    }
    return npages;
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
    JitSlab **new_table = PyMem_RawCalloc(new_cap, sizeof(JitSlab *));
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
    PyMem_RawFree(memory.slab_table);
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
        PyMem_RawFree(slab->free_list);
    }
    PyMem_RawFree(slab);
}

static JitSlab *
slab_create_locked(_PyJitMemPool pool)
{
    if (slab_table_ensure_capacity() < 0) {
        return NULL;
    }
    size_t first = find_run(1, pool);
    if (first >= memory.npages) {
        return NULL;
    }
    size_t alloc_size = sizeof(JitSlab) + slab_bitmap_words() * sizeof(uint64_t);
    JitSlab *slab = PyMem_RawCalloc(1, alloc_size);
    if (slab == NULL) {
        return NULL;
    }
    uint8_t *page_start = memory.base + first * memory.page_size;
    if (mprotect(page_start, memory.page_size, PROT_READ | PROT_WRITE) < 0) {
        PyMem_RawFree(slab);
        return NULL;
    }
    memory.used[first] = make_page_tag(PAGE_SLAB, pool);
    if (pool == _PyJIT_MEM_HOT) {
        memory.next_hot = first + 1;
        memory.hot_pages_in_use += 1;
    }
    else {
        memory.next_cold = first;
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
                new_buf = PyMem_RawMalloc((size_t)new_cap * sizeof(JitSlabFree));
                if (new_buf != NULL) {
                    memcpy(new_buf, slab->inline_free,
                           (size_t)slab->nfree * sizeof(JitSlabFree));
                }
            }
            else {
                new_buf = PyMem_RawRealloc(slab->free_list,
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
        if (mprotect(slab->page_start, memory.page_size,
                     PROT_READ | PROT_WRITE) < 0)
        {
            return -1;
        }
        slab->is_rx = 0;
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

int
_PyJitMemory_Alloc(size_t size, _PyJitMemPool pool, _PyJitCode *code)
{
    if (_PyJitMemory_Init() < 0 || size == 0) {
        return -1;
    }
    assert(pool == _PyJIT_MEM_HOT || pool == _PyJIT_MEM_COLD);
    PyMutex_Lock(&memory.lock);
    size_t page_size = memory.page_size;
    int result = -1;
    if (size <= RESERVATION_SIZE) {
        size_t aligned = (size + SUBPAGE_ALIGN - 1) & ~(size_t)(SUBPAGE_ALIGN - 1);
        if (aligned < page_size) {
            result = slab_alloc_locked(size, aligned, pool, code);
        }
        else {
            size_t count = (size + page_size - 1) / page_size;
            size_t first = find_run(count, pool);
            if (first < memory.npages) {
                uint8_t *start = memory.base + first * page_size;
                if (mprotect(start, count * page_size,
                             PROT_READ | PROT_WRITE) == 0)
                {
                    memset(memory.used + first,
                           make_page_tag(PAGE_WHOLE, pool), count);
                    if (pool == _PyJIT_MEM_HOT) {
                        memory.next_hot = first + count;
                        memory.hot_pages_in_use += count;
                        memory.hot_bytes_in_use += size;
                    }
                    else {
                        memory.next_cold = first;
                        memory.cold_pages_in_use += count;
                        memory.cold_bytes_in_use += size;
                    }
                    code->start = start;
                    code->size = size;
                    result = 0;
                }
            }
        }
    }
    PyMutex_Unlock(&memory.lock);
    return result;
}

int
_PyJitMemory_Seal(const _PyJitCode *code)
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
        assert(slab_bit_get(slab, slot));
        assert(slab->rw_count > 0 && !slab->is_rx);
        if (slab->rw_count == 1) {
            rc = mprotect(slab->page_start, page_size, PROT_READ | PROT_EXEC);
            if (rc == 0) {
                slab->is_rx = 1;
                slab_bit_clear(slab, slot);
                slab->rw_count = 0;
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
        size_t length = (code->size + page_size - 1) & ~(page_size - 1);
        rc = mprotect(code->start, length, PROT_READ | PROT_EXEC);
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
            rc = mprotect(slab->page_start, page_size, PROT_READ | PROT_WRITE);
            if (rc == 0) {
                slab->is_rx = 0;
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
        size_t length = (code->size + page_size - 1) & ~(page_size - 1);
        rc = mprotect(code->start, length, PROT_READ | PROT_WRITE);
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
    size_t first = (size_t)(at - memory.base) / page_size;
    jit_memory_assert_range(at, n, first);
    int rc;
    uint8_t kind = page_kind(memory.used[first]);
    if (kind == PAGE_FREE) {
        rc = -1;
    }
    else if (kind == PAGE_SLAB) {
        jit_memory_assert_single_page(at, n, first);
        JitSlab *slab = slab_table_find(first);
        assert(slab != NULL);
        if (!slab->is_rx) {
            memcpy(at, bytes, n);
            rc = 0;
        }
        else if (mprotect(slab->page_start, page_size,
                          PROT_READ | PROT_WRITE) < 0)
        {
            rc = -1;
        }
        else {
            memcpy(at, bytes, n);
            rc = mprotect(slab->page_start, page_size, PROT_READ | PROT_EXEC);
            if (rc < 0) {
                slab->is_rx = 0;
            }
        }
    }
    else {
        assert(kind == PAGE_WHOLE);
        uintptr_t mask = ~(uintptr_t)(page_size - 1);
        uint8_t *start = (uint8_t *)((uintptr_t)at & mask);
        size_t length = (((uintptr_t)at + n + page_size - 1) & mask) -
                        (uintptr_t)start;
        if (mprotect(start, length, PROT_READ | PROT_WRITE) < 0) {
            rc = -1;
        }
        else {
            memcpy(at, bytes, n);
            rc = mprotect(start, length, PROT_READ | PROT_EXEC);
        }
    }
    PyMutex_Unlock(&memory.lock);
    return rc;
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
    size_t page_size = memory.page_size;
    size_t first = (size_t)(code->start - memory.base) / page_size;
    assert(first < memory.npages);
    uint8_t tag = memory.used[first];
    uint8_t kind = page_kind(tag);
    _PyJitMemPool pool = page_pool(tag);
    if (kind == PAGE_SLAB) {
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
            slab_bucket_unlink(slab);
            slab_table_remove(first);
            slab_destroy(slab);
            // Drop the contents, then the access.  The page stays marked as
            // used if the system refuses, so that it is never handed out again.
            int dropped = madvise(page_start, page_size, MADV_DONTNEED) == 0
                && mprotect(page_start, page_size, PROT_NONE) == 0;
            assert(dropped);
            if (dropped) {
                memory.used[first] = PAGE_FREE;
                if (pool == _PyJIT_MEM_HOT) {
                    memory.next_hot = Py_MIN(memory.next_hot, first);
                    memory.hot_pages_in_use -= 1;
                }
                else {
                    memory.next_cold = Py_MAX(memory.next_cold, first + 1);
                    memory.cold_pages_in_use -= 1;
                }
            }
            else {
                memory.used[first] = make_page_tag(PAGE_WHOLE, pool);
            }
        }
        else {
            slab_free_space(slab, (uint32_t)offset, (uint32_t)aligned);
            slab_rebin(slab);
            if (was_unsealed && slab->rw_count == 0 && !slab->is_rx) {
                int rc = mprotect(slab->page_start, page_size,
                                  PROT_READ | PROT_EXEC);
                assert(rc == 0);
                if (rc == 0) {
                    slab->is_rx = 1;
                }
            }
        }
    }
    else {
        assert(kind == PAGE_WHOLE);
        size_t count = (code->size + page_size - 1) / page_size;
        assert(first + count <= memory.npages);
        // Drop the contents, then the access.  The pages stay marked as used if
        // the system refuses, so that they are never handed out again.
        int dropped = madvise(code->start, count * page_size, MADV_DONTNEED) == 0
            && mprotect(code->start, count * page_size, PROT_NONE) == 0;
        assert(dropped);
        if (dropped) {
            memset(memory.used + first, PAGE_FREE, count);
            if (pool == _PyJIT_MEM_HOT) {
                memory.next_hot = Py_MIN(memory.next_hot, first);
                memory.hot_pages_in_use -= count;
            }
            else {
                memory.next_cold = Py_MAX(memory.next_cold, first + count);
                memory.cold_pages_in_use -= count;
            }
        }
        if (pool == _PyJIT_MEM_HOT) {
            memory.hot_bytes_in_use -= code->size;
        }
        else {
            memory.cold_bytes_in_use -= code->size;
        }
    }
    PyMutex_Unlock(&memory.lock);
    code->start = NULL;
    code->size = 0;
}

void
_PyJitMemory_GetStats(_PyJitMemoryStats *stats)
{
    PyMutex_Lock(&memory.lock);
    *stats = (_PyJitMemoryStats){
        .reservation = (uintptr_t)memory.base,
        .reservation_size = memory.base != NULL ? RESERVATION_SIZE : 0,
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

int
_PyJitMemory_InRel32Range(const void *target)
{
    if (memory.base == NULL || target == NULL) {
        return 0;
    }
    uintptr_t lo = (uintptr_t)memory.base;
    uintptr_t hi = lo + RESERVATION_SIZE;
    uintptr_t t = (uintptr_t)target;
    uintptr_t d_lo = t >= lo ? t - lo : lo - t;
    uintptr_t d_hi = t >= hi ? t - hi : hi - t;
    return d_lo <= MAX_SPAN && d_hi <= MAX_SPAN;
}

#endif  // _PY_JIT_SUPPORTED
