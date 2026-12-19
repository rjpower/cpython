/*
 * Tier-agnostic assembler buffer growth, label/fixup/CFI recording, and
 * W^X code placement implementing core/api/jit_asm.h.
 *
 * _PyJitAsm_Place() and _PyJitAsm_PlaceSplit() allocate hot/cold JIT memory
 * via _PyJitMemory_Alloc(), resolve label and absolute relocations through
 * _PyJitTarget_PatchFixup(), build heap .eh_frame tables via
 * _PyJitUnwind_Build(), run any pre-seal callback while pages are RW, and
 * seal the pages RX. Any failure latches a->failed and frees partial code
 * and unwind buffers.
 *
 * Target relocation encodings and DWARF register numbers live in target/
 * and backends/.
 */

#include "Python.h"
#include "jit_asm.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"

#ifdef _PY_JIT_SUPPORTED

#include <limits.h>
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
    int want;
    if (*cap == 0) {
        want = 32;
    }
    else if (*cap <= INT_MAX / 2) {
        want = *cap * 2;
    }
    else {
        _PyJitAsm_Error(a, "out of memory");
        return -1;
    }
    if (size != 0 &&
        ((size_t)*cap > SIZE_MAX / size || (size_t)want > SIZE_MAX / size))
    {
        _PyJitAsm_Error(a, "out of memory");
        return -1;
    }
    void *more = _PyJitZone_Grow(a->zone, *items, (size_t)*cap * size,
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
    uint32_t want;
    if (a->cap == 0) {
        want = 4096u;
    }
    else if (a->cap <= UINT32_MAX / 2u) {
        want = a->cap * 2u;
    }
    else {
        _PyJitAsm_Error(a, "out of memory");
        a->len = 0;
        return;
    }
    uint8_t *more = _PyJitZone_Grow(a->zone, a->code, a->cap, want);
    if (more == NULL) {
        _PyJitAsm_Error(a, "out of memory");
        a->len = 0;
        return;
    }
    a->code = more;
    a->cap = want;
}

void
_PyJitAsm_BeginCold(_PyJitAsm *a)
{
    assert(!a->in_cold);
    a->hot_len = a->len;
    a->in_cold = 1;
    a->target_cache.has_const_base = 0;
}

int
_PyJitAsm_Label(_PyJitAsm *a)
{
    if (a->failed ||
        _PyJitAsm_Grow(a, (void **)&a->labels, &a->labels_cap, a->nlabels,
                       sizeof(_PyJitLabel)) < 0)
    {
        return _PyJIT_NO_LABEL;
    }
    a->labels[a->nlabels] = (_PyJitLabel){UINT32_MAX, 0};
    return a->nlabels++;
}

void
_PyJitAsm_FixupKind(_PyJitAsm *a, int label, uintptr_t target, uint8_t kind)
{
    if (a->failed) {
        return;
    }
    if (label != _PyJIT_NO_LABEL && (label < 0 || label >= a->nlabels)) {
        assert(0 && "invalid label passed to _PyJitAsm_FixupKind");
        _PyJitAsm_Error(a, "invalid label %d in fixup", label);
        return;
    }
    if (_PyJitAsm_Grow(a, (void **)&a->fixups, &a->fixups_cap, a->nfixups,
                       sizeof(_PyJitFixup)) == 0) {
        a->fixups[a->nfixups++] = (_PyJitFixup){
            _PyJitAsm_SectionLen(a), label, target, a->in_cold, kind
        };
    }
}

void
_PyJitAsm_Fixup(_PyJitAsm *a, int label, uintptr_t target)
{
    _PyJitAsm_FixupKind(a, label, target, _PyJIT_FIXUP_REL32);
}

void
_PyJitAsm_Cfi(_PyJitAsm *a, uint8_t op, uint8_t cls, uint8_t reg, uint32_t value)
{
    if (_PyJitAsm_Grow(a, (void **)&a->cfi, &a->cfi_cap, a->ncfi,
                       sizeof(_PyJitCfiRow)) == 0) {
        a->cfi[a->ncfi++] = (_PyJitCfiRow){
            _PyJitAsm_SectionLen(a), op, cls, reg, a->in_cold, value
        };
    }
}

