/*
 * DWARF CIE/FDE serialization and platform unwind/gdb registration for
 * compiled JIT units and perf trampolines.
 *
 * _PyJitUnwind_Build() encodes _PyJitAsm CFI rows into heap .eh_frame
 * buffers using _PyJitUnwind_Target (from target/) and DW_EH_PE_absptr
 * code ranges; _PyJitUnwind_Register() and _PyJitUnwind_Deregister()
 * dispatch OS hooks in core/platform.h.
 *
 * Every writer checks remaining buffer capacity before writing, sets
 * u->overflow on truncation, and frees partial buffers on failure.
 */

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

/* Emit a CIE using the active backend's _PyJitUnwind_Target descriptor and
 * the given FDE pointer encoding. */
static void
write_cie(_PyJitUnwind *u, uint8_t fde_ptr_enc)
{
    const _PyJitUnwindTarget *t = &_PyJitUnwind_Target;
    uint8_t *cie = u->p;
    put_u32(u, 0);                          // length, set below
    put_u32(u, 0);                          // CIE id
    put_u8(u, 1);                           // version
    put_u8(u, 'z');                         // augmentation "zR": data follows
    put_u8(u, 'R');                         // and holds the FDE pointer encoding
    put_u8(u, 0);
    put_uleb128(u, t->code_align_factor);   // code alignment factor
    put_sleb128(u, -(int32_t)sizeof(uintptr_t));    // data alignment factor
    put_u8(u, t->ra_reg);                   // return address column
    put_uleb128(u, 1);                      // augmentation data length
    put_u8(u, fde_ptr_enc);
    /* The rules at a function's first instruction */
    put_u8(u, DWRF_CFA_def_cfa);
    put_uleb128(u, t->sp_reg);
    put_uleb128(u, t->initial_cfa_offset);
    if (t->ra_saved_offset_words != 0) {
        assert(t->ra_reg < 0x40);
        put_u8(u, (uint8_t)(DWRF_CFA_offset | t->ra_reg));
        put_uleb128(u, t->ra_saved_offset_words);
    }
    pad(u);
    close_entry(u, cie);
}

void
_PyJitUnwind_Begin(_PyJitUnwind *u, uint8_t *buffer, size_t buffer_size,
                   size_t code_size)
{
    u->start = u->p = buffer;
    u->end = buffer + buffer_size;
    u->fde = NULL;
    u->overflow = 0;

    write_cie(u, DWRF_EH_PE_pcrel | DWRF_EH_PE_sdata4);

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

void
_PyJitUnwind_NegateRaState(_PyJitUnwind *u)
{
    put_u8(u, DWRF_CFA_AARCH64_negate_ra_state);
}

size_t
_PyJitUnwind_End(_PyJitUnwind *u)
{
    pad(u);
    close_entry(u, u->fde);
    return u->overflow ? 0 : (size_t)(u->p - u->start);
}

#endif  // perf trampoline or JIT

#ifdef _PY_JIT_SUPPORTED

#include "jit_asm.h"         // _PyJitAsm, _PyJitCfiRow, _PyJitTarget_DwarfReg
#include "platform.h"        // _PyJitOs_*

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

    uint8_t *cie = u->p;
    write_cie(u, DWRF_EH_PE_absptr);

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
        uint32_t delta = row->at - at;
        assert(delta % _PyJitUnwind_Target.code_align_factor == 0);
        _PyJitUnwind_Advance(&u, delta / _PyJitUnwind_Target.code_align_factor);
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

void
_PyJitUnwind_Register(_PyJitUnwindEntry *entry, const _PyJitCode *hot_code,
                      const _PyJitCode *cold_code, const char *name)
{
    if (entry->eh_frame_hot != NULL) {
        _PyJitOs_RegisterEhFrame(entry->eh_frame_hot);
    }
    if (entry->eh_frame_cold != NULL) {
        _PyJitOs_RegisterEhFrame(entry->eh_frame_cold);
    }
    entry->gdb = _PyJitOs_GdbRegister(hot_code, cold_code, entry, name);
}

void
_PyJitUnwind_Deregister(_PyJitUnwindEntry *entry)
{
    if (entry->gdb != NULL) {
        _PyJitOs_GdbDeregister((struct jit_code_entry *)entry->gdb);
    }
    if (entry->eh_frame_cold != NULL) {
        _PyJitOs_DeregisterEhFrame(entry->eh_frame_cold);
    }
    if (entry->eh_frame_hot != NULL) {
        _PyJitOs_DeregisterEhFrame(entry->eh_frame_hot);
    }
    PyMem_RawFree(entry->eh_frame);
    *entry = (_PyJitUnwindEntry){0};
}

void
_PyJitUnwind_AfterFork_Child(void)
{
    _PyJitOs_GdbAfterForkChild();
}

#endif  // _PY_JIT_SUPPORTED
