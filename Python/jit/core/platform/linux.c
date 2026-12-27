/*
 * Linux implementation of the _PyJitOs_* primitives declared in
 * core/platform.h, consumed by core/memory.c and core/unwind.c.
 *
 * Discovers interpreter PT_LOAD bounds via dl_iterate_phdr(), maps fixed
 * PROT_NONE ranges with MAP_FIXED_NOREPLACE (rejecting displaced mappings),
 * advises MADV_HUGEPAGE for 2 MiB THP promotion, registers zero-terminated
 * .eh_frame tables with libgcc, and emits in-memory ELF debug objects for
 * gdb under jit_debug_mutex.
 */

#include "Python.h"
#include "pycore_lock.h"            // PyMutex
#include "platform.h"

#ifdef _PY_JIT_SUPPORTED

#include <elf.h>
#include <errno.h>
#include <link.h>                   // dl_iterate_phdr()
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#  define MAP_FIXED_NOREPLACE 0x100000
#endif

/* Linux 5.18+ ABI (asm-generic/mman-common.h): define when building against
 * older glibc headers (e.g. manylinux_2_34) so Linux >= 5.18 kernels still
 * drop mlock()'d pages cleanly. */
#ifndef MADV_DONTNEED_LOCKED
#  define MADV_DONTNEED_LOCKED 24
#endif

/* ---- Text and virtual-memory primitives ---- */

size_t
_PyJitOs_PageSize(void)
{
    long page_size = sysconf(_SC_PAGESIZE);
    return page_size > 0 ? (size_t)page_size : 0;
}

typedef struct {
    uintptr_t symbol;
    uintptr_t low;
    uintptr_t high;
} LinuxTextSearch;

/* The extent of the loaded object that contains the symbol: the span of its
 * PT_LOAD segments. */
static int
find_text_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    LinuxTextSearch *search = (LinuxTextSearch *)data;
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

int
_PyJitOs_FindTextRange(uintptr_t *lo, uintptr_t *hi)
{
    LinuxTextSearch search = {.symbol = (uintptr_t)&_PyJitOs_FindTextRange};
    if (dl_iterate_phdr(find_text_cb, &search) == 0) {
        return -1;
    }
    *lo = search.low;
    *hi = search.high;
    return 0;
}

void *
_PyJitOs_ReserveRange(void *hint, size_t size, int for_code)
{
    (void)for_code;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    if (hint != NULL) {
        flags |= MAP_FIXED_NOREPLACE;
    }
    void *p = mmap(hint, size, PROT_NONE, flags, -1, 0);
    if (p == MAP_FAILED) {
        return NULL;
    }
    if (hint != NULL && p != hint) {
        /* A kernel that ignores MAP_FIXED_NOREPLACE treats it as a hint. */
        munmap(p, size);
        return NULL;
    }
    return p;
}

void
_PyJitOs_UnmapRange(void *addr, size_t size)
{
    (void)munmap(addr, size);
}

int
_PyJitOs_Protect(void *addr, size_t len, int prot)
{
    int os_prot = PROT_NONE;
    if (prot & _PyJIT_OS_PROT_READ) {
        os_prot |= PROT_READ;
    }
    if (prot & _PyJIT_OS_PROT_WRITE) {
        os_prot |= PROT_WRITE;
    }
    if (prot & _PyJIT_OS_PROT_EXEC) {
        os_prot |= PROT_EXEC;
    }
    return mprotect(addr, len, os_prot);
}

int
_PyJitOs_DiscardPages(void *addr, size_t len)
{
    if (madvise(addr, len, MADV_DONTNEED) == 0) {
        return 0;
    }
#ifdef MADV_DONTNEED_LOCKED
    /* Linux 5.18+: mlock()'d pages reject MADV_DONTNEED with EINVAL, while
     * MADV_DONTNEED_LOCKED drops their physical backing cleanly. */
    if (errno == EINVAL && madvise(addr, len, MADV_DONTNEED_LOCKED) == 0) {
        return 0;
    }
#endif
    return -1;
}

void
_PyJitOs_CodeWriteBegin(void)
{
}

void
_PyJitOs_CodeWriteEnd(void)
{
}

