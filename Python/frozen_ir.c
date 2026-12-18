/*
 * Owns schema-validated lazy lookup of pre-lowered immutable IR for frozen bootstrap modules.
 * Layer 1 — serves read-only _PyCodeIR descriptors from .rodata tables before RegCFG lowering.
 * Invariant — falls back to runtime lowering whenever schema hash, IR limits, or config knobs differ.
 * Excludes compile-time frozen IR generation, which lives in Programs/_freeze_module.
 */

/* Pre-lowered immutable register IR lookup for frozen bootstrap modules.
 *
 * Build-time data is generated into Python/frozen_modules/frozen_ir_data.h by
 * Programs/_freeze_module --ir as pure .rodata offset tables (zero PIE
 * relocations). On first execution of a matching frozen code object, a single
 * static _PyCodeIR descriptor is populated lazily in BSS under a mutex and
 * shared read-only across calls, reloads, threads, and subinterpreters.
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
    /* Snapshot co_filename under co's critical section to synchronize with
     * _imp._fix_co_filename(), then release before descriptor initialization. */
    PyObject *filename;
    Py_BEGIN_CRITICAL_SECTION(co);
    filename = Py_XNewRef(co->co_filename);
    Py_END_CRITICAL_SECTION();
    if (filename == NULL ||
        !PyUnicode_Check(filename) ||
        !PyUnicode_IS_ASCII(filename))
    {
        Py_XDECREF(filename);
        return NULL;
    }
    Py_ssize_t fn_len = PyUnicode_GET_LENGTH(filename);
    int is_frozen = (fn_len > 8 &&
                     memcmp(PyUnicode_1BYTE_DATA(filename), "<frozen ", 8) == 0);
    Py_DECREF(filename);
    if (!is_frozen) {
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
    uint32_t code_units = (uint32_t)Py_SIZE(co);
    uint32_t exc_len = (uint32_t)PyBytes_GET_SIZE(co->co_exceptiontable);
    uint32_t line_len = (uint32_t)PyBytes_GET_SIZE(co->co_linetable);
    int32_t firstlineno = (int32_t)co->co_firstlineno;
    int32_t co_flags = (int32_t)co->co_flags;
    int32_t nlocalsplus = (int32_t)co->co_nlocalsplus;
    int32_t argcount = (int32_t)co->co_argcount;
    int32_t kwonlyargcount = (int32_t)co->co_kwonlyargcount;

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
                        .const_values = NULL,
                        .pcmap = (uint32_t *)(uintptr_t)(frozen_ir_pcmap + d->pcmap_off),
                        .fbinit = (uint32_t *)(uintptr_t)(frozen_ir_fbinit + d->fbinit_off),
                        .exceptions = (uint8_t *)(uintptr_t)(frozen_ir_exceptions + d->exceptions_off),
                        .records = (uint8_t *)(uintptr_t)(frozen_ir_records + d->records_off),
                        .positions = (uint8_t *)(uintptr_t)(frozen_ir_positions + d->positions_off),
                        .recipes = (int32_t *)(uintptr_t)(frozen_ir_recipes + d->recipes_off),
                        .nrecipes = d->nrecipes,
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
