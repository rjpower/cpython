/* DWARF call frame information for generated code, and its registration
 * with libgcc's unwinder (Include/internal/pycore_jit_unwind.h). */

#include "Python.h"
#include "pycore_jit_unwind.h"

#if defined(PY_HAVE_PERF_TRAMPOLINE) || defined(_PY_JIT_SUPPORTED)

#include <string.h>

static void
put_u8(_PyJitUnwind *u, uint8_t x)
{
    if (u->overflow || (u->end != NULL && u->p >= u->end)) {
        u->overflow = 1;
        return;
    }
    *u->p++ = x;
}

static void
put_u16(_PyJitUnwind *u, uint16_t x)
{
    if (u->overflow || (u->end != NULL && (size_t)(u->end - u->p) < sizeof(x))) {
        u->overflow = 1;
        return;
    }
    memcpy(u->p, &x, sizeof(x));
    u->p += sizeof(x);
}

static void
put_u32(_PyJitUnwind *u, uint32_t x)
{
    if (u->overflow || (u->end != NULL && (size_t)(u->end - u->p) < sizeof(x))) {
        u->overflow = 1;
        return;
    }
    memcpy(u->p, &x, sizeof(x));
    u->p += sizeof(x);
}

#ifdef _PY_JIT_SUPPORTED
static void
put_u64(_PyJitUnwind *u, uint64_t x)
{
    if (u->overflow || (u->end != NULL && (size_t)(u->end - u->p) < sizeof(x))) {
        u->overflow = 1;
        return;
    }
    memcpy(u->p, &x, sizeof(x));
    u->p += sizeof(x);
}
#endif

/* ULEB128: seven bits at a time, low first, with the continuation bit set
 * on all but the last byte. */
static void
put_uleb128(_PyJitUnwind *u, uint32_t v)
{
    for (; v >= 0x80; v >>= 7) {
        put_u8(u, (uint8_t)((v & 0x7f) | 0x80));
    }
    put_u8(u, (uint8_t)v);
}

static void
put_sleb128(_PyJitUnwind *u, int32_t v)
{
    for (; (uint32_t)(v + 0x40) >= 0x80; v >>= 7) {
        put_u8(u, (uint8_t)((v & 0x7f) | 0x80));
    }
    put_u8(u, (uint8_t)(v & 0x7f));
}

/* Pad with DW_CFA_nop to a multiple of the pointer size from the frame's
 * start. */
static void
pad(_PyJitUnwind *u)
{
    while (!u->overflow && (size_t)(u->p - u->start) % sizeof(uintptr_t) != 0) {
        put_u8(u, DWRF_CFA_nop);
    }
}

/* Close the entry whose length field is at `length`. */
static void
close_entry(_PyJitUnwind *u, uint8_t *length)
{
    if (u->overflow || length == NULL) {
        return;
    }
    uint32_t size = (uint32_t)((u->p - length) - 4);
    memcpy(length, &size, sizeof(size));
}

void
_PyJitUnwind_Begin(_PyJitUnwind *u, uint8_t *buffer, size_t buffer_size,
                   size_t code_size)
{
    u->start = u->p = buffer;
    u->end = buffer + buffer_size;
    u->fde = NULL;
    u->overflow = 0;

    /* The CIE */
    uint8_t *cie = u->p;
    put_u32(u, 0);                          // length, set below
    put_u32(u, 0);                          // CIE id
    put_u8(u, 1);                           // version
    put_u8(u, 'z');                         // augmentation "zR": data follows
    put_u8(u, 'R');                         // and holds the FDE pointer encoding
    put_u8(u, 0);
#ifdef __x86_64__
    put_uleb128(u, 1);                      // code alignment factor
#else
    put_uleb128(u, 4);                      // one instruction
#endif
    put_sleb128(u, -(int32_t)sizeof(uintptr_t));    // data alignment factor
    put_u8(u, DWRF_REG_RA);                 // return address column
    put_uleb128(u, 1);                      // augmentation data length
    put_u8(u, DWRF_EH_PE_pcrel | DWRF_EH_PE_sdata4);
    /* The rules at a function's first instruction */
    put_u8(u, DWRF_CFA_def_cfa);
    put_uleb128(u, DWRF_REG_SP);
#ifdef __x86_64__
    put_uleb128(u, sizeof(uintptr_t));      // CFA = rsp + 8, over the return address
    put_u8(u, DWRF_CFA_offset | DWRF_REG_RA);
    put_uleb128(u, 1);                      // at CFA - 8
#else
    put_uleb128(u, 0);                      // the return address is in the link register
#endif
    pad(u);
    close_entry(u, cie);

    /* The FDE */
    u->fde = u->p;
    put_u32(u, 0);                          // length, set by End
    put_u32(u, (uint32_t)(u->p - u->start));    // back to the CIE
    /* The code starts at the frame's offset 0 - round8(code_size) */
    int32_t code_to_frame = (int32_t)_Py_SIZE_ROUND_UP(code_size, 8);
    put_u32(u, (uint32_t)-(code_to_frame + (int32_t)(u->p - u->start)));
    put_u32(u, (uint32_t)code_size);        // the code's range
    put_uleb128(u, 0);                      // augmentation data length
}

