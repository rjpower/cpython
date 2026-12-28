#include "Python.h"
#include "pycore_critical_section.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_PushCallback()
#include "pycore_ir.h"            // _PyCode_PrelowerCallableGraph()
#include "pycore_lock.h"
#include "pycore_modsupport.h"    // _PyArg_NoKwnames()
#include "pycore_object.h"        // _PyObject_GET_WEAKREFS_LISTPTR()
#include "pycore_pyerrors.h"      // _PyErr_ChainExceptions1()
#include "pycore_pystate.h"
#include "pycore_pyvalue.h"       // PyValue_PrepareOwned()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_value_ops.h"     // _PyValue_Contains()
#include "pycore_weakref.h"       // _PyWeakref_GET_REF()

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
class weakref "PyWeakReference *" "&_PyWeakref_RefType"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=ad66c8b0acee6ad9]*/

#include "clinic/weakrefobject.c.h"

#ifdef Py_GIL_DISABLED
/*
 * Thread-safety for free-threaded builds
 * ======================================
 *
 * In free-threaded builds we need to protect mutable state of:
 *
 * - The weakref (wr_object, hash, wr_callback)
 * - The referenced object (its head-of-list pointer)
 * - The linked list of weakrefs
 *
 * For now we've chosen to address this in a straightforward way:
 *
 * - The weakref's hash is protected using the weakref's per-object lock.
 * - The other mutable is protected by a striped lock keyed on the referenced
 *   object's address.
 * - The striped lock must be locked using `_Py_LOCK_DONT_DETACH` in order to
 *   support atomic deletion from WeakValueDictionaries. As a result, we must
 *   be careful not to perform any operations that could suspend while the
 *   lock is held.
 *
 * Since the world is stopped when the GC runs, it is free to clear weakrefs
 * without acquiring any locks.
 */

#endif

#define GET_WEAKREFS_LISTPTR(o) \
        ((PyWeakReference **) _PyObject_GET_WEAKREFS_LISTPTR(o))

#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF

#define MANAGED_WEAKREF_INITIAL_CAP 64

static inline size_t
managed_weakref_hash(PyObject *key)
{
    uintptr_t x = (uintptr_t)key >> 4;
    return (size_t)((x ^ (x >> 16)) * UINT64_C(11400714819323198485));
}

static int
managed_weakref_grow(struct _Py_managed_weakref_table *tbl)
{
    size_t old_cap = (tbl->entries != NULL) ? (tbl->mask + 1) : 0;
    size_t new_cap = (old_cap == 0) ? MANAGED_WEAKREF_INITIAL_CAP : (old_cap * 2);
    struct _Py_managed_weakref_entry *new_entries = PyMem_RawCalloc(
        new_cap, sizeof(struct _Py_managed_weakref_entry));
    if (new_entries == NULL) {
        return -1;
    }
    size_t new_mask = new_cap - 1;
    if (tbl->entries != NULL) {
        struct _Py_managed_weakref_entry *old_entries = tbl->entries;
        for (size_t i = 0; i < old_cap; i++) {
            PyObject *k = old_entries[i].key;
            if (k == NULL) {
                continue;
            }
            size_t pos = managed_weakref_hash(k) & new_mask;
            while (new_entries[pos].key != NULL) {
                pos = (pos + 1) & new_mask;
            }
            new_entries[pos] = old_entries[i];
        }
        PyMem_RawFree(old_entries);
    }
    tbl->entries = new_entries;
    tbl->mask = new_mask;
    return 0;
}

static struct _Py_managed_weakref_entry *
managed_weakref_lookup_entry(struct _Py_managed_weakref_table *tbl, PyObject *key)
{
    struct _Py_managed_weakref_entry *entries = tbl->entries;
    if (entries == NULL) {
        return NULL;
    }
    size_t mask = tbl->mask;
    size_t pos = managed_weakref_hash(key) & mask;
    for (;;) {
        PyObject *k = entries[pos].key;
        if (k == key) {
            return &entries[pos];
        }
        if (k == NULL) {
            return NULL;
        }
        pos = (pos + 1) & mask;
    }
}

static struct _Py_managed_weakref_entry *
managed_weakref_get_or_insert(struct _Py_managed_weakref_table *tbl, PyObject *key)
{
    if (tbl->entries == NULL || (tbl->used + 1) * 3 > (tbl->mask + 1) * 2) {
        if (managed_weakref_grow(tbl) < 0) {
            return NULL;
        }
    }
    struct _Py_managed_weakref_entry *entries = tbl->entries;
    size_t mask = tbl->mask;
    size_t pos = managed_weakref_hash(key) & mask;
    for (;;) {
        PyObject *k = entries[pos].key;
        if (k == key) {
            return &entries[pos];
        }
        if (k == NULL) {
            entries[pos].key = key;
            entries[pos].head = NULL;
            tbl->used++;
            return &entries[pos];
        }
        pos = (pos + 1) & mask;
    }
}

static void
managed_weakref_delete_at(struct _Py_managed_weakref_table *tbl, size_t pos)
{
    size_t mask = tbl->mask;
    struct _Py_managed_weakref_entry *entries = tbl->entries;
    size_t hole = pos;
    size_t cur = (hole + 1) & mask;
    while (entries[cur].key != NULL) {
        size_t home = managed_weakref_hash(entries[cur].key) & mask;
        if (((cur - home) & mask) >= ((cur - hole) & mask)) {
            entries[hole] = entries[cur];
            hole = cur;
        }
        cur = (cur + 1) & mask;
    }
    entries[hole].key = NULL;
    entries[hole].head = NULL;
    tbl->used--;
}

static PyWeakReference *
managed_weakref_pop(struct _Py_managed_weakref_table *tbl, PyObject *key)
{
    struct _Py_managed_weakref_entry *entries = tbl->entries;
    if (entries == NULL) {
        return NULL;
    }
    size_t mask = tbl->mask;
    size_t pos = managed_weakref_hash(key) & mask;
    for (;;) {
        PyObject *k = entries[pos].key;
        if (k == key) {
            PyWeakReference *head = entries[pos].head;
            managed_weakref_delete_at(tbl, pos);
            return head;
        }
        if (k == NULL) {
            return NULL;
        }
        pos = (pos + 1) & mask;
    }
}

