/*
 * Owns the mutex-protected registry of builtin C-function-to-ROP bindings.
 * Layer 1 — connects C module PyMethodDef tables to bound .rop call adapters via pycore_rop_bind.h.
 * Invariant — registered bindings are static, deduplicated by PyMethodDef pointer, and bounded by MAX_BINDINGS.
 * Excludes compile-time adapter generation, which lives in Tools/cases_generator/rop_bind.py.
 */

/* The registry of bindings (pycore_rop_bind.h) */

#include "Python.h"
#include "pycore_lock.h"          // PyMutex
#include "pycore_rop_bind.h"

/* Every registered binding.  The builtins module registers five; a module
 * that binds functions adds its own. */
#define MAX_BINDINGS 64

static _PyRopBinding *registry[MAX_BINDINGS];
static size_t nregistered;
static PyMutex registry_lock;

int
_PyRop_RegisterBindings(PyMethodDef *methods, _PyRopBinding *table, size_t n)
{
    PyMutex_Lock(&registry_lock);
    int rc = 0;
    for (size_t i = 0; i < n && rc == 0; i++) {
        _PyRopBinding *b = &table[i];
        if (b->def != NULL) {
            continue;
        }
        const PyMethodDef *def = methods;
        while (def->ml_name != NULL && strcmp(def->ml_name, b->name) != 0) {
            def++;
        }
        if (def->ml_name == NULL || nregistered == MAX_BINDINGS) {
            PyErr_Format(PyExc_SystemError, "binding %s: %s", b->name,
                         def->ml_name == NULL ? "no such function" : "too many bindings");
            rc = -1;
            break;
        }
        b->def = def;
        registry[nregistered++] = b;
    }
    PyMutex_Unlock(&registry_lock);
    return rc;
}

const _PyRopBinding *
_PyRop_FindBinding(const PyMethodDef *def, int nargs)
{
    const _PyRopBinding *found = NULL;
    PyMutex_Lock(&registry_lock);
    for (size_t i = 0; i < nregistered; i++) {
        if (registry[i]->def == def && registry[i]->arity == nargs) {
            found = registry[i];
            break;
        }
    }
    PyMutex_Unlock(&registry_lock);
    return found;
}

const _PyRopBinding *
_PyRop_BindingNamed(const char *name)
{
    const _PyRopBinding *found = NULL;
    PyMutex_Lock(&registry_lock);
    for (size_t i = 0; i < nregistered; i++) {
        if (strcmp(registry[i]->name, name) == 0) {
            found = registry[i];
            break;
        }
    }
    PyMutex_Unlock(&registry_lock);
    return found;
}
