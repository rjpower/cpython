/* The baseline JIT's stencil image (Include/internal/pycore_jit_support.h):
 * the table of stencils and the support image that Tools/jit/stencils.py
 * writes (Python/generated_jit_stencils.h), the support image's copy in the
 * JIT's code region with its PLT, and the patching of holes.  Units
 * (Python/jit.c) and traces (Python/trace_x64.c) share it: both call C
 * through the image's PLT when a rel32 does not reach. */

#include "Python.h"
#include "pycore_jit_support.h"

#ifdef _PY_JIT_SUPPORTED

#include "pycore_ir.h"              // IR_NUM_HANDLERS
#include "pycore_jit_unwind.h"
#include "pycore_rop_metadata.h"    // ROP_HANDLER_*, the stencil table's indices
#include "generated_jit_stencils.h" // _PyJit_Stencils, the support image

const _PyJitStencil *const _PyJit_StencilTable = _PyJit_Stencils;

/* The call or jump rel32 whose field is at p: e8, e9 or 0f 8x before it */
static int
is_branch_at(const uint8_t *p)
{
    return p[-1] == 0xE8 || p[-1] == 0xE9 || (p[-2] == 0x0F && (p[-1] & 0xF0) == 0x80);
}

/* Write hole h of a part copied to base, bound to S.  Returns -1 if a rel32
 * does not reach or an immediate does not fit. */
int
_PyJit_PatchHole(uint8_t *base, const _PyJitHole *h, uintptr_t S)
{
    uint8_t *at = base + h->offset;
    int64_t value;
    switch (h->patch) {
        case _PyJit_PATCH_REL32:
            value = (int64_t)(S - (uintptr_t)at) + h->addend;
            if (value != (int32_t)value) {
                return -1;
            }
            break;
        case _PyJit_PATCH_VALUE32:
            value = (int32_t)(uint32_t)(S + (uintptr_t)(intptr_t)h->addend - (uintptr_t)at);
            break;
        case _PyJit_PATCH_IMM32:
            value = (int64_t)S;
            if (value != (int32_t)value) {
                return -1;
            }
            break;
        case _PyJit_PATCH_HOME32:
            value = (int64_t)S * (int64_t)sizeof(PyValue) + h->addend;
            if (value != (int32_t)value) {
                return -1;
            }
            break;
        case _PyJit_PATCH_ABS64: {
            uint64_t v = (uint64_t)S + (uint64_t)(int64_t)h->addend;
            memcpy(at, &v, sizeof(v));
            return 0;
        }
        default:
            Py_UNREACHABLE();
    }
    int32_t v32 = (int32_t)value;
    memcpy(at, &v32, sizeof(v32));
    return 0;
}

/* The support image of the stencils, copied once per process into the JIT's
 * region (_PyJitSupport_Init()), so that every copy reaches it by rel32, and the
 * thread-local offsets of the TPOFF holes */
static struct {
    PyMutex lock;
    int state;                      // 0 not tried, 1 ready, -1 failed
    _PyJitCode code;
    _PyJitUnwindEntry unwind;
    intptr_t tpoff[_PyJit_STENCIL_TLS_COUNT + 1];
} support;

/* The thread pointer, which the TPOFF holes count from */
static uintptr_t
thread_pointer(void)
{
    uintptr_t tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    return tp;
}

/* The address of PLT entry of symbol, or 0 if the image has none */
uintptr_t
_PyJitSupport_PltEntry(uint16_t symbol)
{
    int32_t at = _PyJit_StencilPlt[symbol];
    return at < 0 ? 0 : (uintptr_t)support.code.start + (uintptr_t)at;
}

/* Bind an EXTERN hole of a part at base: the symbol, or for a call or a jump
 * that does not reach it, the symbol's PLT entry.  Returns -1 if neither
 * reaches; *via_plt counts the PLT's uses. */
int
_PyJit_PatchExtern(uint8_t *base, const _PyJitHole *h, uint64_t *via_plt)
{
    uintptr_t S = (uintptr_t)_PyJit_StencilSymbols[h->symbol];
    if (_PyJit_PatchHole(base, h, S) == 0) {
        return 0;
    }
    uintptr_t plt = _PyJitSupport_PltEntry(h->symbol);
    if (h->patch != _PyJit_PATCH_REL32 || plt == 0 || !is_branch_at(base + h->offset)) {
        return -1;
    }
    (*via_plt)++;
    return _PyJit_PatchHole(base, h, plt);
}

/* One part's rows of call frame information, from the stencil's own, at
 * offset base of the code, up to limit bytes of it (a trimmed copy).  Each
 * part's rows start from the CIE's rule; the registers that the parts
 * before left saved are restored first.  saved is the set of those, by
 * DWARF number. */