static void
managed_weakref_set_head_or_remove(struct _Py_managed_weakref_table *tbl,
                                   PyObject *key, PyWeakReference *new_head)
{
    struct _Py_managed_weakref_entry *entries = tbl->entries;
    if (entries == NULL) {
        return;
    }
    size_t mask = tbl->mask;
    size_t pos = managed_weakref_hash(key) & mask;
    for (;;) {
        PyObject *k = entries[pos].key;
        if (k == key) {
            if (new_head != NULL) {
                entries[pos].head = new_head;
            }
            else {
                managed_weakref_delete_at(tbl, pos);
                key->ob_flags &= (uint16_t)~_Py_OBJ_HAS_WEAKREFS;
            }
            return;
        }
        if (k == NULL) {
            return;
        }
        pos = (pos + 1) & mask;
    }
}

static inline struct _Py_managed_weakref_table *
managed_weakref_table(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (!Py_UNLIKELY(!interp->ceval.own_gil)) {
        return &interp->weakrefs;
    }
    /* Legacy / shared-GIL subinterpreters share the main interpreter's GIL
     * and can share heap objects with the main interpreter and with each
     * other, so they share the main interpreter's managed weakref table.
     * Isolated per-interpreter-GIL subinterpreters have own_gil == 1 and
     * use their own table with zero contention. */
    return &_PyInterpreterState_Main()->weakrefs;
}

PyWeakReference *
_PyWeakref_GetManagedHead(PyObject *obj)
{
    assert(Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF);
    if (!Py_UNLIKELY(obj->ob_flags & _Py_OBJ_HAS_WEAKREFS)) {
        return NULL;
    }
    struct _Py_managed_weakref_entry *entry =
        managed_weakref_lookup_entry(managed_weakref_table(), obj);
    return entry != NULL ? entry->head : NULL;
}

PyObject **
_PyWeakref_GetManagedListPtr(PyObject *op)
{
    static PyObject *null_weakref_head = NULL;
    assert(null_weakref_head == NULL);
    assert(Py_TYPE(op)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF);
    if (!Py_UNLIKELY(op->ob_flags & _Py_OBJ_HAS_WEAKREFS)) {
        return &null_weakref_head;
    }
    struct _Py_managed_weakref_entry *entry =
        managed_weakref_lookup_entry(managed_weakref_table(), op);
    return entry != NULL ? (PyObject **)&entry->head : &null_weakref_head;
}

void
_PyWeakref_FiniInterp(PyInterpreterState *interp)
{
    struct _Py_managed_weakref_table *tbl = &interp->weakrefs;
    if (tbl->entries != NULL) {
        PyMem_RawFree(tbl->entries);
        tbl->entries = NULL;
        tbl->mask = 0;
        tbl->used = 0;
    }
}

#endif /* _Py_OUT_OF_LINE_MANAGED_WEAKREF */


Py_ssize_t
_PyWeakref_GetWeakrefCount(PyObject *obj)
{
    if (!_PyType_SUPPORTS_WEAKREFS(Py_TYPE(obj))) {
        return 0;
    }

    LOCK_WEAKREFS(obj);
    Py_ssize_t count = 0;
    PyWeakReference *head = _PyWeakref_GetHead(obj);
    while (head != NULL) {
        ++count;
        head = head->wr_next;
    }
    UNLOCK_WEAKREFS(obj);
    return count;
}

static PyObject *weakref_vectorcall(PyObject *self, PyObject *const *args, size_t nargsf, PyObject *kwnames);

static void
init_weakref(PyWeakReference *self, PyObject *ob, PyObject *callback)
{
    self->hash = -1;
    self->wr_object = ob;
    self->wr_prev = NULL;
    self->wr_next = NULL;
    self->wr_callback = Py_XNewRef(callback);
    self->vectorcall = weakref_vectorcall;
#ifdef Py_GIL_DISABLED
    self->weakrefs_lock = &WEAKREF_LIST_LOCK(ob);
    _PyObject_SetMaybeWeakref(ob);
    _PyObject_SetMaybeWeakref((PyObject *)self);
#endif
}

// Clear the weakref and steal its callback into `callback`, if provided.
static void
clear_weakref_lock_held(PyWeakReference *self, PyObject **callback)
{
    if (self->wr_object != Py_None) {
        PyObject *target = self->wr_object;
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
        if (Py_TYPE(target)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF) {
            if (self->wr_prev == NULL) {
                managed_weakref_set_head_or_remove(
                    managed_weakref_table(), target, self->wr_next);
            }
        }
        else
#endif
        {
            PyWeakReference **list = GET_WEAKREFS_LISTPTR(target);
            if (*list == self) {
                /* If 'self' is the end of the list (and thus self->wr_next ==
                   NULL) then the weakref list itself (and thus the value of *list)
                   will end up being set to NULL. */
                FT_ATOMIC_STORE_PTR(*list, self->wr_next);
            }
        }
        FT_ATOMIC_STORE_PTR(self->wr_object, Py_None);
        if (self->wr_prev != NULL) {
            self->wr_prev->wr_next = self->wr_next;
        }
        if (self->wr_next != NULL) {
            self->wr_next->wr_prev = self->wr_prev;
        }
        self->wr_prev = NULL;
        self->wr_next = NULL;
    }
    if (callback != NULL) {
        *callback = self->wr_callback;
        self->wr_callback = NULL;
    }
}

// Clear the weakref and its callback
static void
clear_weakref(PyObject *op)
{
    PyWeakReference *self = _PyWeakref_CAST(op);
    PyObject *callback = NULL;

    // self->wr_object may be Py_None if the GC cleared the weakref, so lock
    // using the pointer in the weakref.
    LOCK_WEAKREFS_FOR_WR(self);
    clear_weakref_lock_held(self, &callback);
    UNLOCK_WEAKREFS_FOR_WR(self);
    Py_XDECREF(callback);
}


/* Cyclic gc uses this to *just* clear the passed-in reference, leaving
 * the callback intact and uncalled.  It must be possible to call self's
 * tp_dealloc() after calling this, so self has to be left in a sane enough
 * state for that to work.  We expect tp_dealloc to decref the callback
 * then.  The reason for not letting clear_weakref() decref the callback
 * right now is that if the callback goes away, that may in turn trigger
 * another callback (if a weak reference to the callback exists) -- running
 * arbitrary Python code in the middle of gc is a disaster.  The convolution
 * here allows gc to delay triggering such callbacks until the world is in
 * a sane state again.
 */
void
_PyWeakref_ClearRef(PyWeakReference *self)
{
    assert(self != NULL);
    assert(PyWeakref_Check(self));
    clear_weakref_lock_held(self, NULL);
}

static void
weakref_dealloc(PyObject *self)
{
    PyObject_GC_UnTrack(self);
    clear_weakref(self);
    Py_TYPE(self)->tp_free(self);
}


static int
gc_traverse(PyObject *op, visitproc visit, void *arg)
{
    PyWeakReference *self = _PyWeakref_CAST(op);
    Py_VISIT(self->wr_callback);
    return 0;
}


