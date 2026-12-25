/*
 * Declarative intrinsic descriptor table (_PyJit_Intrinsics) and O(1)
 * per-interpreter cached matcher implementing ir/api/jit_intrinsics.h.
 *
 * Expands rows from ir/intrinsics.def, resolves process-static PyMethodDef,
 * PyCFunction, and _PyRopBinding targets once via _PyOnceFlag, and caches
 * per-interpreter callable words under g_intrin_cache_lock.
 *
 * _PyJitIntrinsic_Match() checks tier bitmask, call kind, argument arity,
 * and resolved target/feedback identity before returning a match; IR
 * sequence emission lives in ir/intrinsic_emit.c.
 */

#include "Python.h"
#include "pycore_collections.h"
#include "pycore_dict.h"
#include "pycore_feedback.h"
#include "pycore_interp.h"
#include "pycore_ir.h"
#include "pycore_jit_memory.h"
#include "pycore_lock.h"
#include "pycore_methodobject.h"
#include "pycore_object.h"
#include "pycore_rop_bind.h"
#include "pycore_rop_metadata.h"
#include "pycore_value.h"
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_intrinsics.h"

#ifdef _PY_JIT_SUPPORTED

#include <string.h>

const _PyJitIntrinsicDesc _PyJit_Intrinsics[_PyJIT_INTRIN_COUNT] = {
#define JIT_INTRINSIC(ID, CALL_KIND, OWNER_TYPE, NAME, MIN_ARGS, MAX_ARGS,   \
                      EFFECTS, TIERS, SHARED_OP)                              \
    [_PyJIT_INTRIN_##ID] = {                                                  \
        _PyJIT_INTRIN_##ID,                                                   \
        _PyJIT_INTRIN_##CALL_KIND,                                            \
        (MIN_ARGS),                                                           \
        (MAX_ARGS),                                                           \
        _PyJIT_INTRIN_##EFFECTS,                                              \
        _PyJIT_INTRIN_##TIERS,                                                \
        (SHARED_OP),                                                          \
        (OWNER_TYPE),                                                         \
        (NAME),                                                               \
    },
#include "intrinsics.def"
#undef JIT_INTRINSIC
};

typedef struct {
    const _PyRopBinding *binding;  /* process-static binding for BOUND* */
    const PyMethodDef   *ml;       /* process-static PyMethodDef for DESCR_FAST */
    PyCFunction          meth;     /* process-static ml->ml_meth for DESCR_FAST */
} IntrinsicStaticEntry;

typedef struct {
    PyCFunction meth;              /* resolved C function (BUILTIN_FAST / DESCR_FAST) */
    uint64_t    word;              /* resolved descriptor / PyCFunction word */
} IntrinsicInterpEntry;

struct _PyJitIntrinsicCache {
    IntrinsicInterpEntry entries[_PyJIT_INTRIN_COUNT];
};

static _PyOnceFlag g_intrin_once = {0};
static PyMutex g_intrin_cache_lock = {0};
static IntrinsicStaticEntry g_intrin_static[_PyJIT_INTRIN_COUNT];

void
_PyJitIntrinsic_FiniInterpreter(PyInterpreterState *interp)
{
    if (interp == NULL) {
        return;
    }
    PyMutex_Lock(&g_intrin_cache_lock);
    struct _PyJitIntrinsicCache *cache = interp->ceval.jit_intrinsics;
    interp->ceval.jit_intrinsics = NULL;
    PyMutex_Unlock(&g_intrin_cache_lock);
    PyMem_RawFree(cache);
}

static int
cache_lookup(PyInterpreterState *interp, int idx,
             PyCFunction *out_meth, uint64_t *out_word)
{
    if (interp == NULL) {
        return 0;
    }
    int found = 0;
    PyMutex_Lock(&g_intrin_cache_lock);
    struct _PyJitIntrinsicCache *cache = interp->ceval.jit_intrinsics;
    if (cache != NULL) {
        const IntrinsicInterpEntry *ic = &cache->entries[idx];
        if (ic->word != 0 && (out_meth == NULL || ic->meth != NULL)) {
            if (out_meth != NULL) {
                *out_meth = ic->meth;
            }
            *out_word = ic->word;
            found = 1;
        }
    }
    PyMutex_Unlock(&g_intrin_cache_lock);
    return found;
}

static void
cache_store(PyInterpreterState *interp, int idx, PyCFunction meth, uint64_t word)
{
    if (interp == NULL || word == 0) {
        return;
    }
    PyMutex_Lock(&g_intrin_cache_lock);
    struct _PyJitIntrinsicCache *cache = interp->ceval.jit_intrinsics;
    if (cache == NULL) {
        cache = PyMem_RawCalloc(1, sizeof(*cache));
        interp->ceval.jit_intrinsics = cache;
    }
    if (cache != NULL) {
        cache->entries[idx].meth = meth;
        cache->entries[idx].word = word;
    }
    PyMutex_Unlock(&g_intrin_cache_lock);
}