void
_PyJitOs_FlushIcache(void *start, size_t size)
{
#if defined(__aarch64__)
    __builtin___clear_cache((char *)start, (char *)start + size);
#else
    (void)start;
    (void)size;
#endif
}

int
_PyJitOs_SupportsThp(void)
{
    return 1;
}

int
_PyJitOs_PromoteThp(void *addr, size_t len)
{
#ifdef MADV_HUGEPAGE
    /* Advise MADV_HUGEPAGE on a 2 MiB-aligned range.  Calling this on an
     * unfaulted 2 MiB RW VMA before first write lets Linux back the chunk
     * with a 2 MiB THP synchronously on first page fault without calling
     * MADV_COLLAPSE (which stalls under host compaction pressure). */
    return madvise(addr, len, MADV_HUGEPAGE);
#else
    (void)addr;
    (void)len;
    return 0;
#endif
}

int
_PyJitOs_NeedsSeparateDataPages(void)
{
    return 0;
}

void *
_PyJitOs_AllocDataPages(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

void
_PyJitOs_FreeDataPages(void *addr, size_t size)
{
    (void)munmap(addr, size);
}

/* ---- Unwind and gdb JIT primitives ---- */

void
_PyJitOs_RegisterEhFrame(const uint8_t *eh_frame)
{
    __register_frame(eh_frame);
}

void
_PyJitOs_DeregisterEhFrame(const uint8_t *eh_frame)
{
    __deregister_frame(eh_frame);
}

/* gdb's JIT interface: gdb sets a breakpoint in __jit_debug_register_code()
 * and, when it is hit, reads the symbol file (an ELF image in this process's
 * memory) of descriptor.relevant_entry.  The list and the descriptor are
 * guarded by one lock. */
enum {
    JIT_NOACTION = 0,
    JIT_REGISTER_FN = 1,
    JIT_UNREGISTER_FN = 2,
};

struct jit_code_entry {
    struct jit_code_entry *next;
    struct jit_code_entry *prev;
    const char *symfile_addr;
    uint64_t symfile_size;
};

struct jit_descriptor {
    uint32_t version;
    uint32_t action_flag;
    struct jit_code_entry *relevant_entry;
    struct jit_code_entry *first_entry;
};

static PyMutex jit_debug_mutex;

Py_EXPORTED_SYMBOL volatile struct jit_descriptor __jit_debug_descriptor = {
    1, JIT_NOACTION, NULL, NULL
};

Py_EXPORTED_SYMBOL void __attribute__((noinline))
__jit_debug_register_code(void)
{
    /* gdb's breakpoint; keep the call from being optimised away */
    __asm__ __volatile__("" ::: "memory");
}

static void
gdb_announce(struct jit_code_entry *entry, uint32_t action)
{
    __jit_debug_descriptor.relevant_entry = entry;
    __jit_debug_descriptor.action_flag = action;
    __jit_debug_register_code();
    __jit_debug_descriptor.action_flag = JIT_NOACTION;
    __jit_debug_descriptor.relevant_entry = NULL;
}

/* An ELF image for gdb of one unit: .text (and optional .text.cold), which
 * describe the code in this process's memory (SHT_NOBITS), function symbols,
 * and the unit's .eh_frame (using DW_EH_PE_absptr so FDE addresses are
 * position-independent).  Returns the entry, or NULL if there is no memory. */
struct jit_code_entry *
_PyJitOs_GdbRegister(const _PyJitCode *hot, const _PyJitCode *cold,
                     const _PyJitUnwindEntry *unwind, const char *name)
{
    int has_hot = hot != NULL && hot->start != NULL && hot->size > 0;
    int has_cold = cold != NULL && cold->start != NULL && cold->size > 0;
    if (!has_hot && !has_cold) {
        return NULL;
    }

    int split = has_hot && has_cold;
    const _PyJitCode *primary = has_hot ? hot : cold;

    enum {
        SH_NULL = 0,
        SH_TEXT = 1,
        SH_TEXT_COLD = 2,
        SH_EH_FRAME = 3,
        SH_SHSTRTAB = 4,
        SH_STRTAB = 5,
        SH_SYMTAB = 6,
        SH_NUM = 7,
    };
    static const char shstrtab[] =
        "\0.text\0.text.cold\0.eh_frame\0.shstrtab\0.strtab\0.symtab";
    const size_t sh_text = 1;
    const size_t sh_text_cold = sh_text + sizeof(".text");
    const size_t sh_eh_frame = sh_text_cold + sizeof(".text.cold");
    const size_t sh_shstrtab = sh_eh_frame + sizeof(".eh_frame");
    const size_t sh_strtab = sh_shstrtab + sizeof(".shstrtab");
    const size_t sh_symtab = sh_strtab + sizeof(".strtab");

    size_t name_len = strlen(name);
    size_t cold_name_off = 1 + name_len + 1;
    size_t strtab_size = split
        ? (cold_name_off + name_len + sizeof(".cold"))
        : (1 + name_len + 1);
    size_t nsyms = split ? 5 : 3;
    size_t symtab_size = nsyms * sizeof(Elf64_Sym);

    size_t frame_size = unwind->eh_frame_hot_size + unwind->eh_frame_cold_size + 4;

    size_t eh_off = _Py_SIZE_ROUND_UP(sizeof(Elf64_Ehdr), 16);
    size_t shstr_off = eh_off + frame_size;
    size_t str_off = shstr_off + sizeof(shstrtab);
    size_t sym_off = _Py_SIZE_ROUND_UP(str_off + strtab_size, 8);
    size_t sh_off = _Py_SIZE_ROUND_UP(sym_off + symtab_size, sizeof(Elf64_Shdr));
    size_t total_size = sh_off + SH_NUM * sizeof(Elf64_Shdr);

    struct jit_code_entry *entry = PyMem_RawCalloc(1, sizeof(*entry) + total_size);
    if (entry == NULL) {
        return NULL;
    }
    uint8_t *buf = (uint8_t *)(entry + 1);

    Elf64_Ehdr *ehdr = (Elf64_Ehdr *)buf;
    memcpy(ehdr->e_ident, ELFMAG, SELFMAG);
    ehdr->e_ident[EI_CLASS] = ELFCLASS64;
    ehdr->e_ident[EI_DATA] = ELFDATA2LSB;
    ehdr->e_ident[EI_VERSION] = EV_CURRENT;
    ehdr->e_ident[EI_OSABI] = ELFOSABI_NONE;
    ehdr->e_type = ET_DYN;
    ehdr->e_machine = _PyJitUnwind_Target.elf_machine;
    ehdr->e_version = EV_CURRENT;
    ehdr->e_shoff = sh_off;
    ehdr->e_ehsize = sizeof(Elf64_Ehdr);
    ehdr->e_shentsize = sizeof(Elf64_Shdr);
    ehdr->e_shnum = SH_NUM;
    ehdr->e_shstrndx = SH_SHSTRTAB;

    uint8_t *eh_dst = buf + eh_off;
    if (unwind->eh_frame_hot != NULL && unwind->eh_frame_hot_size > 0) {
        memcpy(eh_dst, unwind->eh_frame_hot, unwind->eh_frame_hot_size);
        eh_dst += unwind->eh_frame_hot_size;
    }
    if (unwind->eh_frame_cold != NULL && unwind->eh_frame_cold_size > 0) {
        memcpy(eh_dst, unwind->eh_frame_cold, unwind->eh_frame_cold_size);
        eh_dst += unwind->eh_frame_cold_size;
    }
    /* Trailing 4 zero bytes already zeroed by PyMem_RawCalloc. */

    memcpy(buf + shstr_off, shstrtab, sizeof(shstrtab));
    memcpy(buf + str_off + 1, name, name_len);
    if (split) {
        memcpy(buf + str_off + cold_name_off, name, name_len);
        memcpy(buf + str_off + cold_name_off + name_len, ".cold", sizeof(".cold"));
    }

    Elf64_Sym *syms = (Elf64_Sym *)(buf + sym_off);
    syms[1].st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION);
    syms[1].st_shndx = SH_TEXT;
    if (split) {
        syms[2].st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION);
        syms[2].st_shndx = SH_TEXT_COLD;
        syms[3].st_name = 1;
        syms[3].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[3].st_other = STV_DEFAULT;
        syms[3].st_shndx = SH_TEXT;
        syms[3].st_value = (Elf64_Addr)(uintptr_t)hot->start;
        syms[3].st_size = hot->size;
        syms[4].st_name = (Elf64_Word)cold_name_off;
        syms[4].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[4].st_other = STV_DEFAULT;
        syms[4].st_shndx = SH_TEXT_COLD;
        syms[4].st_value = (Elf64_Addr)(uintptr_t)cold->start;
        syms[4].st_size = cold->size;
    }
    else {
        syms[2].st_name = 1;
        syms[2].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[2].st_other = STV_DEFAULT;
        syms[2].st_shndx = SH_TEXT;
        syms[2].st_value = (Elf64_Addr)(uintptr_t)primary->start;
        syms[2].st_size = primary->size;
    }

    Elf64_Shdr *shdrs = (Elf64_Shdr *)(buf + sh_off);
    shdrs[SH_TEXT] = (Elf64_Shdr){
        .sh_name = sh_text, .sh_type = SHT_NOBITS,
        .sh_flags = SHF_ALLOC | SHF_EXECINSTR,
        .sh_addr = (Elf64_Addr)(uintptr_t)primary->start,
        .sh_size = primary->size,
        .sh_addralign = 16};
    if (split) {
        shdrs[SH_TEXT_COLD] = (Elf64_Shdr){
            .sh_name = sh_text_cold, .sh_type = SHT_NOBITS,
            .sh_flags = SHF_ALLOC | SHF_EXECINSTR,
            .sh_addr = (Elf64_Addr)(uintptr_t)cold->start,
            .sh_size = cold->size,
            .sh_addralign = 16};
    }
    shdrs[SH_EH_FRAME] = (Elf64_Shdr){
        .sh_name = sh_eh_frame, .sh_type = SHT_PROGBITS, .sh_flags = SHF_ALLOC,
        .sh_addr = (Elf64_Addr)(uintptr_t)(buf + eh_off),
        .sh_offset = eh_off, .sh_size = frame_size, .sh_addralign = 8};
    shdrs[SH_SHSTRTAB] = (Elf64_Shdr){
        .sh_name = sh_shstrtab, .sh_type = SHT_STRTAB,
        .sh_offset = shstr_off, .sh_size = sizeof(shstrtab), .sh_addralign = 1};
    shdrs[SH_STRTAB] = (Elf64_Shdr){
        .sh_name = sh_strtab, .sh_type = SHT_STRTAB,
        .sh_offset = str_off, .sh_size = strtab_size, .sh_addralign = 1};
    shdrs[SH_SYMTAB] = (Elf64_Shdr){
        .sh_name = sh_symtab, .sh_type = SHT_SYMTAB,
        .sh_offset = sym_off, .sh_size = symtab_size,
        .sh_link = SH_STRTAB, .sh_info = split ? 3 : 2,
        .sh_addralign = 8, .sh_entsize = sizeof(Elf64_Sym)};

    entry->symfile_addr = (const char *)buf;
    entry->symfile_size = total_size;
    PyMutex_Lock(&jit_debug_mutex);
    entry->next = __jit_debug_descriptor.first_entry;
    if (entry->next != NULL) {
        entry->next->prev = entry;
    }
    __jit_debug_descriptor.first_entry = entry;
    gdb_announce(entry, JIT_REGISTER_FN);
    PyMutex_Unlock(&jit_debug_mutex);
    return entry;
}

void
_PyJitOs_GdbDeregister(struct jit_code_entry *entry)
{
    PyMutex_Lock(&jit_debug_mutex);
    if (entry->prev != NULL) {
        entry->prev->next = entry->next;
    }
    else {
        __jit_debug_descriptor.first_entry = entry->next;
    }
    if (entry->next != NULL) {
        entry->next->prev = entry->prev;
    }
    gdb_announce(entry, JIT_UNREGISTER_FN);
    PyMutex_Unlock(&jit_debug_mutex);
    PyMem_RawFree(entry);
}

void
_PyJitOs_GdbAfterForkChild(void)
{
    /* Another thread may have held the lock at fork(); only this thread
     * runs in the child, and it is not inside a registration. */
    jit_debug_mutex = (PyMutex){0};
}

#endif  /* _PY_JIT_SUPPORTED */