static int
gc_clear(PyObject *op)
{
    PyWeakReference *self = _PyWeakref_CAST(op);
    PyObject *callback;
    // The world is stopped during GC in free-threaded builds. It's safe to
    // call this without holding the lock.
    clear_weakref_lock_held(self, &callback);
    Py_XDECREF(callback);
    return 0;
}


static PyObject *
weakref_vectorcall(PyObject *self, PyObject *const *args,
                   size_t nargsf, PyObject *kwnames)
{
    if (!Py_UNLIKELY(kwnames != NULL || PyVectorcall_NARGS(nargsf) != 0)) {
        PyObject *obj = _PyWeakref_GET_REF(self);
        if (obj == NULL) {
            Py_RETURN_NONE;
        }
        return obj;
    }
    if (!_PyArg_NoKwnames("weakref", kwnames)) {
        return NULL;
    }
    Py_ssize_t nargs = PyVectorcall_NARGS(nargsf);
    if (!_PyArg_CheckPositional("weakref", nargs, 0, 0)) {
        return NULL;
    }
    PyObject *obj = _PyWeakref_GET_REF(self);
    if (obj == NULL) {
        Py_RETURN_NONE;
    }
    return obj;
}

/*[clinic input]
@critical_section
weakref.__hash__
[clinic start generated code]*/

static Py_hash_t
weakref_hash_impl(PyWeakReference *self)
/*[clinic end generated code: output=4904eacaabf902c9 input=703596f4b120e47c]*/
{
    if (self->hash != -1)
        return self->hash;
    PyObject* obj = _PyWeakref_GET_REF((PyObject*)self);
    if (obj == NULL) {
        PyErr_SetString(PyExc_TypeError, "weak object has gone away");
        return -1;
    }
    self->hash = _PyValue_Hash(PyValue_FromObjectBorrow(obj));
    Py_DECREF(obj);
    return self->hash;
}

static PyObject *
weakref_repr(PyObject *self)
{
    PyObject* obj = _PyWeakref_GET_REF(self);
    if (obj == NULL) {
        return PyUnicode_FromFormat("<weakref at %p; dead>", self);
    }

    PyObject *name = _PyObject_LookupSpecial(obj, &_Py_ID(__name__));
    if (name == NULL && PyErr_Occurred()) {
        Py_DECREF(obj);
        return NULL;
    }
    PyObject *repr;
    if (name == NULL || !PyUnicode_Check(name)) {
        repr = PyUnicode_FromFormat(
            "<weakref at %p; to '%T' at %p>",
            self, obj, obj);
    }
    else {
        repr = PyUnicode_FromFormat(
            "<weakref at %p; to '%T' at %p (%U)>",
            self, obj, obj, name);
    }
    Py_DECREF(obj);
    Py_XDECREF(name);
    return repr;
}

/* Weak references only support equality, not ordering. Two weak references
   are equal if the underlying objects are equal. If the underlying object has
   gone away, they are equal if they are identical. */

static PyObject *
weakref_richcompare(PyObject* self, PyObject* other, int op)
{
    if ((op != Py_EQ && op != Py_NE) ||
        !PyWeakref_Check(self) ||
        !PyWeakref_Check(other)) {
        Py_RETURN_NOTIMPLEMENTED;
    }
    PyObject* obj = _PyWeakref_GET_REF(self);
    PyObject* other_obj = _PyWeakref_GET_REF(other);
    if (obj == NULL || other_obj == NULL) {
        Py_XDECREF(obj);
        Py_XDECREF(other_obj);
        int res = (self == other);
        if (op == Py_NE)
            res = !res;
        if (res)
            Py_RETURN_TRUE;
        else
            Py_RETURN_FALSE;
    }
    PyValue res_v = _PyValue_RichCompare(PyValue_FromObjectBorrow(obj),
                                         PyValue_FromObjectBorrow(other_obj), op);
    PyObject* res = PyValue_IsNull(res_v) ? NULL
        : _PyValue_AsObjectStealAt(res_v, BOX_SITE_COMPARE);
    Py_DECREF(obj);
    Py_DECREF(other_obj);
    return res;
}

/* Given the head of an object's list of weak references, extract the
 * two callback-less refs (ref and proxy).  Used to determine if the
 * shared references exist and to determine the back link for newly
 * inserted references.
 */
static void
get_basic_refs(PyWeakReference *head,
               PyWeakReference **refp, PyWeakReference **proxyp)
{
    *refp = NULL;
    *proxyp = NULL;

    if (head != NULL && head->wr_callback == NULL) {
        /* We need to be careful that the "basic refs" aren't
           subclasses of the main types.  That complicates this a
           little. */
        if (PyWeakref_CheckRefExact(head)) {
            *refp = head;
            head = head->wr_next;
        }
        if (head != NULL
            && head->wr_callback == NULL
            && PyWeakref_CheckProxy(head)) {
            *proxyp = head;
            /* head = head->wr_next; */
        }
    }
}

/* Insert 'newref' in the list after 'prev'.  Both must be non-NULL. */
static void
insert_after(PyWeakReference *newref, PyWeakReference *prev)
{
    newref->wr_prev = prev;
    newref->wr_next = prev->wr_next;
    if (prev->wr_next != NULL)
        prev->wr_next->wr_prev = newref;
    prev->wr_next = newref;
}

/* Insert 'newref' at the head of the list; 'list' points to the variable
 * that stores the head.
 */
static void
insert_head(PyWeakReference *newref, PyWeakReference **list)
{
    PyWeakReference *next = *list;

    newref->wr_prev = NULL;
    newref->wr_next = next;
    if (next != NULL)
        next->wr_prev = newref;
    *list = newref;
}

/* See if we can reuse either the basic ref or proxy in list instead of
 * creating a new weakref
 */
static PyWeakReference *
try_reuse_basic_ref(PyWeakReference *list, PyTypeObject *type,
                    PyObject *callback)
{
    if (callback != NULL) {
        return NULL;
    }

    PyWeakReference *ref, *proxy;
    get_basic_refs(list, &ref, &proxy);

    PyWeakReference *cand = NULL;
    if (type == &_PyWeakref_RefType) {
        cand = ref;
    }
    if ((type == &_PyWeakref_ProxyType) ||
        (type == &_PyWeakref_CallableProxyType)) {
        cand = proxy;
    }

    if (cand != NULL && _Py_TryIncref((PyObject *) cand)) {
        return cand;
    }
    return NULL;
}

static int
is_basic_ref(PyWeakReference *ref)
{
    return (ref->wr_callback == NULL) && PyWeakref_CheckRefExact(ref);
}