static const PyMethodDef *
find_static_type_method_def(PyTypeObject *tp, const char *name)
{
    if (tp == NULL || tp->tp_methods == NULL) {
        return NULL;
    }
    for (const PyMethodDef *ml = tp->tp_methods; ml->ml_name != NULL; ml++) {
        if (strcmp(ml->ml_name, name) == 0) {
            return ml;
        }
    }
    return NULL;
}

static int
init_static_intrinsics(void *Py_UNUSED(arg))
{
    for (int i = 0; i < _PyJIT_INTRIN_COUNT; i++) {
        const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[i];
        switch (d->call_kind) {
            case _PyJIT_INTRIN_BOUND1:
            case _PyJIT_INTRIN_BOUND2:
            case _PyJIT_INTRIN_BOUND_METHOD2: {
                g_intrin_static[i].binding = _PyRop_BindingNamed(d->name);
                const PyMethodDef *ml =
                    find_static_type_method_def(d->owner_type, d->name);
                if (ml != NULL && ml->ml_meth != NULL) {
                    g_intrin_static[i].ml = ml;
                    g_intrin_static[i].meth = ml->ml_meth;
                }
                break;
            }
            case _PyJIT_INTRIN_DESCR_FAST: {
                const PyMethodDef *ml =
                    find_static_type_method_def(d->owner_type, d->name);
                if (ml != NULL && ml->ml_meth != NULL) {
                    g_intrin_static[i].ml = ml;
                    g_intrin_static[i].meth = ml->ml_meth;
                }
                break;
            }
            default:
                break;
        }
    }
    return 0;
}

static int
resolve_descr_fast_word(PyInterpreterState *interp, int idx,
                        uint64_t *out_word)
{
    const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[idx];
    const IntrinsicStaticEntry *se = &g_intrin_static[idx];
    if (se->ml == NULL || se->meth == NULL) {
        return 0;
    }
    if (cache_lookup(interp, idx, NULL, out_word)) {
        return 1;
    }
    PyObject *tp_dict = _PyType_GetDict(d->owner_type);
    if (tp_dict == NULL) {
        return 0;
    }
    PyValue v = PyValue_NULL;
    int rc = PyDict_GetValueString(tp_dict, d->name, &v);
    if (rc <= 0 || PyValue_IsNull(v)) {
        if (rc < 0) {
            PyErr_Clear();
        }
        return 0;
    }
    uint64_t word = 0;
    PyValueBorrow vb = PyValue_Borrow(v);
    if (PyValue_IsObject(vb)) {
        PyObject *descr = PyValue_AsKnownObjectBorrow(vb);
        if (Py_IS_TYPE(descr, &PyMethodDescr_Type) &&
            ((PyMethodDescrObject *)descr)->d_method == se->ml) {
            word = _PyValue_Word(vb);
        }
    }
    PyValue_CLOSE(v);
    if (word == 0) {
        return 0;
    }
    cache_store(interp, idx, se->meth, word);
    *out_word = word;
    return 1;
}

static int
resolve_builtin_fast(PyInterpreterState *interp, int idx,
                     PyCFunction *out_meth, uint64_t *out_word)
{
    const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[idx];
    /* Resolve against the immutable builtins snapshot created at interpreter
     * startup (Python/pylifecycle.c) rather than mutable interp->builtins, so
     * monkey-patching builtins.<name> can never poison intrinsic matching. */
    PyObject *builtins = (interp != NULL) ? interp->builtins_copy : NULL;
    if (builtins == NULL || !PyDict_CheckExact(builtins)) {
        return 0;
    }
    if (cache_lookup(interp, idx, out_meth, out_word)) {
        return 1;
    }
    PyValue v = PyValue_NULL;
    int rc = PyDict_GetValueString(builtins, d->name, &v);
    if (rc <= 0 || PyValue_IsNull(v)) {
        if (rc < 0) {
            PyErr_Clear();
        }
        return 0;
    }
    PyCFunction meth = NULL;
    uint64_t word = 0;
    PyValueBorrow vb = PyValue_Borrow(v);
    if (PyValue_IsObject(vb)) {
        PyObject *fn = PyValue_AsKnownObjectBorrow(vb);
        if (PyCFunction_Check(fn)) {
            const PyMethodDef *ml = _PyCFunctionObject_CAST(fn)->m_ml;
            if (ml != NULL && ml->ml_meth != NULL &&
                ml->ml_name != NULL && strcmp(ml->ml_name, d->name) == 0) {
                meth = ml->ml_meth;
                word = _PyValue_Word(vb);
            }
        }
    }
    PyValue_CLOSE(v);
    if (meth == NULL || word == 0) {
        return 0;
    }
    cache_store(interp, idx, meth, word);
    *out_meth = meth;
    *out_word = word;
    return 1;
}