void
_PyJitUnwind_Advance(_PyJitUnwind *u, uint32_t delta)
{
    if (delta == 0) {
        return;
    }
    if (delta < 0x40) {
        put_u8(u, (uint8_t)(DWRF_CFA_advance_loc | delta));
    }
    else if (delta < 0x100) {
        put_u8(u, 0x02);                    // DW_CFA_advance_loc1
        put_u8(u, (uint8_t)delta);
    }
    else if (delta < 0x10000) {
        put_u8(u, 0x03);                    // DW_CFA_advance_loc2
        put_u16(u, (uint16_t)delta);
    }
    else {
        put_u8(u, 0x04);                    // DW_CFA_advance_loc4
        put_u32(u, delta);
    }
}

void
_PyJitUnwind_DefCfa(_PyJitUnwind *u, unsigned reg, uint32_t offset)
{
    put_u8(u, DWRF_CFA_def_cfa);
    put_uleb128(u, reg);
    put_uleb128(u, offset);
}

void
_PyJitUnwind_DefCfaOffset(_PyJitUnwind *u, uint32_t offset)
{
    put_u8(u, DWRF_CFA_def_cfa_offset);
    put_uleb128(u, offset);
}

void
_PyJitUnwind_DefCfaRegister(_PyJitUnwind *u, unsigned reg)
{
    put_u8(u, DWRF_CFA_def_cfa_register);
    put_uleb128(u, reg);
}

void
_PyJitUnwind_Offset(_PyJitUnwind *u, unsigned reg, uint32_t words)
{
    assert(reg < 0x40);
    put_u8(u, (uint8_t)(DWRF_CFA_offset | reg));
    put_uleb128(u, words);
}

void
_PyJitUnwind_Restore(_PyJitUnwind *u, unsigned reg)
{
    assert(reg < 0x40);
    put_u8(u, (uint8_t)(DWRF_CFA_restore | reg));
}

void
_PyJitUnwind_RememberState(_PyJitUnwind *u)
{
    put_u8(u, 0x0a);                        // DW_CFA_remember_state
}

void
_PyJitUnwind_RestoreState(_PyJitUnwind *u)
{
    put_u8(u, 0x0b);                        // DW_CFA_restore_state
}

#if defined(__aarch64__)
void
_PyJitUnwind_NegateRaState(_PyJitUnwind *u)
{
    put_u8(u, DWRF_CFA_AARCH64_negate_ra_state);
}
#endif

size_t
_PyJitUnwind_End(_PyJitUnwind *u)
{
    pad(u);
    close_entry(u, u->fde);
    return u->overflow ? 0 : (size_t)(u->p - u->start);
}

#endif  // perf trampoline or JIT

#ifdef _PY_JIT_SUPPORTED

#include "pycore_lock.h"            // PyMutex
#include "pycore_jit_asm.h"         // _PyJitAsm, _PyJitCfiRow, _PyJitTarget_DwarfReg

#include <elf.h>

/* libgcc exports these, but not every distribution's headers declare them. */
extern void __register_frame(const void *);
extern void __deregister_frame(const void *);

size_t
_PyJitUnwind_Terminate(_PyJitUnwind *u)
{
    put_u32(u, 0);
    return u->overflow ? 0 : (size_t)(u->p - u->start);
}

/* Begin a CIE+FDE using DW_EH_PE_absptr so the .eh_frame can live in heap
 * memory arbitrarily far from the JIT code reservation. */