static int
is_basic_proxy(PyWeakReference *proxy)
{
    return (proxy->wr_callback == NULL) && PyWeakref_CheckProxy(proxy);
}

static int
is_basic_ref_or_proxy(PyWeakReference *wr)
{
    return is_basic_ref(wr) || is_basic_proxy(wr);
}

/* Insert `newref` in the appropriate position in `list` */
static void
insert_weakref(PyWeakReference *newref, PyWeakReference **list)
{
    PyWeakReference *ref, *proxy;
    get_basic_refs(*list, &ref, &proxy);

    PyWeakReference *prev;
    if (is_basic_ref(newref)) {
        prev = NULL;
    }
    else if (is_basic_proxy(newref)) {
        prev = ref;
    }
    else {
        prev = (proxy == NULL) ? ref : proxy;
    }

    if (prev == NULL) {
        insert_head(newref, list);
    }
    else {
        insert_after(newref, prev);
    }
}

static PyWeakReference *
allocate_weakref(PyTypeObject *type, PyObject *obj, PyObject *callback)
{
    PyWeakReference *newref = (PyWeakReference *) type->tp_alloc(type, 0);
    if (newref == NULL) {
        return NULL;
    }
    init_weakref(newref, obj, callback);
    return newref;
}

static PyWeakReference *
get_or_create_weakref(PyTypeObject *type, PyObject *obj, PyObject *callback)
{
    if (!_PyType_SUPPORTS_WEAKREFS(Py_TYPE(obj))) {
        PyErr_Format(PyExc_TypeError,
                     "cannot create weak reference to '%s' object",
                     Py_TYPE(obj)->tp_name);
        return NULL;
    }
    if (callback == Py_None) {
        callback = NULL;
    }
    if (callback != NULL && !PyCallable_Check(callback)) {
        PyErr_Format(PyExc_TypeError,
                     "callback must be callable or None, not '%T'",
                     callback);
        return NULL;
    }
    if (callback != NULL) {
        _PyCode_PrelowerCallableGraph(callback, NULL);
    }

#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    if (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF) {
        if ((type == &_PyWeakref_RefType) ||
            (type == &_PyWeakref_ProxyType) ||
            (type == &_PyWeakref_CallableProxyType))
        {
            PyWeakReference *head = _PyWeakref_GetManagedHead(obj);
            PyWeakReference *basic_ref = try_reuse_basic_ref(head, type, callback);
            if (basic_ref != NULL) {
                return basic_ref;
            }
        }
        PyWeakReference *newref = allocate_weakref(type, obj, callback);
        if (newref == NULL) {
            return NULL;
        }
        struct _Py_managed_weakref_entry *entry =
            managed_weakref_get_or_insert(managed_weakref_table(), obj);
        if (entry == NULL) {
            newref->wr_object = Py_None;
            Py_DECREF(newref);
            return (PyWeakReference *)PyErr_NoMemory();
        }
        insert_weakref(newref, &entry->head);
        obj->ob_flags |= _Py_OBJ_HAS_WEAKREFS;
        return newref;
    }
#endif

    PyWeakReference **list = GET_WEAKREFS_LISTPTR(obj);
    if ((type == &_PyWeakref_RefType) ||
        (type == &_PyWeakref_ProxyType) ||
        (type == &_PyWeakref_CallableProxyType))
    {
        LOCK_WEAKREFS(obj);
        PyWeakReference *basic_ref = try_reuse_basic_ref(*list, type, callback);
        if (basic_ref != NULL) {
            UNLOCK_WEAKREFS(obj);
            return basic_ref;
        }
        PyWeakReference *newref = allocate_weakref(type, obj, callback);
        if (newref == NULL) {
            UNLOCK_WEAKREFS(obj);
            return NULL;
        }
        insert_weakref(newref, list);
        UNLOCK_WEAKREFS(obj);
        return newref;
    }
    else {
        // We may not be able to safely allocate inside the lock
        PyWeakReference *newref = allocate_weakref(type, obj, callback);
        if (newref == NULL) {
            return NULL;
        }
        LOCK_WEAKREFS(obj);
        insert_weakref(newref, list);
        UNLOCK_WEAKREFS(obj);
        return newref;
    }
}

static int
parse_weakref_init_args(const char *funcname, PyObject *args, PyObject *kwargs,
                        PyObject **obp, PyObject **callbackp)
{
    return PyArg_UnpackTuple(args, funcname, 1, 2, obp, callbackp);
}

static PyObject *
weakref___new__(PyTypeObject *type, PyObject *args, PyObject *kwargs)
{
    PyObject *ob, *callback = NULL;
    if (parse_weakref_init_args("__new__", args, kwargs, &ob, &callback)) {
        return (PyObject *)get_or_create_weakref(type, ob, callback);
    }
    return NULL;
}

static int
weakref___init__(PyObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *tmp;

    if (!_PyArg_NoKeywords("ref", kwargs))
        return -1;

    if (parse_weakref_init_args("__init__", args, kwargs, &tmp, &tmp))
        return 0;
    else
        return -1;
}


static PyMemberDef weakref_members[] = {
    {"__callback__", _Py_T_OBJECT, offsetof(PyWeakReference, wr_callback), Py_READONLY},
    {NULL} /* Sentinel */
};

static PyMethodDef weakref_methods[] = {
    {"__class_getitem__",    Py_GenericAlias,
    METH_O|METH_CLASS,
    PyDoc_STR("Weakrefs are generic over the type of the referenced object.")},
    {NULL} /* Sentinel */
};

PyTypeObject
_PyWeakref_RefType = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    .tp_name = "weakref.ReferenceType",
    .tp_basicsize = sizeof(PyWeakReference),
    .tp_dealloc = weakref_dealloc,
    .tp_vectorcall_offset = offsetof(PyWeakReference, vectorcall),
    .tp_call = PyVectorcall_Call,
    .tp_repr = weakref_repr,
    .tp_hash = weakref_hash,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
                Py_TPFLAGS_HAVE_VECTORCALL | Py_TPFLAGS_BASETYPE,
    .tp_traverse = gc_traverse,
    .tp_clear = gc_clear,
    .tp_richcompare = weakref_richcompare,
    .tp_methods = weakref_methods,
    .tp_members = weakref_members,
    .tp_init = weakref___init__,
    .tp_alloc = PyType_GenericAlloc,
    .tp_new = weakref___new__,
    .tp_free = PyObject_GC_Del,
};


static bool
proxy_check_ref(PyObject *obj)
{
    if (obj == NULL) {
        PyErr_SetString(PyExc_ReferenceError,
                        "weakly-referenced object no longer exists");
        return false;
    }
    return true;
}


