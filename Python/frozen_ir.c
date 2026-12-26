/*
 * Schema-validated lazy lookup of pre-lowered immutable _PyCodeIR descriptors
 * for frozen bootstrap modules (_PyFrozenIR_Lookup()).
 *
 * Build-time data is generated into Python/frozen_modules/frozen_ir_data.h by
 * Programs/_freeze_module --ir as .rodata offset tables (zero PIE relocations).
 * On first execution of a matching frozen code object, a static _PyCodeIR is
 * populated once in BSS under frozen_ir_mutex and shared read-only across
 * calls, threads, and subinterpreters; any schema hash, IR limit, or RegCFG
 * config mismatch falls back cleanly to runtime RegCFG lowering.
 */

#include "Python.h"

#include "pycore_code.h"
#include "pycore_critical_section.h"
#include "pycore_interp.h"
#include "pycore_ir.h"
#include "pycore_lock.h"
#include "pycore_pyatomic_ft_wrappers.h"

#include <stdint.h>
#include <string.h>

#include "Python/frozen_modules/frozen_ir_data.h"

#if PY_FROZEN_IR_COUNT > 0

static _PyCodeIR frozen_ir_cache[PY_FROZEN_IR_COUNT];
static int frozen_ir_ready[PY_FROZEN_IR_COUNT];
static PyMutex frozen_ir_mutex = {0};

static _PyOnceFlag schema_once = {0};
static int schema_matches = 0;

static int
init_schema_match(void *Py_UNUSED(arg))
{
    schema_matches = (_PyFrozenIR_SchemaHash() == PY_FROZEN_IR_SCHEMA_HASH);
    return 0;
}

const _PyCodeIR *
_PyFrozenIR_Lookup(PyInterpreterState *interp, PyCodeObject *co)
{
    if (co == NULL) {
        return NULL;
    }
    /* Fast lock-free pre-filter over immutable code-object metadata: rejects
     * non-matching user code objects in O(1) without touching co_filename
     * (no critical section or refcount traffic) while allowing pre-lowered
     * startup stdlib modules (such as encodings*) loaded from .pyc files to
     * hit the exact 128-bit content-verified frozen IR table. */
    uint32_t code_units = (uint32_t)Py_SIZE(co);
    uint32_t exc_len = (uint32_t)PyBytes_GET_SIZE(co->co_exceptiontable);
    uint32_t line_len = (uint32_t)PyBytes_GET_SIZE(co->co_linetable);
    int32_t firstlineno = (int32_t)co->co_firstlineno;
    int32_t co_flags = (int32_t)co->co_flags;
    int32_t nlocalsplus = (int32_t)co->co_nlocalsplus;
    int32_t argcount = (int32_t)co->co_argcount;
    int32_t kwonlyargcount = (int32_t)co->co_kwonlyargcount;

    uint64_t mh = _PyFrozenIR_MetaHash(
        code_units, exc_len, line_len,
        firstlineno, co_flags, nlocalsplus,
        argcount, kwonlyargcount);
    uint32_t b1 = (uint32_t)(mh & _PyFROZEN_IR_BLOOM_MASK);
    uint32_t b2 = (uint32_t)((mh >> 12) & _PyFROZEN_IR_BLOOM_MASK);
    if (((frozen_ir_meta_bloom[b1 >> 6] >> (b1 & 63u)) & 1u) == 0 ||
        ((frozen_ir_meta_bloom[b2 >> 6] >> (b2 & 63u)) & 1u) == 0)
    {
        return NULL;
    }
    if (_PyIR_MaxForward != IR_MAX_FORWARD) {
        return NULL;
    }
    if (interp != NULL) {
        const _PyJitConfig *jcfg = &interp->ceval.jit_config;
        if (jcfg->regcfg_dump || jcfg->regcfg_verify ||
            jcfg->regcfg_max_slots != IR_MAX_SLOTS ||
            jcfg->regcfg_keep_across_code != 0)
        {
            return NULL;
        }
    }
    (void)_PyOnceFlag_CallOnce(&schema_once, init_schema_match, NULL);
    if (!schema_matches) {
        return NULL;
    }

    uint64_t h1, h2;
    _PyFrozenIR_CodeHash(co, &h1, &h2);

    const size_t mask = (size_t)PY_FROZEN_IR_HT_SIZE - 1u;
    size_t slot = (size_t)h1 & mask;
    for (;;) {
        uint16_t raw = frozen_ir_ht[slot];
        if (raw == 0) {
            return NULL;
        }
        size_t idx = (size_t)raw - 1u;
        const _PyFrozenIRDesc *d = &frozen_ir_descs[idx];
        if (d->h1 == h1 && d->h2 == h2 &&
            d->code_units == code_units &&
            d->exc_len == exc_len &&
            d->line_len == line_len &&
            d->firstlineno == firstlineno &&
            d->co_flags == co_flags &&
            d->nlocalsplus == nlocalsplus &&
            d->argcount == argcount &&
            d->kwonlyargcount == kwonlyargcount)
        {
            if (!_Py_atomic_load_int_acquire(&frozen_ir_ready[idx])) {
                PyMutex_Lock(&frozen_ir_mutex);
                if (!frozen_ir_ready[idx]) {
                    frozen_ir_cache[idx] = (_PyCodeIR){
                        .nwords = d->nwords,
                        .nfixed = d->nfixed,
                        .nslots = d->nslots,
                        .first_traceable = d->first_traceable,
                        .flags = d->flags | _PyIR_CODE_STATIC,
                        .nfeedback = d->nfeedback,
                        .nconst = 0,
                        .const_first = 0,
                        .nexceptions = d->nexceptions,
                        .nrecords = d->nrecords,
                        .nbytes = d->nbytes,
                        .words = (_PyIRWord *)(uintptr_t)(frozen_ir_words + d->words_off),
                        .exec_words = (const _PyIRWord *)(frozen_ir_exec_words + d->words_off),
                        .const_values = NULL,
                        .pcmap = (uint32_t *)(uintptr_t)(frozen_ir_pcmap + d->pcmap_off),
                        .fbinit = (uint32_t *)(uintptr_t)(frozen_ir_fbinit + d->fbinit_off),
                        .exceptions = (uint8_t *)(uintptr_t)(frozen_ir_exceptions + d->exceptions_off),
                        .records = (uint8_t *)(uintptr_t)(frozen_ir_records + d->records_off),
                        .positions = (uint8_t *)(uintptr_t)(frozen_ir_positions + d->positions_off),
                        .recipes = (int32_t *)(uintptr_t)(frozen_ir_recipes + d->recipes_off),
                        .nrecipes = d->nrecipes,
                        .scopes = d->nscopes
                            ? (_PyIRScope *)(uintptr_t)(frozen_ir_scopes + d->scopes_off)
                            : NULL,
                        .nscopes = d->nscopes,
                    };
                    _Py_atomic_store_int_release(&frozen_ir_ready[idx], 1);
                }
                PyMutex_Unlock(&frozen_ir_mutex);
            }
            return &frozen_ir_cache[idx];
        }
        slot = (slot + 1u) & mask;
    }
}

#else

const _PyCodeIR *
_PyFrozenIR_Lookup(PyInterpreterState *interp, PyCodeObject *co)
{
    (void)interp;
    (void)co;
    return NULL;
}

#endif