static inline int
ref_is_const_ptr(const _PyJitIR *ir, _PyJitRef ref, uintptr_t want)
{
    return ir != NULL && ref < ir->nins &&
           ir->ins[ref].op == _PyJIT_OP_core_Const &&
           (uintptr_t)ir->ins[ref].imm == want;
}

static inline int
ref_is_const_object(const _PyJitIR *ir, _PyJitRef ref, PyObject *want)
{
    if (ir == NULL || ref >= ir->nins ||
        ir->ins[ref].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    PyValueBorrow cv = {(uint64_t)ir->ins[ref].imm};
    return PyValue_IsObject(cv) && PyValue_AsKnownObjectBorrow(cv) == want;
}

int
_PyJitIntrinsic_Match(PyInterpreterState *interp,
                      uint8_t tier_bit, uint8_t call_kind, int arg_n,
                      const _PyJitIR *ir, _PyJitRef callee_or_meth_ref,
                      const _PyFbCall *cfb,
                      _PyJitIntrinsicMatch *out)
{
    (void)_PyOnceFlag_CallOnce(&g_intrin_once, init_static_intrinsics, NULL);

    if (call_kind == _PyJIT_INTRIN_BOUND1 ||
        call_kind == _PyJIT_INTRIN_BOUND2 ||
        call_kind == _PyJIT_INTRIN_BOUND_METHOD2) {
        int expected_arity = (call_kind == _PyJIT_INTRIN_BOUND1) ? 1 : 2;
        if (cfb == NULL || cfb->bound.binding == NULL ||
            cfb->bound.binding->arity != expected_arity) {
            return 0;
        }
        const _PyRopBinding *b = cfb->bound.binding;
        for (int i = 0; i < _PyJIT_INTRIN_COUNT; i++) {
            const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[i];
            if (d->call_kind != call_kind || !(d->tiers & tier_bit)) {
                continue;
            }
            if (arg_n < d->min_args || arg_n > d->max_args) {
                continue;
            }
            if ((d->id == _PyJIT_INTRIN_MATH_FLOOR ||
                 d->id == _PyJIT_INTRIN_MATH_CEIL) &&
                (interp == NULL || !interp->ceval.jit_config.cpu_has_sse41)) {
                continue;
            }
            if (g_intrin_static[i].binding == b) {
                memset(out, 0, sizeof(*out));
                out->desc = d;
                return 1;
            }
        }
        return 0;
    }

    if (call_kind == _PyJIT_INTRIN_DESCR_FAST) {
        for (int i = 0; i < _PyJIT_INTRIN_COUNT; i++) {
            const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[i];
            if (d->call_kind != _PyJIT_INTRIN_DESCR_FAST ||
                !(d->tiers & tier_bit) ||
                arg_n < d->min_args || arg_n > d->max_args) {
                continue;
            }
            PyCFunction meth = g_intrin_static[i].meth;
            if (meth == NULL) {
                continue;
            }
            if (ref_is_const_ptr(ir, callee_or_meth_ref, (uintptr_t)meth) ||
                (cfb != NULL && g_intrin_static[i].ml != NULL &&
                 cfb->bound.def == g_intrin_static[i].ml)) {
                memset(out, 0, sizeof(*out));
                out->desc = d;
                out->meth = meth;
                return 1;
            }
            if (cfb != NULL && cfb->seen.key == _PyFbCallKey_OBJECT) {
                uint64_t word = 0;
                if (resolve_descr_fast_word(interp, i, &word) &&
                    cfb->seen.last == word) {
                    memset(out, 0, sizeof(*out));
                    out->desc = d;
                    out->meth = meth;
                    out->descr_word = word;
                    return 1;
                }
            }
        }
        return 0;
    }

    if (call_kind == _PyJIT_INTRIN_DESCR_EXT) {
        const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[_PyJIT_INTRIN_DEQUE_APPEND];
        if ((d->tiers & tier_bit) &&
            arg_n >= d->min_args && arg_n <= d->max_args) {
            _PyCollectionsDequeAppendInfo info;
            if (_PyCollections_GetDequeAppendInfo(interp, &info)) {
                int matched = ref_is_const_ptr(ir, callee_or_meth_ref,
                                               (uintptr_t)info.append_meth);
                if (!matched && cfb != NULL && info.append_ml != NULL &&
                    cfb->bound.def == info.append_ml) {
                    matched = 1;
                }
                if (!matched && info.append_descr_word != 0 &&
                    cfb != NULL && cfb->seen.key == _PyFbCallKey_OBJECT &&
                    cfb->seen.last == info.append_descr_word) {
                    matched = 1;
                }
                if (matched) {
                    memset(out, 0, sizeof(*out));
                    out->desc = d;
                    out->meth = info.append_meth;
                    out->descr_word = info.append_descr_word;
                    out->deque_append = info;
                    return 1;
                }
            }
        }
        return 0;
    }

    if (call_kind == _PyJIT_INTRIN_BUILTIN_FAST) {
        for (int i = 0; i < _PyJIT_INTRIN_COUNT; i++) {
            const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[i];
            if ((d->call_kind != _PyJIT_INTRIN_BUILTIN_FAST &&
                 d->id != _PyJIT_INTRIN_ISINSTANCE) ||
                !(d->tiers & tier_bit) ||
                arg_n < d->min_args || arg_n > d->max_args) {
                continue;
            }
            PyCFunction meth = NULL;
            uint64_t word = 0;
            if (!resolve_builtin_fast(interp, i, &meth, &word)) {
                continue;
            }
            if (ref_is_const_ptr(ir, callee_or_meth_ref, (uintptr_t)meth) ||
                (cfb != NULL && cfb->seen.key == _PyFbCallKey_OBJECT &&
                 cfb->seen.last == word)) {
                memset(out, 0, sizeof(*out));
                out->desc = d;
                out->meth = meth;
                out->descr_word = word;
                return 1;
            }
        }
        return 0;
    }

    if (call_kind == _PyJIT_INTRIN_BOUND_CFUNC) {
        /* Bound PyCFunctionObject calls (Call.BuiltinFast*): match any
         * receiver-method intrinsic (list.append, list.pop, dict.get,
         * str.startswith/endswith, deque.append) by constant ml_meth or
         * observed PyMethodDef* hint (address-compared only). */
        for (int i = 0; i < _PyJIT_INTRIN_COUNT; i++) {
            const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[i];
            if (!(d->tiers & tier_bit) ||
                arg_n < d->min_args || arg_n > d->max_args) {
                continue;
            }
            if (d->call_kind == _PyJIT_INTRIN_DESCR_FAST ||
                d->call_kind == _PyJIT_INTRIN_BOUND_METHOD2) {
                const IntrinsicStaticEntry *se = &g_intrin_static[i];
                if (se->meth == NULL) {
                    continue;
                }
                if (ref_is_const_ptr(ir, callee_or_meth_ref, (uintptr_t)se->meth) ||
                    (cfb != NULL && se->ml != NULL && cfb->bound.def == se->ml)) {
                    memset(out, 0, sizeof(*out));
                    out->desc = d;
                    out->meth = se->meth;
                    return 1;
                }
            }
            else if (d->call_kind == _PyJIT_INTRIN_DESCR_EXT &&
                     d->id == _PyJIT_INTRIN_DEQUE_APPEND) {
                _PyCollectionsDequeAppendInfo info;
                if (_PyCollections_GetDequeAppendInfo(interp, &info) &&
                    (ref_is_const_ptr(ir, callee_or_meth_ref,
                                      (uintptr_t)info.append_meth) ||
                     (cfb != NULL && info.append_ml != NULL &&
                      cfb->bound.def == info.append_ml))) {
                    memset(out, 0, sizeof(*out));
                    out->desc = d;
                    out->meth = info.append_meth;
                    out->descr_word = info.append_descr_word;
                    out->deque_append = info;
                    return 1;
                }
            }
        }
        return 0;
    }

    if (call_kind == _PyJIT_INTRIN_TYPE_CALL) {
        for (int i = 0; i < _PyJIT_INTRIN_COUNT; i++) {
            const _PyJitIntrinsicDesc *d = &_PyJit_Intrinsics[i];
            if (d->call_kind != _PyJIT_INTRIN_TYPE_CALL ||
                d->owner_type == NULL ||
                !(d->tiers & tier_bit) ||
                arg_n < d->min_args || arg_n > d->max_args) {
                continue;
            }
            PyObject *tp_obj = (PyObject *)d->owner_type;
            int matched = ref_is_const_object(ir, callee_or_meth_ref, tp_obj);
            if (!matched && cfb != NULL &&
                cfb->seen.key == _PyFbCallKey_OBJECT) {
                PyValueBorrow seen_v = {(uint64_t)cfb->seen.last};
                if (PyValue_IsObject(seen_v) &&
                    PyValue_AsKnownObjectBorrow(seen_v) == tp_obj) {
                    matched = 1;
                }
            }
            if (matched) {
                memset(out, 0, sizeof(*out));
                out->desc = d;
                out->descr_word = _PyValue_Word(
                    _PyValue_FromImmortalNonNumberBorrow(tp_obj));
                return 1;
            }
        }
        return 0;
    }

    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