/* Return a new reference to a live proxy's referent, or to the object itself
 * if it is not a proxy. Raise ReferenceError for a dead proxy.
 */
static PyObject *
proxy_unwrap(PyObject *obj)
{
    if (PyWeakref_CheckProxy(obj)) {
        PyObject *referent = _PyWeakref_GET_REF(obj);
        if (!proxy_check_ref(referent)) {
            return NULL;
        }
        return referent;
    }
    return Py_NewRef(obj);
}

#define UNWRAP(o) \
        o = proxy_unwrap(o); \
        if (o == NULL) { \
            return NULL; \
        }

/* Note that the third arg needs to be checked for NULL since the tp_call
 * slot can receive NULL for this arg.
 */
#define WRAP_TERNARY(method, generic) \
    static PyObject * \
    method(PyObject *proxy, PyObject *v, PyObject *w) { \
        UNWRAP(proxy); \
        v = proxy_unwrap(v); \
        if (v == NULL) { \
            Py_DECREF(proxy); \
            return NULL; \
        } \
        if (w != NULL) { \
            w = proxy_unwrap(w); \
            if (w == NULL) { \
                Py_DECREF(proxy); \
                Py_DECREF(v); \
                return NULL; \
            } \
        } \
        PyObject* res = generic(proxy, v, w); \
        Py_DECREF(proxy); \
        Py_DECREF(v); \
        Py_XDECREF(w); \
        return res; \
    }

/* The value forms of the operators: the referents are objects here, so the
   operands are borrowed from them and the result leaves as an object at
   the slot. */
#define WRAP_VUNARY(method, generic, SITE) \
    static PyObject * \
    method(PyObject *proxy) { \
        UNWRAP(proxy); \
        PyObject* res = _PyValue_AsObjectResultAt( \
            generic(PyValue_FromObjectBorrow(proxy)), SITE); \
        Py_DECREF(proxy); \
        return res; \
    }

#define WRAP_VBINARY(method, generic, SITE) \
    static PyObject * \
    method(PyObject *x, PyObject *y) { \
        UNWRAP(x); \
        y = proxy_unwrap(y); \
        if (y == NULL) { \
            Py_DECREF(x); \
            return NULL; \
        } \
        PyObject* res = _PyValue_AsObjectResultAt( \
            generic(PyValue_FromObjectBorrow(x), \
                    PyValue_FromObjectBorrow(y)), SITE); \
        Py_DECREF(x); \
        Py_DECREF(y); \
        return res; \
    }

/* A name is an object (the attribute name), not an operand. */
#define WRAP_VGETATTR(method, generic, SITE) \
    static PyObject * \
    method(PyObject *x, PyObject *y) { \
        UNWRAP(x); \
        y = proxy_unwrap(y); \
        if (y == NULL) { \
            Py_DECREF(x); \
            return NULL; \
        } \
        PyObject* res = _PyValue_AsObjectResultAt( \
            generic(PyValue_FromObjectBorrow(x), y), SITE); \
        Py_DECREF(x); \
        Py_DECREF(y); \
        return res; \
    }

/* The modulus argument of a power slot is None, never NULL. */
#define WRAP_VPOWER(method, generic) \
    static PyObject * \
    method(PyObject *proxy, PyObject *v, PyObject *w) { \
        UNWRAP(proxy); \
        v = proxy_unwrap(v); \
        if (v == NULL) { \
            Py_DECREF(proxy); \
            return NULL; \
        } \
        if (w != NULL) { \
            w = proxy_unwrap(w); \
            if (w == NULL) { \
                Py_DECREF(proxy); \
                Py_DECREF(v); \
                return NULL; \
            } \
        } \
        PyValueBorrow z = PyValue_Borrow(PyValue_None); \
        if (w != NULL) { \
            z = PyValue_FromObjectBorrow(w); \
        } \
        PyObject* res = _PyValue_AsObjectResultAt( \
            generic(PyValue_FromObjectBorrow(proxy), \
                    PyValue_FromObjectBorrow(v), z), BOX_SITE_NUMBER); \
        Py_DECREF(proxy); \
        Py_DECREF(v); \
        Py_XDECREF(w); \
        return res; \
    }

#define WRAP_METHOD(method, SPECIAL) \
    static PyObject * \
    method(PyObject *proxy, PyObject *Py_UNUSED(ignored)) { \
            UNWRAP(proxy); \
            PyObject* res = PyObject_CallMethodNoArgs(proxy, &_Py_ID(SPECIAL)); \
            Py_DECREF(proxy); \
            return res; \
        }


/* direct slots */

WRAP_VGETATTR(proxy_getattr, _PyValue_GetAttr, BOX_SITE_ATTRIBUTE)
static PyObject *
proxy_str(PyObject *proxy) {
    UNWRAP(proxy);
    PyObject* res = _PyValue_Str(PyValue_FromObjectBorrow(proxy));
    Py_DECREF(proxy);
    return res;
}
WRAP_TERNARY(proxy_call, PyObject_Call)

static PyObject *
proxy_repr(PyObject *proxy)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    PyObject *repr;
    if (obj != NULL) {
        repr = PyUnicode_FromFormat(
            "<weakproxy at %p; to '%T' at %p>",
            proxy, obj, obj);
        Py_DECREF(obj);
    }
    else {
        repr = PyUnicode_FromFormat(
            "<weakproxy at %p; dead>",
            proxy);
    }
    return repr;
}


static int
proxy_setattr(PyObject *proxy, PyObject *name, PyObject *value)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(obj)) {
        return -1;
    }
    int res = _PyValue_SetAttr(PyValue_FromObjectBorrow(obj), name, PyValue_FromObjectBorrow(value));
    Py_DECREF(obj);
    return res;
}

static PyObject *
proxy_richcompare(PyObject *proxy, PyObject *v, int op)
{
    UNWRAP(proxy);
    v = proxy_unwrap(v);
    if (v == NULL) {
        Py_DECREF(proxy);
        return NULL;
    }
    PyObject* res = _PyValue_AsObjectResultAt(
        _PyValue_RichCompare(PyValue_FromObjectBorrow(proxy),
                             PyValue_FromObjectBorrow(v), op), BOX_SITE_COMPARE);
    Py_DECREF(proxy);
    Py_DECREF(v);
    return res;
}