void
_PyJit_PartRows(_PyJitUnwind *u, size_t *at, uint32_t *saved, size_t base,
          const _PyJitPart *part, uint32_t limit)
{
    if (part->ncfa == 0) {
        return;
    }
    assert(base >= *at);
    _PyJitUnwind_Advance(u, (uint32_t)(base - *at));
    *at = base;
    for (unsigned reg = 0; reg < 32; reg++) {
        /* The return address's rule is the CIE's, which the part restates */
        if (reg != DWRF_REG_RA && (*saved & (1u << reg))) {
            _PyJitUnwind_Restore(u, reg);
        }
    }
    *saved = 0;
    for (uint16_t k = 0; k < part->ncfa; k++) {
        const _PyJitCfaOp *op = &part->cfa[k];
        if (op->pc >= limit) {
            break;
        }
        _PyJitUnwind_Advance(u, (uint32_t)(base + op->pc - *at));
        *at = base + op->pc;
        switch (op->op) {
            case DWRF_CFA_def_cfa:
                _PyJitUnwind_DefCfa(u, op->reg, (uint32_t)op->value);
                break;
            case DWRF_CFA_def_cfa_register:
                _PyJitUnwind_DefCfaRegister(u, op->reg);
                break;
            case DWRF_CFA_def_cfa_offset:
                _PyJitUnwind_DefCfaOffset(u, (uint32_t)op->value);
                break;
            case DWRF_CFA_offset:
                _PyJitUnwind_Offset(u, op->reg, (uint32_t)(-op->value / 8));
                *saved |= 1u << op->reg;
                break;
            case DWRF_CFA_restore:
                _PyJitUnwind_Restore(u, op->reg);
                *saved &= ~(1u << op->reg);
                break;
            case 0x0A:
                _PyJitUnwind_RememberState(u);
                break;
            case 0x0B:
                _PyJitUnwind_RestoreState(u);
                break;
            default:
                Py_UNREACHABLE();
        }
    }
}

/* The bytes of a frame for parts with ncfa ops in all */
size_t
_PyJit_FrameBound(size_t nparts, size_t ncfa)
{
    return 128 + nparts * 24 + ncfa * 16;
}

static int
support_init_locked(void)
{
    const _PyJitPart *part = &_PyJit_SupportPart;
    size_t frame_offset = _Py_SIZE_ROUND_UP(part->size, 8);
    size_t bound = _PyJit_FrameBound(1, part->ncfa);
    uint8_t *frame = PyMem_RawMalloc(bound);
    if (frame == NULL) {
        return -1;
    }
    _PyJitUnwind u;
    size_t at = 0;
    uint32_t saved = 0;
    _PyJitUnwind_Begin(&u, frame, part->size);
    _PyJit_PartRows(&u, &at, &saved, 0, part, part->size);
    _PyJitUnwind_End(&u);
    size_t frame_size = _PyJitUnwind_Terminate(&u);
    assert(frame_size <= bound);
    if (_PyJitMemory_Alloc(frame_offset + frame_size, &support.code) < 0) {
        PyMem_RawFree(frame);
        return -1;
    }
    uint8_t *base = support.code.start;
    memcpy(base, part->bytes, part->size);
    memcpy(base + frame_offset, frame, frame_size);
    PyMem_RawFree(frame);
    uintptr_t tp = thread_pointer();
    for (int i = 0; i < _PyJit_STENCIL_TLS_COUNT; i++) {
        support.tpoff[i] = (intptr_t)((uintptr_t)_PyJit_StencilTls(i) - tp);
    }
    uint64_t via_plt = 0;
    for (int k = 0; k < _PyJit_SUPPORT_HOLES; k++) {
        const _PyJitHole *h = &_PyJit_SupportHoles[k];
        int rc;
        if (h->kind == _PyJit_HOLE_EXTERN) {
            rc = _PyJit_PatchExtern(base, h, &via_plt);
        }
        else if (h->kind == _PyJit_HOLE_SUPPORT) {
            /* A load of a GOT slot of the image itself (clang's support
             * functions keep some) */
            rc = _PyJit_PatchHole(base, h, (uintptr_t)base);
        }
        else {
            assert(h->kind == _PyJit_HOLE_TPOFF);
            rc = _PyJit_PatchHole(base, h, (uintptr_t)support.tpoff[h->symbol]);
        }
        if (rc < 0) {
            _PyJitMemory_Free(&support.code);
            return -1;
        }
    }
    if (_PyJitMemory_Seal(&support.code) < 0) {
        _PyJitMemory_Free(&support.code);
        return -1;
    }
    _PyJitUnwind_Register(&support.unwind, &support.code, frame_offset,
                          "py::jit:support");
    return 0;
}

/* Copy the support image, once per process; returns 0 when it is there */
int
_PyJitSupport_Init(void)
{
    PyMutex_Lock(&support.lock);
    if (support.state == 0) {
        support.state = support_init_locked() == 0 ? 1 : -1;
    }
    int ok = support.state;
    PyMutex_Unlock(&support.lock);
    return ok > 0 ? 0 : -1;
}

uintptr_t
_PyJitSupport_Base(void)
{
    return (uintptr_t)support.code.start;
}

intptr_t
_PyJitSupport_Tpoff(int i)
{
    return support.tpoff[i];
}

#endif  // _PY_JIT_SUPPORTED