static void
unwind_begin_abs(_PyJitUnwind *u, uint8_t *buffer, size_t buffer_size,
                 const uint8_t *code_start, size_t code_size)
{
    u->start = u->p = buffer;
    u->end = buffer + buffer_size;
    u->fde = NULL;
    u->overflow = 0;

    /* The CIE */
    uint8_t *cie = u->p;
    put_u32(u, 0);                          // length, set below
    put_u32(u, 0);                          // CIE id
    put_u8(u, 1);                           // version
    put_u8(u, 'z');                         // augmentation "zR": data follows
    put_u8(u, 'R');                         // and holds the FDE pointer encoding
    put_u8(u, 0);
#ifdef __x86_64__
    put_uleb128(u, 1);                      // code alignment factor
#else
    put_uleb128(u, 4);                      // one instruction
#endif
    put_sleb128(u, -(int32_t)sizeof(uintptr_t));    // data alignment factor
    put_u8(u, DWRF_REG_RA);                 // return address column
    put_uleb128(u, 1);                      // augmentation data length
    put_u8(u, DWRF_EH_PE_absptr);           // absolute pointer encoding (8B)
    /* The rules at a function's first instruction */
    put_u8(u, DWRF_CFA_def_cfa);
    put_uleb128(u, DWRF_REG_SP);
#ifdef __x86_64__
    put_uleb128(u, sizeof(uintptr_t));      // CFA = rsp + 8, over the return address
    put_u8(u, DWRF_CFA_offset | DWRF_REG_RA);
    put_uleb128(u, 1);                      // at CFA - 8
#else
    put_uleb128(u, 0);                      // the return address is in the link register
#endif
    pad(u);
    close_entry(u, cie);

    /* The FDE */
    u->fde = u->p;
    put_u32(u, 0);                          // length, set by End
    put_u32(u, (uint32_t)(u->p - cie));     // back to the CIE
    put_u64(u, (uint64_t)(uintptr_t)code_start);
    put_u64(u, (uint64_t)code_size);
    put_uleb128(u, 0);                      // augmentation data length
}

/* Write an unteminated CIE+FDE (multiple of 8 bytes) for one section (hot or
 * cold).  Returns bytes written (excluding any terminator), or 0 on overflow. */
static size_t
write_section_frame(const _PyJitAsm *a, int is_cold,
                    const uint8_t *code_start, size_t code_size,
                    uint8_t *buffer, size_t buffer_size)
{
    _PyJitUnwind u;
    unwind_begin_abs(&u, buffer, buffer_size, code_start, code_size);
    uint32_t at = 0;
    for (int i = 0; i < a->ncfi; i++) {
        const _PyJitCfiRow *row = &a->cfi[i];
        if (row->is_cold != is_cold) {
            continue;
        }
        assert(row->at >= at);
        _PyJitUnwind_Advance(&u, row->at - at);
        at = row->at;
        switch (row->op) {
            case _PyJIT_CFI_OFFSET_CFA:
                _PyJitUnwind_DefCfaOffset(&u, row->value);
                break;
            case _PyJIT_CFI_SAVED:
                _PyJitUnwind_Offset(&u, _PyJitTarget_DwarfReg(row->cls, row->reg),
                                    row->value);
                break;
            case _PyJIT_CFI_REMEMBER:
                _PyJitUnwind_RememberState(&u);
                break;
            case _PyJIT_CFI_RESTORE:
                _PyJitUnwind_RestoreState(&u);
                break;
            case _PyJIT_CFI_DEF_CFA:
                _PyJitUnwind_DefCfa(&u, _PyJitTarget_DwarfReg(row->cls, row->reg),
                                    row->value);
                break;
        }
    }
    return _PyJitUnwind_End(&u);
}