/* number slots */
WRAP_VBINARY(proxy_add, _PyValue_Add, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_sub, _PyValue_Subtract, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_mul, _PyValue_Multiply, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_floor_div, _PyValue_FloorDivide, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_true_div, _PyValue_TrueDivide, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_mod, _PyValue_Remainder, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_divmod, _PyValue_Divmod, BOX_SITE_NUMBER)
WRAP_VPOWER(proxy_pow, _PyValue_Power)
WRAP_VUNARY(proxy_neg, _PyValue_Negative, BOX_SITE_NUMBER)
WRAP_VUNARY(proxy_pos, _PyValue_Positive, BOX_SITE_NUMBER)
WRAP_VUNARY(proxy_abs, _PyValue_Absolute, BOX_SITE_NUMBER)
WRAP_VUNARY(proxy_invert, _PyValue_Invert, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_lshift, _PyValue_Lshift, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_rshift, _PyValue_Rshift, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_and, _PyValue_And, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_xor, _PyValue_Xor, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_or, _PyValue_Or, BOX_SITE_NUMBER)
WRAP_VUNARY(proxy_int, _PyValue_Long, BOX_SITE_NUMBER)
WRAP_VUNARY(proxy_float, _PyValue_Float, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_iadd, _PyValue_InPlaceAdd, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_isub, _PyValue_InPlaceSubtract, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_imul, _PyValue_InPlaceMultiply, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_ifloor_div, _PyValue_InPlaceFloorDivide, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_itrue_div, _PyValue_InPlaceTrueDivide, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_imod, _PyValue_InPlaceRemainder, BOX_SITE_NUMBER)
WRAP_VPOWER(proxy_ipow, _PyValue_InPlacePower)
WRAP_VBINARY(proxy_ilshift, _PyValue_InPlaceLshift, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_irshift, _PyValue_InPlaceRshift, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_iand, _PyValue_InPlaceAnd, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_ixor, _PyValue_InPlaceXor, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_ior, _PyValue_InPlaceOr, BOX_SITE_NUMBER)
WRAP_VUNARY(proxy_index, _PyValue_IndexExact, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_matmul, _PyValue_MatrixMultiply, BOX_SITE_NUMBER)
WRAP_VBINARY(proxy_imatmul, _PyValue_InPlaceMatrixMultiply, BOX_SITE_NUMBER)

static int
proxy_bool(PyObject *proxy)
{
    PyObject *o = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(o)) {
        return -1;
    }
    int res = _PyValue_IsTrue(PyValue_FromObjectBorrow(o));
    Py_DECREF(o);
    return res;
}

static void
proxy_dealloc(PyObject *self)
{
    PyObject_GC_UnTrack(self);
    clear_weakref(self);
    PyObject_GC_Del(self);
}

/* sequence slots */

static int
proxy_contains(PyObject *proxy, PyObject *value)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(obj)) {
        return -1;
    }
    int res = _PyValue_Contains(PyValue_FromObjectBorrow(obj), PyValue_FromObjectBorrow(value));
    Py_DECREF(obj);
    return res;
}

/* mapping slots */

static Py_ssize_t
proxy_length(PyObject *proxy)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(obj)) {
        return -1;
    }
    Py_ssize_t res = _PyValue_Size(PyValue_FromObjectBorrow(obj));
    Py_DECREF(obj);
    return res;
}

WRAP_VBINARY(proxy_getitem, _PyValue_GetItem, BOX_SITE_SEQUENCE)

static int
proxy_setitem(PyObject *proxy, PyObject *key, PyObject *value)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(obj)) {
        return -1;
    }
    int res;
    if (value == NULL) {
        res = _PyValue_DelItem(PyValue_FromObjectBorrow(obj), PyValue_FromObjectBorrow(key));
    } else {
        res = _PyValue_SetItem(PyValue_FromObjectBorrow(obj), PyValue_FromObjectBorrow(key), PyValue_FromObjectBorrow(value));
    }
    Py_DECREF(obj);
    return res;
}

/* iterator slots */

static PyObject *
proxy_iter(PyObject *proxy)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(obj)) {
        return NULL;
    }
    PyObject* res = _PyValue_GetIter(PyValue_FromObjectBorrow(obj));
    Py_DECREF(obj);
    return res;
}

static PyObject *
proxy_iternext(PyObject *proxy)
{
    PyObject *obj = _PyWeakref_GET_REF(proxy);
    if (!proxy_check_ref(obj)) {
        return NULL;
    }
    if (!PyIter_Check(obj)) {
        PyErr_Format(PyExc_TypeError,
            "Weakref proxy referenced a non-iterator '%.200s' object",
            Py_TYPE(obj)->tp_name);
        Py_DECREF(obj);
        return NULL;
    }
    PyObject* res = PyIter_Next(obj);
    Py_DECREF(obj);
    return res;
}


WRAP_METHOD(proxy_bytes, __bytes__)
WRAP_METHOD(proxy_reversed, __reversed__)


static PyMethodDef proxy_methods[] = {
        {"__bytes__", proxy_bytes, METH_NOARGS},
        {"__reversed__", proxy_reversed, METH_NOARGS},
        {NULL, NULL}
};


static PyNumberMethods proxy_as_number = {
    proxy_add,              /*nb_add*/
    proxy_sub,              /*nb_subtract*/
    proxy_mul,              /*nb_multiply*/
    proxy_mod,              /*nb_remainder*/
    proxy_divmod,           /*nb_divmod*/
    proxy_pow,              /*nb_power*/
    proxy_neg,              /*nb_negative*/
    proxy_pos,              /*nb_positive*/
    proxy_abs,              /*nb_absolute*/
    proxy_bool,             /*nb_bool*/
    proxy_invert,           /*nb_invert*/
    proxy_lshift,           /*nb_lshift*/
    proxy_rshift,           /*nb_rshift*/
    proxy_and,              /*nb_and*/
    proxy_xor,              /*nb_xor*/
    proxy_or,               /*nb_or*/
    proxy_int,              /*nb_int*/
    0,                      /*nb_reserved*/
    proxy_float,            /*nb_float*/
    proxy_iadd,             /*nb_inplace_add*/
    proxy_isub,             /*nb_inplace_subtract*/
    proxy_imul,             /*nb_inplace_multiply*/
    proxy_imod,             /*nb_inplace_remainder*/
    proxy_ipow,             /*nb_inplace_power*/
    proxy_ilshift,          /*nb_inplace_lshift*/
    proxy_irshift,          /*nb_inplace_rshift*/
    proxy_iand,             /*nb_inplace_and*/
    proxy_ixor,             /*nb_inplace_xor*/
    proxy_ior,              /*nb_inplace_or*/
    proxy_floor_div,        /*nb_floor_divide*/
    proxy_true_div,         /*nb_true_divide*/
    proxy_ifloor_div,       /*nb_inplace_floor_divide*/
    proxy_itrue_div,        /*nb_inplace_true_divide*/
    proxy_index,            /*nb_index*/
    proxy_matmul,           /*nb_matrix_multiply*/
    proxy_imatmul,          /*nb_inplace_matrix_multiply*/
};