static int
place_impl(_PyJitAsm *a, _PyJitMemPool hot_pool, int with_unwind,
           _PyJitPreSealFn pre_seal, void *pre_seal_ctx,
           _PyJitCode *out_hot, _PyJitCode *out_cold,
           _PyJitUnwindEntry *out_unwind)
{
    if (a->failed || a->len == 0) {
        return -1;
    }
    if (out_hot != NULL) {
        *out_hot = (_PyJitCode){0};
    }
    if (out_cold != NULL) {
        *out_cold = (_PyJitCode){0};
    }
    if (out_unwind != NULL) {
        *out_unwind = (_PyJitUnwindEntry){0};
    }

    uint32_t hot_len = a->in_cold ? a->hot_len : a->len;
    uint32_t cold_len = a->in_cold ? (a->len - a->hot_len) : 0;
    assert(out_cold != NULL || cold_len == 0);

    _PyJitCode hot = {0};
    _PyJitCode cold = {0};
    _PyJitUnwindEntry unwind = {0};

    if (hot_len > 0) {
        if (_PyJitMemory_Alloc(hot_len, hot_pool, &hot) < 0) {
            _PyJitAsm_Error(a, "no code memory");
            return -1;
        }
        memcpy(hot.start, a->code, hot_len);
    }
    if (cold_len > 0) {
        if (_PyJitMemory_Alloc(cold_len, _PyJIT_MEM_COLD, &cold) < 0) {
            _PyJitAsm_Error(a, "no code memory");
            goto fail;
        }
        memcpy(cold.start, a->code + hot_len, cold_len);
    }

    for (int i = 0; i < a->nfixups; i++) {
        const _PyJitFixup *f = &a->fixups[i];
        if (f->label >= 0 &&
            (f->label >= a->nlabels || a->labels[f->label].off == UINT32_MAX)) {
            assert(0 && "unbound label in JIT fixup");
            _PyJitAsm_Error(a, "unbound label in JIT fixup");
            goto fail;
        }
        uint8_t *src_base = f->is_cold ? cold.start : hot.start;
        assert(src_base != NULL);
        uintptr_t target;
        if (f->label >= 0) {
            const _PyJitLabel *lbl = &a->labels[f->label];
            uint8_t *dst_base = lbl->is_cold ? cold.start : hot.start;
            assert(dst_base != NULL);
            target = (uintptr_t)(dst_base + lbl->off);
        }
        else {
            target = f->target;
        }
        if (_PyJitTarget_PatchFixup(src_base, f, target) < 0) {
            _PyJitAsm_Error(a, "a branch or call does not reach its target");
            goto fail;
        }
    }

    if (with_unwind) {
        assert(out_unwind != NULL);
        if (_PyJitUnwind_Build(a, &hot, &cold, &unwind) < 0) {
            _PyJitAsm_Error(a, "out of memory for unwind frame");
            goto fail;
        }
    }

    /* Run optional pre-seal patches (e.g. monomorphic direct calls to already
     * compiled callees) while hot/cold pages are still RW so each compile
     * performs a single W^X seal transition. */
    if (pre_seal != NULL && pre_seal(&hot, &cold, pre_seal_ctx) < 0) {
        _PyJitAsm_Error(a, "pre-seal patch failed");
        goto fail;
    }

    if (hot.start != NULL && _PyJitMemory_Seal(&hot) < 0) {
        _PyJitAsm_Error(a, "code memory cannot be sealed");
        goto fail;
    }
    if (cold.start != NULL && _PyJitMemory_Seal(&cold) < 0) {
        _PyJitAsm_Error(a, "code memory cannot be sealed");
        goto fail;
    }

    if (out_hot != NULL) {
        *out_hot = hot;
    }
    if (out_cold != NULL) {
        *out_cold = cold;
    }
    if (out_unwind != NULL) {
        *out_unwind = unwind;
    }
    return 0;

fail:
    _PyJitUnwind_FreeBuf(&unwind);
    _PyJitMemory_Free(&cold);
    _PyJitMemory_Free(&hot);
    return -1;
}

int
_PyJitAsm_Place(_PyJitAsm *a, const _PyJitPlaceOpts *opts,
                _PyJitCode *out_code, _PyJitUnwindEntry *out_unwind)
{
    assert(!a->in_cold);
    _PyJitMemPool pool = opts != NULL ? opts->pool : _PyJIT_MEM_HOT;
    int with_unwind = opts != NULL ? opts->with_unwind : 0;
    _PyJitPreSealFn pre_seal = opts != NULL ? opts->pre_seal : NULL;
    void *pre_seal_ctx = opts != NULL ? opts->pre_seal_ctx : NULL;
    return place_impl(a, pool, with_unwind, pre_seal, pre_seal_ctx,
                      out_code, NULL, out_unwind);
}

int
_PyJitAsm_PlaceSplit(_PyJitAsm *a, const _PyJitPlaceOpts *opts,
                     _PyJitCode *out_hot, _PyJitCode *out_cold,
                     _PyJitUnwindEntry *out_unwind)
{
    _PyJitMemPool pool = opts != NULL ? opts->pool : _PyJIT_MEM_HOT;
    assert(pool == _PyJIT_MEM_HOT);
    int with_unwind = opts != NULL ? opts->with_unwind : 0;
    _PyJitPreSealFn pre_seal = opts != NULL ? opts->pre_seal : NULL;
    void *pre_seal_ctx = opts != NULL ? opts->pre_seal_ctx : NULL;
    return place_impl(a, pool, with_unwind, pre_seal, pre_seal_ctx,
                      out_hot, out_cold, out_unwind);
}

#endif  /* _PY_JIT_SUPPORTED */