int
_PyJitUnwind_Build(const _PyJitAsm *a, const _PyJitCode *hot_code,
                   const _PyJitCode *cold_code, _PyJitUnwindEntry *entry)
{
    *entry = (_PyJitUnwindEntry){0};
    int has_hot = hot_code != NULL && hot_code->start != NULL && hot_code->size > 0;
    int has_cold = cold_code != NULL && cold_code->start != NULL && cold_code->size > 0;
    if (!has_hot && !has_cold) {
        return 0;
    }

    size_t eh_bound = 512 + (size_t)a->ncfi * 16;
    uint8_t *buf = PyMem_RawMalloc(eh_bound);
    if (buf == NULL) {
        return -1;
    }

    size_t pos = 0;
    size_t hot_off = 0, hot_sz = 0;
    size_t cold_off = 0, cold_sz = 0;

    if (has_hot) {
        hot_off = pos;
        hot_sz = write_section_frame(a, 0, hot_code->start, hot_code->size,
                                     buf + pos, eh_bound - pos);
        if (hot_sz == 0 || pos + hot_sz + 8 > eh_bound) {
            assert(0 && "JIT hot unwind frame buffer overflow");
            PyMem_RawFree(buf);
            return -1;
        }
        pos += hot_sz;
        /* 4-byte zero terminator for libgcc; if cold follows, pad 8 bytes so
         * the cold CIE starts 8-byte aligned. */
        size_t term_pad = has_cold ? 8 : 4;
        memset(buf + pos, 0, term_pad);
        pos += term_pad;
    }

    if (has_cold) {
        cold_off = pos;
        cold_sz = write_section_frame(a, 1, cold_code->start, cold_code->size,
                                      buf + pos, eh_bound - pos);
        if (cold_sz == 0 || pos + cold_sz + 4 > eh_bound) {
            assert(0 && "JIT cold unwind frame buffer overflow");
            PyMem_RawFree(buf);
            return -1;
        }
        pos += cold_sz;
        memset(buf + pos, 0, 4);
        pos += 4;
    }

    uint8_t *shrunk = PyMem_RawRealloc(buf, pos);
    if (shrunk != NULL) {
        buf = shrunk;
    }
    entry->eh_frame = buf;
    if (has_hot) {
        entry->eh_frame_hot = buf + hot_off;
        entry->eh_frame_hot_size = hot_sz;
    }
    if (has_cold) {
        entry->eh_frame_cold = buf + cold_off;
        entry->eh_frame_cold_size = cold_sz;
    }
    return 0;
}

void
_PyJitUnwind_FreeBuf(_PyJitUnwindEntry *entry)
{
    if (entry != NULL) {
        PyMem_RawFree(entry->eh_frame);
        *entry = (_PyJitUnwindEntry){0};
    }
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
static struct jit_code_entry *
gdb_register(const _PyJitCode *hot_code, const _PyJitCode *cold_code,
             const _PyJitUnwindEntry *unwind, const char *name)
{
    int has_hot = hot_code != NULL && hot_code->start != NULL && hot_code->size > 0;
    int has_cold = cold_code != NULL && cold_code->start != NULL && cold_code->size > 0;
    if (!has_hot && !has_cold) {
        return NULL;
    }

    int split = has_hot && has_cold;
    const _PyJitCode *primary = has_hot ? hot_code : cold_code;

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
#if defined(__x86_64__)
    ehdr->e_machine = EM_X86_64;
#elif defined(__aarch64__)
    ehdr->e_machine = EM_AARCH64;
#else
#  error "Unsupported target architecture for ELF unwind image"
#endif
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
        syms[3].st_value = (Elf64_Addr)(uintptr_t)hot_code->start;
        syms[3].st_size = hot_code->size;
        syms[4].st_name = (Elf64_Word)cold_name_off;
        syms[4].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[4].st_other = STV_DEFAULT;
        syms[4].st_shndx = SH_TEXT_COLD;
        syms[4].st_value = (Elf64_Addr)(uintptr_t)cold_code->start;
        syms[4].st_size = cold_code->size;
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
            .sh_addr = (Elf64_Addr)(uintptr_t)cold_code->start,
            .sh_size = cold_code->size,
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

static void
gdb_deregister(struct jit_code_entry *entry)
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
_PyJitUnwind_Register(_PyJitUnwindEntry *entry, const _PyJitCode *hot_code,
                      const _PyJitCode *cold_code, const char *name)
{
    if (entry->eh_frame_hot != NULL) {
        __register_frame(entry->eh_frame_hot);
    }
    if (entry->eh_frame_cold != NULL) {
        __register_frame(entry->eh_frame_cold);
    }
    entry->gdb = gdb_register(hot_code, cold_code, entry, name);
}

void
_PyJitUnwind_Deregister(_PyJitUnwindEntry *entry)
{
    if (entry->gdb != NULL) {
        gdb_deregister(entry->gdb);
    }
    if (entry->eh_frame_cold != NULL) {
        __deregister_frame(entry->eh_frame_cold);
    }
    if (entry->eh_frame_hot != NULL) {
        __deregister_frame(entry->eh_frame_hot);
    }
    PyMem_RawFree(entry->eh_frame);
    *entry = (_PyJitUnwindEntry){0};
}

void
_PyJitUnwind_AfterFork_Child(void)
{
    /* Another thread may have held the lock at fork(); only this thread
     * runs in the child, and it is not inside a registration. */
    jit_debug_mutex = (PyMutex){0};
}

#endif  // _PY_JIT_SUPPORTED