static PySequenceMethods proxy_as_sequence = {
    proxy_length,               /*sq_length*/
    0,                          /*sq_concat*/
    0,                          /*sq_repeat*/
    0,                          /*sq_item*/
    0,                          /*sq_slice*/
    0,                          /*sq_ass_item*/
    0,                          /*sq_ass_slice*/
    proxy_contains,             /* sq_contains */
};

static PyMappingMethods proxy_as_mapping = {
    proxy_length,                 /*mp_length*/
    proxy_getitem,                /*mp_subscript*/
    proxy_setitem,                /*mp_ass_subscript*/
};


PyTypeObject
_PyWeakref_ProxyType = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "weakref.ProxyType",
    sizeof(PyWeakReference),
    0,
    /* methods */
    proxy_dealloc,                      /* tp_dealloc */
    0,                                  /* tp_vectorcall_offset */
    0,                                  /* tp_getattr */
    0,                                  /* tp_setattr */
    0,                                  /* tp_as_async */
    proxy_repr,                         /* tp_repr */
    &proxy_as_number,                   /* tp_as_number */
    &proxy_as_sequence,                 /* tp_as_sequence */
    &proxy_as_mapping,                  /* tp_as_mapping */
// Notice that tp_hash is intentionally omitted as proxies are "mutable" (when the reference dies).
    0,                                  /* tp_hash */
    0,                                  /* tp_call */
    proxy_str,                          /* tp_str */
    proxy_getattr,                      /* tp_getattro */
    proxy_setattr,                      /* tp_setattro */
    0,                                  /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, /* tp_flags */
    0,                                  /* tp_doc */
    gc_traverse,                        /* tp_traverse */
    gc_clear,                           /* tp_clear */
    proxy_richcompare,                  /* tp_richcompare */
    0,                                  /* tp_weaklistoffset */
    proxy_iter,                         /* tp_iter */
    proxy_iternext,                     /* tp_iternext */
    proxy_methods,                      /* tp_methods */
};


PyTypeObject
_PyWeakref_CallableProxyType = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "weakref.CallableProxyType",
    sizeof(PyWeakReference),
    0,
    /* methods */
    proxy_dealloc,                      /* tp_dealloc */
    0,                                  /* tp_vectorcall_offset */
    0,                                  /* tp_getattr */
    0,                                  /* tp_setattr */
    0,                                  /* tp_as_async */
    proxy_repr,                         /* tp_repr */
    &proxy_as_number,                   /* tp_as_number */
    &proxy_as_sequence,                 /* tp_as_sequence */
    &proxy_as_mapping,                  /* tp_as_mapping */
    0,                                  /* tp_hash */
    proxy_call,                         /* tp_call */
    proxy_str,                          /* tp_str */
    proxy_getattr,                      /* tp_getattro */
    proxy_setattr,                      /* tp_setattro */
    0,                                  /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, /* tp_flags */
    0,                                  /* tp_doc */
    gc_traverse,                        /* tp_traverse */
    gc_clear,                           /* tp_clear */
    proxy_richcompare,                  /* tp_richcompare */
    0,                                  /* tp_weaklistoffset */
    proxy_iter,                         /* tp_iter */
    proxy_iternext,                     /* tp_iternext */
};

PyObject *
PyWeakref_NewRef(PyObject *ob, PyObject *callback)
{
    return (PyObject *)get_or_create_weakref(&_PyWeakref_RefType, ob,
                                             callback);
}

PyObject *
PyWeakref_NewProxy(PyObject *ob, PyObject *callback)
{
    PyTypeObject *type = &_PyWeakref_ProxyType;
    if (PyCallable_Check(ob)) {
        type = &_PyWeakref_CallableProxyType;
    }
    return (PyObject *)get_or_create_weakref(type, ob, callback);
}

int
PyWeakref_IsDead(PyObject *ref)
{
    if (ref == NULL) {
        PyErr_BadInternalCall();
        return -1;
    }
    if (!PyWeakref_Check(ref)) {
        PyErr_Format(PyExc_TypeError, "expected a weakref, got %T", ref);
        return -1;
    }
    return _PyWeakref_IS_DEAD(ref);
}

int
PyWeakref_GetRef(PyObject *ref, PyObject **pobj)
{
    if (ref == NULL) {
        *pobj = NULL;
        PyErr_BadInternalCall();
        return -1;
    }
    if (!PyWeakref_Check(ref)) {
        *pobj = NULL;
        PyErr_SetString(PyExc_TypeError, "expected a weakref");
        return -1;
    }
    *pobj = _PyWeakref_GET_REF(ref);
    return (*pobj != NULL);
}


/* removed in 3.15, but kept for stable ABI compatibility */
PyAPI_FUNC(PyObject *)
PyWeakref_GetObject(PyObject *ref)
{
    if (ref == NULL || !PyWeakref_Check(ref)) {
        PyErr_BadInternalCall();
        return NULL;
    }
    PyObject *obj = _PyWeakref_GET_REF(ref);
    if (obj == NULL) {
        return Py_None;
    }
    Py_DECREF(obj);
    return obj;  // borrowed reference
}

/* This function is called by the tp_dealloc handler to clear weak references.
 *
 * This clears the weak references to 'object' and queues the callbacks of
 * those that have one, which run at the thread's next drain point.
 */
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
static void
clear_managed_weakrefs(PyObject *object)
{
    /* Pop from managed_weakref_table() and clear _Py_OBJ_HAS_WEAKREFS BEFORE
       clearing, queuing, or invoking any weakref callback (re-entrancy safe). */
    PyWeakReference *head = managed_weakref_pop(managed_weakref_table(), object);
    object->ob_flags &= (uint16_t)~_Py_OBJ_HAS_WEAKREFS;
    assert(head != NULL);
    if (head == NULL) {
        return;
    }

    /* Pass 1 (no Python execution, no decrefs, no sync drain):
     * mark every weakref dead, unlink wr_prev/wr_next, detach wr_callback,
     * and enqueue every live weakref's callback before running any of them.
     * Dying weakrefs (refcount 0 / parked in trashcan) keep their
     * wr_callback for their own tp_dealloc -> clear_weakref() to release. */
    PyThreadState *tstate = _PyThreadState_GET();
    bool pushed_callback = false;
    for (PyWeakReference *cur = head; cur != NULL; ) {
        PyWeakReference *next = cur->wr_next;
        FT_ATOMIC_STORE_PTR(cur->wr_object, Py_None);
        cur->wr_prev = NULL;
        cur->wr_next = NULL;
        if (cur->wr_callback != NULL && _Py_TryIncref((PyObject *)cur)) {
            PyObject *cb = cur->wr_callback;
            cur->wr_callback = NULL;
            if (tstate != NULL) {
                _PyFinalizerQueue_PushCallbackNoDrain(
                    tstate, (PyObject *)cur, cb);
                pushed_callback = true;
            }
            else {
                _PyFinalizerQueue_PushCallback(NULL, (PyObject *)cur, cb);
            }
        }
        cur = next;
    }

    /* Pass 2: during synchronous C shutdown teardown, drain queued callbacks
     * once every peer weakref on 'object' has been cleared and detached. */
    if (pushed_callback &&
        Py_UNLIKELY(_PyFinalizerQueue_CanRunSyncDuringShutdown(tstate)))
    {
        _PyFinalizerQueue_Drain(tstate);
    }
}
#endif

