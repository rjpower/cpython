/* Layer A: tier-agnostic JIT assembler buffer, label/fixup/CFI management,
 * and unified W^X code placement (Include/internal/pycore_jit_asm.h). */

#include "Python.h"
#include "pycore_jit_asm.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdarg.h>
#include <string.h>

void
_PyJitAsm_Error(_PyJitAsm *a, const char *format, ...)
{
    if (a->failed) {
        return;
    }
    a->failed = 1;
    if (a->msg != NULL && a->msg_size > 0) {
        va_list va;
        va_start(va, format);
        PyOS_vsnprintf(a->msg, a->msg_size, format, va);
        va_end(va);
    }
}

int
_PyJitAsm_Grow(_PyJitAsm *a, void **items, int *cap, int len, size_t size)
{
    if (len < *cap) {
        return 0;
    }
    int want = *cap ? *cap * 2 : 32;
    void *more = _PyTraceZone_Grow(a->zone, *items, (size_t)*cap * size,
                                   (size_t)want * size);
    if (more == NULL) {
        _PyJitAsm_Error(a, "out of memory");
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
}

void
_PyJitAsm_GrowCode(_PyJitAsm *a)
{
    uint32_t want = a->cap ? a->cap * 2 : 4096;
    uint8_t *more = _PyTraceZone_Grow(a->zone, a->code, a->cap, want);
    if (more == NULL) {
        _PyJitAsm_Error(a, "out of memory");
        a->len = 0;
        return;
    }
    a->code = more;
    a->cap = want;
}

int
_PyJitAsm_Label(_PyJitAsm *a)
{
    if (_PyJitAsm_Grow(a, (void **)&a->labels, &a->labels_cap, a->nlabels,
                       sizeof(uint32_t)) < 0) {
        return 0;
    }
    a->labels[a->nlabels] = UINT32_MAX;
    return a->nlabels++;
}

void
_PyJitAsm_Fixup(_PyJitAsm *a, int label, uintptr_t target)
{
    if (_PyJitAsm_Grow(a, (void **)&a->fixups, &a->fixups_cap, a->nfixups,
                       sizeof(_PyJitFixup)) == 0) {
        a->fixups[a->nfixups++] = (_PyJitFixup){a->len, label, target};
    }
}

void
_PyJitAsm_Cfi(_PyJitAsm *a, uint8_t op, uint8_t cls, uint8_t reg, uint32_t value)
{
    if (_PyJitAsm_Grow(a, (void **)&a->cfi, &a->cfi_cap, a->ncfi,
                       sizeof(_PyJitCfiRow)) == 0) {
        a->cfi[a->ncfi++] = (_PyJitCfiRow){a->len, op, cls, reg, value};
    }
}

int
_PyJitAsm_Place(_PyJitAsm *a, const _PyJitPlaceOpts *opts,
                _PyJitCode *out_code, size_t *out_frame_offset)
{
    if (a->failed || a->len == 0) {
        return -1;
    }
    size_t extra_bytes = opts != NULL ? opts->extra_bytes : 0;
    int with_unwind = opts != NULL ? opts->with_unwind : 0;

    size_t extra_off = _Py_SIZE_ROUND_UP(a->len, 8);
    size_t code_span = extra_bytes ? extra_off + extra_bytes : a->len;
    size_t frame_offset = with_unwind ? _Py_SIZE_ROUND_UP(code_span, 8) : code_span;

    uint8_t *eh_buf = NULL;
    size_t eh_size = 0;
    if (with_unwind) {
        size_t eh_bound = 256 + (size_t)a->ncfi * 16;
        eh_buf = PyMem_RawMalloc(eh_bound);
        if (eh_buf == NULL) {
            _PyJitAsm_Error(a, "out of memory");
            return -1;
        }
        eh_size = _PyJitUnwind_WriteStandardFrame(a, eh_buf, eh_bound, code_span);
        if (eh_size == 0) {
            assert(0 && "JIT unwind frame buffer overflow");
            PyMem_RawFree(eh_buf);
            _PyJitAsm_Error(a, "unwind frame buffer overflow");
            return -1;
        }
        assert(eh_size <= eh_bound);
    }

    size_t total_size = frame_offset + eh_size;
    if (_PyJitMemory_Alloc(total_size, out_code) < 0) {
        PyMem_RawFree(eh_buf);
        _PyJitAsm_Error(a, "no code memory");
        return -1;
    }

    uint8_t *base = out_code->start;
    if (frame_offset > a->len) {
        _PyJitTarget_FillTrap(base + a->len, frame_offset - a->len);
    }
    memcpy(base, a->code, a->len);

    for (int i = 0; i < a->nfixups; i++) {
        const _PyJitFixup *f = &a->fixups[i];
        if (f->label >= 0 &&
            (f->label >= a->nlabels || a->labels[f->label] == UINT32_MAX)) {
            assert(0 && "unbound label in JIT fixup");
            _PyJitAsm_Error(a, "unbound label in JIT fixup");
            goto fail;
        }
        uintptr_t target = f->label >= 0
            ? (uintptr_t)(base + a->labels[f->label])
            : f->target;
        if (_PyJitTarget_PatchFixup(base, f, target) < 0) {
            _PyJitAsm_Error(a, "a branch or call does not reach its target");
            goto fail;
        }
    }

    if (opts != NULL && opts->before_seal != NULL) {
        if (opts->before_seal(base, extra_off, opts->ctx) < 0) {
            goto fail;
        }
    }

    if (eh_size > 0) {
        memcpy(base + frame_offset, eh_buf, eh_size);
    }
    PyMem_RawFree(eh_buf);
    eh_buf = NULL;

    if (_PyJitMemory_Seal(out_code) < 0) {
        _PyJitAsm_Error(a, "code memory cannot be sealed");
        goto fail;
    }

    if (out_frame_offset != NULL) {
        *out_frame_offset = frame_offset;
    }
    return 0;

fail:
    PyMem_RawFree(eh_buf);
    _PyJitMemory_Free(out_code);
    *out_code = (_PyJitCode){0};
    return -1;
}

#endif  /* _PY_JIT_SUPPORTED */