void
PyObject_ClearWeakRefs(PyObject *object)
{
    PyWeakReference **list;

    if (object == NULL
        || !_PyType_SUPPORTS_WEAKREFS(Py_TYPE(object))
        || Py_REFCNT(object) != 0
        )
    {
        PyErr_BadInternalCall();
        return;
    }

#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    if (Py_TYPE(object)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF) {
        if (!Py_UNLIKELY(object->ob_flags & _Py_OBJ_HAS_WEAKREFS)) {
            return;
        }
        clear_managed_weakrefs(object);
        return;
    }
#endif

    list = GET_WEAKREFS_LISTPTR(object);
    if (FT_ATOMIC_LOAD_PTR(*list) == NULL) {
        // Fast path for the common case
        return;
    }

    /* Remove the callback-less basic and proxy references, which always appear
       at the head of the list.
    */
    for (int done = 0; !done;) {
        LOCK_WEAKREFS(object);
        if (*list != NULL && is_basic_ref_or_proxy(*list)) {
            PyObject *callback;
            clear_weakref_lock_held(*list, &callback);
            assert(callback == NULL);
        }
        done = (*list == NULL) || !is_basic_ref_or_proxy(*list);
        UNLOCK_WEAKREFS(object);
    }

    /* Deal with non-canonical (subtypes or refs with callbacks) references.
       Pass 1: unlink and clear every remaining weakref, detach each live
       weakref's callback, and enqueue it without draining (zero decrefs and
       no Python execution mid-loop).  Dying weakrefs (refcount 0) keep their
       wr_callback for their own weakref_dealloc() -> clear_weakref(). */
    PyThreadState *tstate = _PyThreadState_GET();
    bool pushed_callback = false;
    for (int done = 0; !done;) {
        PyObject *callback = NULL;
        PyObject *ref = NULL;
        LOCK_WEAKREFS(object);
        PyWeakReference *cur = *list;
        if (cur != NULL) {
            if (cur->wr_callback != NULL && _Py_TryIncref((PyObject *)cur)) {
                ref = (PyObject *)cur;
                clear_weakref_lock_held(cur, &callback);
            }
            else {
                clear_weakref_lock_held(cur, NULL);
            }
        }
        done = (*list == NULL);
        UNLOCK_WEAKREFS(object);

        if (ref != NULL && callback != NULL) {
            if (tstate != NULL) {
                _PyFinalizerQueue_PushCallbackNoDrain(tstate, ref, callback);
                pushed_callback = true;
            }
            else {
                _PyFinalizerQueue_PushCallback(NULL, ref, callback);
            }
        }
        else {
            Py_XDECREF(ref);
            Py_XDECREF(callback);
        }
    }

    /* Pass 2: during synchronous C shutdown teardown, drain queued callbacks
     * once every peer weakref on 'object' has been cleared and detached. */
    if (pushed_callback &&
        Py_UNLIKELY(_PyFinalizerQueue_CanRunSyncDuringShutdown(tstate)))
    {
        _PyFinalizerQueue_Drain(tstate);
    }
}

void
PyUnstable_Object_ClearWeakRefsNoCallbacks(PyObject *obj)
{
    if (_PyType_SUPPORTS_WEAKREFS(Py_TYPE(obj))) {
        _PyWeakref_ClearWeakRefsNoCallbacks(obj);
    }
}

/* This function is called by _PyStaticType_Dealloc() to clear weak references.
 *
 * This is called at the end of runtime finalization, so we can just
 * wipe out the type's weaklist.  We don't bother with callbacks
 * or anything else.
 */
void
_PyStaticType_ClearWeakRefs(PyInterpreterState *interp, PyTypeObject *type)
{
    managed_static_type_state *state = _PyStaticType_GetState(interp, type);
    PyObject **list = _PyStaticType_GET_WEAKREFS_LISTPTR(state);
    // This is safe to do without holding the lock in free-threaded builds;
    // there is only one thread running and no new threads can be created.
    while (*list) {
        _PyWeakref_ClearRef((PyWeakReference *)*list);
    }
}

void
_PyWeakref_ClearWeakRefsNoCallbacks(PyObject *obj)
{
#ifdef _Py_OUT_OF_LINE_MANAGED_WEAKREF
    if (Py_TYPE(obj)->tp_flags & Py_TPFLAGS_MANAGED_WEAKREF) {
        if (!Py_UNLIKELY(obj->ob_flags & _Py_OBJ_HAS_WEAKREFS)) {
            return;
        }
        PyWeakReference *head = managed_weakref_pop(managed_weakref_table(), obj);
        obj->ob_flags &= (uint16_t)~_Py_OBJ_HAS_WEAKREFS;
        assert(head != NULL);
        for (PyWeakReference *cur = head; cur != NULL; ) {
            PyWeakReference *next = cur->wr_next;
            FT_ATOMIC_STORE_PTR(cur->wr_object, Py_None);
            cur->wr_prev = NULL;
            cur->wr_next = NULL;
            cur = next;
        }
        return;
    }
#endif
    /* Modeled after GET_WEAKREFS_LISTPTR().

       This is never triggered for static types so we can avoid the
       (slightly) more costly _PyObject_GET_WEAKREFS_LISTPTR(). */
    PyWeakReference **list = _PyObject_GET_WEAKREFS_LISTPTR_FROM_OFFSET(obj);
    LOCK_WEAKREFS(obj);
    while (*list) {
        _PyWeakref_ClearRef(*list);
    }
    UNLOCK_WEAKREFS(obj);
}

int
_PyWeakref_IsDead(PyObject *weakref)
{
    return _PyWeakref_IS_DEAD(weakref);
}
