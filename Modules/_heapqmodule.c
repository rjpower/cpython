/* Drop in replacement for heapq.py

C implementation derived directly from heapq.py in Py2.3
which was written by Kevin O'Connor, augmented by Tim Peters,
annotated by François Pinard, and converted to C by Raymond Hettinger.

*/

#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#define Py_VALUE_CORE 1
#include "Python.h"
#include "pycore_list.h"          // _PyList_ITEMS(), _PyList_AppendTakeRef()
#include "pycore_value.h"         // PyValue_DUP(), _PyValue_AsObjectAt()
#include "pycore_value_ops.h"     // _PyValue_RichCompareBool()
#include "pycore_value_slots.h"// _PyValue_FromObjectResult()

#include "clinic/_heapqmodule.c.h"


/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module _heapq
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=d7cca0a2e4c0ceb3]*/

/* Non-reentrant borrowed `<` fast path for inline numbers and exact tuples
 * whose differing prefix elements are inline numbers (int51 or non-NaN double).
 * Returns 1 if a < b, 0 if !(a < b), or -1 to fall back to owning
 * _PyValue_RichCompareBool (handling NaN, boxed ints, subclasses, custom __lt__,
 * or arbitrary objects). Never allocates, runs Python, or mutates the heap. */
static inline int
heapq_try_fast_lt_borrowed(PyValueBorrow a, PyValueBorrow b)
{
    if (PyValue_IsInline(a) && PyValue_IsInline(b)) {
        if (PyValue_BothInlineInt(a, b)) {
            return _PyValue_IntScaled(a) < _PyValue_IntScaled(b);
        }
        double da = 0.0, db = 0.0;
        PyValue_FloatOperandValues(a, b, &da, &db);
        return da < db;
    }
    if (PyValue_IsObject(a) && PyValue_IsObject(b)) {
        PyObject *oa = PyValue_AsKnownObjectBorrow(a);
        PyObject *ob = PyValue_AsKnownObjectBorrow(b);
        if (PyTuple_CheckExact(oa) && PyTuple_CheckExact(ob)) {
            PyTupleObject *va = (PyTupleObject *)oa;
            PyTupleObject *vb = (PyTupleObject *)ob;
            Py_ssize_t na = Py_SIZE(va);
            Py_ssize_t nb = Py_SIZE(vb);
            Py_ssize_t n = na < nb ? na : nb;
            for (Py_ssize_t i = 0; i < n; i++) {
                PyValue vi = va->ob_item[i];
                PyValue wi = vb->ob_item[i];
                if (PyValue_Is(vi, wi)) {
                    continue;
                }
                if (PyValue_IsInline(vi) && PyValue_IsInline(wi)) {
                    if (PyValue_BothInlineInt(vi, wi)) {
                        return _PyValue_IntScaled(vi) < _PyValue_IntScaled(wi);
                    }
                    double da = 0.0, db = 0.0;
                    PyValue_FloatOperandValues(vi, wi, &da, &db);
                    if (da == db) {
                        continue;
                    }
                    return da < db;
                }
                return -1;
            }
            return na < nb;
        }
    }
    return -1;
}

static int
siftdown(PyListObject *heap, Py_ssize_t startpos, Py_ssize_t pos)
{
    PyValue newitem, parent;
    PyValue *arr, tmp;
    Py_ssize_t parentpos, size;
    int cmp;

    assert(PyList_Check(heap));
    size = PyList_GET_SIZE(heap);
    if (pos >= size) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return -1;
    }

    /* Follow the path to the root, moving parents down until finding
       a place newitem fits. */
    while (pos > startpos) {
        parentpos = (pos - 1) >> 1;
        arr = _PyList_ITEMS(heap);
        cmp = heapq_try_fast_lt_borrowed(PyValue_Borrow(arr[pos]),
                                         PyValue_Borrow(arr[parentpos]));
        if (cmp < 0) {
            newitem = _PyList_GetValue(heap, pos);
            if (PyValue_IsNull(newitem)) {
                return -1;
            }
            parent = _PyList_GetValue(heap, parentpos);
            if (PyValue_IsNull(parent)) {
                PyValue_CLOSE(newitem);
                return -1;
            }
            cmp = _PyValue_RichCompareBool(newitem, parent, Py_LT);
            PyValue_CLOSE(parent);
            PyValue_CLOSE(newitem);
            if (cmp < 0)
                return -1;
            if (size != PyList_GET_SIZE(heap)) {
                PyErr_SetString(PyExc_RuntimeError,
                                "list changed size during iteration");
                return -1;
            }
            arr = _PyList_ITEMS(heap);
        }
        if (cmp == 0)
            break;
        /* Swapping two slots moves values and needs no refcount change. */
        tmp = arr[parentpos];
        arr[parentpos] = arr[pos];
        arr[pos] = tmp;
        pos = parentpos;
    }
    return 0;
}

static int
siftup(PyListObject *heap, Py_ssize_t pos)
{
    Py_ssize_t startpos, endpos, childpos, limit;
    PyValue a, b;
    PyValue *arr, tmp;
    int cmp;

    assert(PyList_Check(heap));
    endpos = PyList_GET_SIZE(heap);
    startpos = pos;
    if (pos >= endpos) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return -1;
    }

    /* Bubble up the smaller child until hitting a leaf. */
    limit = endpos >> 1;         /* smallest pos that has no child */
    while (pos < limit) {
        /* Set childpos to index of smaller child.   */
        childpos = 2*pos + 1;    /* leftmost child position  */
        arr = _PyList_ITEMS(heap);
        if (childpos + 1 < endpos) {
            cmp = heapq_try_fast_lt_borrowed(PyValue_Borrow(arr[childpos]),
                                             PyValue_Borrow(arr[childpos + 1]));
            if (cmp < 0) {
                a = _PyList_GetValue(heap, childpos);
                if (PyValue_IsNull(a)) {
                    return -1;
                }
                b = _PyList_GetValue(heap, childpos + 1);
                if (PyValue_IsNull(b)) {
                    PyValue_CLOSE(a);
                    return -1;
                }
                cmp = _PyValue_RichCompareBool(a, b, Py_LT);
                PyValue_CLOSE(a);
                PyValue_CLOSE(b);
                if (cmp < 0)
                    return -1;
                if (endpos != PyList_GET_SIZE(heap)) {
                    PyErr_SetString(PyExc_RuntimeError,
                                    "list changed size during iteration");
                    return -1;
                }
                arr = _PyList_ITEMS(heap);
            }
            childpos += ((unsigned)cmp ^ 1);   /* increment when cmp==0 */
        }
        /* Move the smaller child up. */
        tmp = arr[childpos];
        arr[childpos] = arr[pos];
        arr[pos] = tmp;
        pos = childpos;
    }
    /* Bubble it up to its final resting place (by sifting its parents down). */
    return siftdown(heap, startpos, pos);
}

/*[clinic input]
@critical_section heap
_heapq.heappush

    heap: object(subclass_of='&PyList_Type')
    item: object
    /

Push item onto heap, maintaining the heap invariant.
[clinic start generated code]*/

static PyValue
_heapq_heappush_impl(PyObject *module, PyObject *heap, PyValueBorrow item)
/*[clinic end generated code: output=bafac896ba37412f input=f7a4f03ef8d52e67]*/
{
    if (PyValue_IsNull(item)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }

    // In a free-threaded build, the heap is locked at this point.
    // Therefore, calling _PyList_AppendTakeValue() is safe and avoids boxing.
    if (_PyList_AppendTakeValue((PyListObject *)heap, PyValue_DUP(item))) {
        return PyValue_NULL;
    }

    if (siftdown((PyListObject *)heap, 0, PyList_GET_SIZE(heap)-1)) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

static PyValue
heappop_internal(PyObject *heap, int siftup_func(PyListObject *, Py_ssize_t))
{
    PyValue lastelt, returnitem;
    Py_ssize_t n;

    /* raises IndexError if the heap is empty */
    n = PyList_GET_SIZE(heap);
    if (n == 0) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return PyValue_NULL;
    }

    lastelt = PyList_GetValue(heap, n-1);
    if (PyValue_IsNull(lastelt)) {
        return PyValue_NULL;
    }
    if (PyList_SetSlice(heap, n-1, n, NULL)) {
        PyValue_CLOSE(lastelt);
        return PyValue_NULL;
    }
    n--;

    if (!n)
        return lastelt;
    returnitem = PyList_GetValue(heap, 0);
    if (PyValue_IsNull(returnitem)) {
        PyValue_CLOSE(lastelt);
        return PyValue_NULL;
    }
    if (PyList_SetValue(heap, 0, lastelt) < 0) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    PyListObject *list = _PyList_CAST(heap);
    if (siftup_func(list, 0)) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    return returnitem;
}

/*[clinic input]
@critical_section heap
_heapq.heappop

    heap: object(subclass_of='&PyList_Type')
    /

Pop the smallest item off the heap, maintaining the heap invariant.
[clinic start generated code]*/

static PyValue
_heapq_heappop_impl(PyObject *module, PyObject *heap)
/*[clinic end generated code: output=cefba0fdb3004d63 input=ed396461b153dd51]*/
{
    return heappop_internal(heap, siftup);
}

static PyValue
heapreplace_internal(PyObject *heap, PyValueBorrow item, int siftup_func(PyListObject *, Py_ssize_t))
{
    PyValue returnitem;

    if (PyList_GET_SIZE(heap) == 0) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return PyValue_NULL;
    }

    returnitem = PyList_GetValue(heap, 0);
    if (PyValue_IsNull(returnitem)) {
        return PyValue_NULL;
    }
    PyObject *item_obj = _PyValue_AsObjectAt(item, BOX_SITE_FIELD);
    if (item_obj == NULL) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    if (PyList_SetValue(heap, 0, PyValue_PrepareOwned(item_obj)) < 0) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    PyListObject *list = _PyList_CAST(heap);
    if (siftup_func(list, 0)) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    return returnitem;
}


/*[clinic input]
@critical_section heap
_heapq.heapreplace

    heap: object(subclass_of='&PyList_Type')
    item: object
    /

Pop and return the current smallest value, and add the new item.

This is more efficient than heappop() followed by heappush(), and can be
more appropriate when using a fixed-size heap.  Note that the value
returned may be larger than item!  That constrains reasonable uses of
this routine unless written as part of a conditional replacement:

    if item > heap[0]:
        item = heapreplace(heap, item)
[clinic start generated code]*/

static PyValue
_heapq_heapreplace_impl(PyObject *module, PyObject *heap, PyValueBorrow item)
/*[clinic end generated code: output=d58b4cf96e1328d8 input=9be1678b817ef1a9]*/
{
    return heapreplace_internal(heap, item, siftup);
}

/*[clinic input]
@permit_long_summary
@critical_section heap
_heapq.heappushpop

    heap: object(subclass_of='&PyList_Type')
    item: object
    /

Push item on the heap, then pop and return the smallest item from the heap.

The combined action runs more efficiently than heappush() followed by
a separate call to heappop().
[clinic start generated code]*/

static PyValue
_heapq_heappushpop_impl(PyObject *module, PyObject *heap, PyValueBorrow item)
/*[clinic end generated code: output=762bf3b5060db94b input=491178a1c7d417ba]*/
{
    PyValue returnitem;
    int cmp;

    if (PyList_GET_SIZE(heap) == 0) {
        return PyValue_DUP(item);
    }

    PyValue *arr = _PyList_ITEMS((PyListObject *)heap);
    cmp = heapq_try_fast_lt_borrowed(PyValue_Borrow(arr[0]), item);
    if (cmp < 0) {
        PyValue top = PyList_GetValue(heap, 0);
        if (PyValue_IsNull(top)) {
            return PyValue_NULL;
        }
        cmp = _PyValue_RichCompareBool(top, item, Py_LT);
        PyValue_CLOSE(top);
        if (cmp < 0)
            return PyValue_NULL;
    }
    if (cmp == 0) {
        return PyValue_DUP(item);
    }

    if (PyList_GET_SIZE(heap) == 0) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return PyValue_NULL;
    }

    returnitem = PyList_GetValue(heap, 0);
    if (PyValue_IsNull(returnitem)) {
        return PyValue_NULL;
    }
    if (PyList_SetValue(heap, 0, PyValue_DUP(item)) < 0) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    PyListObject *list = _PyList_CAST(heap);
    if (siftup(list, 0)) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    return returnitem;
}

static Py_ssize_t
keep_top_bit(Py_ssize_t n)
{
    int i = 0;

    while (n > 1) {
        n >>= 1;
        i++;
    }
    return n << i;
}

/* Cache friendly version of heapify()
   -----------------------------------

   Build-up a heap in O(n) time by performing siftup() operations
   on nodes whose children are already heaps.

   The simplest way is to sift the nodes in reverse order from
   n//2-1 to 0 inclusive.  The downside is that children may be
   out of cache by the time their parent is reached.

   A better way is to not wait for the children to go out of cache.
   Once a sibling pair of child nodes have been sifted, immediately
   sift their parent node (while the children are still in cache).

   Both ways build child heaps before their parents, so both ways
   do the exact same number of comparisons and produce exactly
   the same heap.  The only difference is that the traversal
   order is optimized for cache efficiency.
*/

static PyObject *
cache_friendly_heapify(PyObject *heap, int siftup_func(PyListObject *, Py_ssize_t))
{
    Py_ssize_t i, j, m, mhalf, leftmost;

    m = PyList_GET_SIZE(heap) >> 1;         /* index of first childless node */
    leftmost = keep_top_bit(m + 1) - 1;     /* leftmost node in row of m */
    mhalf = m >> 1;                         /* parent of first childless node */

    for (i = leftmost - 1 ; i >= mhalf ; i--) {
        j = i;
        while (1) {
            if (siftup_func((PyListObject *)heap, j))
                return NULL;
            if (!(j & 1))
                break;
            j >>= 1;
        }
    }

    for (i = m - 1 ; i >= leftmost ; i--) {
        j = i;
        while (1) {
            if (siftup_func((PyListObject *)heap, j))
                return NULL;
            if (!(j & 1))
                break;
            j >>= 1;
        }
    }
    Py_RETURN_NONE;
}

static PyObject *
heapify_internal(PyObject *heap, int siftup_func(PyListObject *, Py_ssize_t))
{
    Py_ssize_t i, n;

    /* For heaps likely to be bigger than L1 cache, we use the cache
       friendly heapify function.  For smaller heaps that fit entirely
       in cache, we prefer the simpler algorithm with less branching.
    */
    n = PyList_GET_SIZE(heap);
    if (n > 2500)
        return cache_friendly_heapify(heap, siftup_func);

    /* Transform bottom-up.  The largest index there's any point to
       looking at is the largest with a child index in-range, so must
       have 2*i + 1 < n, or i < (n-1)/2.  If n is even = 2*j, this is
       (2*j-1)/2 = j-1/2 so j-1 is the largest, which is n//2 - 1.  If
       n is odd = 2*j+1, this is (2*j+1-1)/2 = j so j-1 is the largest,
       and that's again n//2-1.
    */
    for (i = (n >> 1) - 1 ; i >= 0 ; i--)
        if (siftup_func((PyListObject *)heap, i))
            return NULL;
    Py_RETURN_NONE;
}

/*[clinic input]
@critical_section heap
_heapq.heapify

    heap: object(subclass_of='&PyList_Type')
    /

Transform list into a heap, in-place, in O(len(heap)) time.
[clinic start generated code]*/

static PyValue
_heapq_heapify_impl(PyObject *module, PyObject *heap)
/*[clinic end generated code: output=79531fbc3c47e865 input=aaaaa028b9b6af08]*/
{
    return _PyValue_FromObjectResult(heapify_internal(heap, siftup));
}

static int
siftdown_max(PyListObject *heap, Py_ssize_t startpos, Py_ssize_t pos)
{
    PyValue newitem, parent;
    PyValue *arr, tmp;
    Py_ssize_t parentpos, size;
    int cmp;

    assert(PyList_Check(heap));
    size = PyList_GET_SIZE(heap);
    if (pos >= size) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return -1;
    }

    /* Follow the path to the root, moving parents down until finding
       a place newitem fits. */
    while (pos > startpos) {
        parentpos = (pos - 1) >> 1;
        arr = _PyList_ITEMS(heap);
        cmp = heapq_try_fast_lt_borrowed(PyValue_Borrow(arr[parentpos]),
                                         PyValue_Borrow(arr[pos]));
        if (cmp < 0) {
            newitem = _PyList_GetValue(heap, pos);
            if (PyValue_IsNull(newitem)) {
                return -1;
            }
            parent = _PyList_GetValue(heap, parentpos);
            if (PyValue_IsNull(parent)) {
                PyValue_CLOSE(newitem);
                return -1;
            }
            cmp = _PyValue_RichCompareBool(parent, newitem, Py_LT);
            PyValue_CLOSE(parent);
            PyValue_CLOSE(newitem);
            if (cmp < 0)
                return -1;
            if (size != PyList_GET_SIZE(heap)) {
                PyErr_SetString(PyExc_RuntimeError,
                                "list changed size during iteration");
                return -1;
            }
            arr = _PyList_ITEMS(heap);
        }
        if (cmp == 0)
            break;
        /* Swapping two slots moves values and needs no refcount change. */
        tmp = arr[parentpos];
        arr[parentpos] = arr[pos];
        arr[pos] = tmp;
        pos = parentpos;
    }
    return 0;
}

static int
siftup_max(PyListObject *heap, Py_ssize_t pos)
{
    Py_ssize_t startpos, endpos, childpos, limit;
    PyValue a, b;
    PyValue *arr, tmp;
    int cmp;

    assert(PyList_Check(heap));
    endpos = PyList_GET_SIZE(heap);
    startpos = pos;
    if (pos >= endpos) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return -1;
    }

    /* Bubble up the larger child until hitting a leaf. */
    limit = endpos >> 1;         /* smallest pos that has no child */
    while (pos < limit) {
        /* Set childpos to index of larger child.   */
        childpos = 2*pos + 1;    /* leftmost child position  */
        arr = _PyList_ITEMS(heap);
        if (childpos + 1 < endpos) {
            cmp = heapq_try_fast_lt_borrowed(PyValue_Borrow(arr[childpos + 1]),
                                             PyValue_Borrow(arr[childpos]));
            if (cmp < 0) {
                a = _PyList_GetValue(heap, childpos + 1);
                if (PyValue_IsNull(a)) {
                    return -1;
                }
                b = _PyList_GetValue(heap, childpos);
                if (PyValue_IsNull(b)) {
                    PyValue_CLOSE(a);
                    return -1;
                }
                cmp = _PyValue_RichCompareBool(a, b, Py_LT);
                PyValue_CLOSE(a);
                PyValue_CLOSE(b);
                if (cmp < 0)
                    return -1;
                if (endpos != PyList_GET_SIZE(heap)) {
                    PyErr_SetString(PyExc_RuntimeError,
                                    "list changed size during iteration");
                    return -1;
                }
                arr = _PyList_ITEMS(heap);
            }
            childpos += ((unsigned)cmp ^ 1);   /* increment when cmp==0 */
        }
        /* Move the larger child up. */
        tmp = arr[childpos];
        arr[childpos] = arr[pos];
        arr[pos] = tmp;
        pos = childpos;
    }
    /* Bubble it up to its final resting place (by sifting its parents down). */
    return siftdown_max(heap, startpos, pos);
}

/*[clinic input]
@critical_section heap
_heapq.heappush_max

    heap: object(subclass_of='&PyList_Type')
    item: object
    /

Push item onto max heap, maintaining the heap invariant.
[clinic start generated code]*/

static PyValue
_heapq_heappush_max_impl(PyObject *module, PyObject *heap,
                         PyValueBorrow item)
/*[clinic end generated code: output=b55cb7e03fde7082 input=c437e3d1ff8dcb70]*/
{
    if (PyValue_IsNull(item)) {
        PyErr_BadInternalCall();
        return PyValue_NULL;
    }

    // In a free-threaded build, the heap is locked at this point.
    // Therefore, calling _PyList_AppendTakeValue() is safe and avoids boxing.
    if (_PyList_AppendTakeValue((PyListObject *)heap, PyValue_DUP(item))) {
        return PyValue_NULL;
    }

    if (siftdown_max((PyListObject *)heap, 0, PyList_GET_SIZE(heap)-1)) {
        return PyValue_NULL;
    }

    return PyValue_None;
}

/*[clinic input]
@critical_section heap
_heapq.heappop_max

    heap: object(subclass_of='&PyList_Type')
    /

Maxheap variant of heappop.
[clinic start generated code]*/

static PyValue
_heapq_heappop_max_impl(PyObject *module, PyObject *heap)
/*[clinic end generated code: output=99dde6569882b820 input=5d70c997798aec64]*/
{
    return heappop_internal(heap, siftup_max);
}

/*[clinic input]
@critical_section heap
_heapq.heapreplace_max

    heap: object(subclass_of='&PyList_Type')
    item: object
    /

Maxheap variant of heapreplace.
[clinic start generated code]*/

static PyValue
_heapq_heapreplace_max_impl(PyObject *module, PyObject *heap,
                            PyValueBorrow item)
/*[clinic end generated code: output=87d621d73aa90aa2 input=fe70175356e4a649]*/
{
    return heapreplace_internal(heap, item, siftup_max);
}

/*[clinic input]
@critical_section heap
_heapq.heapify_max

    heap: object(subclass_of='&PyList_Type')
    /

Maxheap variant of heapify.
[clinic start generated code]*/

static PyValue
_heapq_heapify_max_impl(PyObject *module, PyObject *heap)
/*[clinic end generated code: output=d80c6b07a6ebb047 input=4eee63231e7d1573]*/
{
    return _PyValue_FromObjectResult(heapify_internal(heap, siftup_max));
}

/*[clinic input]
@critical_section heap
_heapq.heappushpop_max

    heap: object(subclass_of='&PyList_Type')
    item: object
    /

Maxheap variant of heappushpop.

The combined action runs more efficiently than heappush_max()
followed by a separate call to heappop_max().
[clinic start generated code]*/

static PyValue
_heapq_heappushpop_max_impl(PyObject *module, PyObject *heap,
                            PyValueBorrow item)
/*[clinic end generated code: output=700050104b417678 input=52030929667a4c08]*/
{
    PyValue returnitem;
    int cmp;

    if (PyList_GET_SIZE(heap) == 0) {
        return PyValue_DUP(item);
    }

    PyValue *arr = _PyList_ITEMS((PyListObject *)heap);
    cmp = heapq_try_fast_lt_borrowed(item, PyValue_Borrow(arr[0]));
    if (cmp < 0) {
        PyValue top = PyList_GetValue(heap, 0);
        if (PyValue_IsNull(top)) {
            return PyValue_NULL;
        }
        cmp = _PyValue_RichCompareBool(item, top, Py_LT);
        PyValue_CLOSE(top);
        if (cmp < 0) {
            return PyValue_NULL;
        }
    }
    if (cmp == 0) {
        return PyValue_DUP(item);
    }

    if (PyList_GET_SIZE(heap) == 0) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return PyValue_NULL;
    }

    returnitem = PyList_GetValue(heap, 0);
    if (PyValue_IsNull(returnitem)) {
        return PyValue_NULL;
    }
    if (PyList_SetValue(heap, 0, PyValue_DUP(item)) < 0) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    PyListObject *list = _PyList_CAST(heap);
    if (siftup_max(list, 0) < 0) {
        PyValue_CLOSE(returnitem);
        return PyValue_NULL;
    }
    return returnitem;
}

static PyMethodDef heapq_methods[] = {
    _HEAPQ_HEAPPUSH_METHODDEF
    _HEAPQ_HEAPPUSHPOP_METHODDEF
    _HEAPQ_HEAPPOP_METHODDEF
    _HEAPQ_HEAPREPLACE_METHODDEF
    _HEAPQ_HEAPIFY_METHODDEF

    _HEAPQ_HEAPPUSH_MAX_METHODDEF
    _HEAPQ_HEAPPUSHPOP_MAX_METHODDEF
    _HEAPQ_HEAPPOP_MAX_METHODDEF
    _HEAPQ_HEAPREPLACE_MAX_METHODDEF
    _HEAPQ_HEAPIFY_MAX_METHODDEF

    {NULL, NULL}           /* sentinel */
};

PyDoc_STRVAR(module_doc,
"Heap queue algorithm (a.k.a. priority queue).\n\
\n\
Heaps are arrays for which a[k] <= a[2*k+1] and a[k] <= a[2*k+2] for\n\
all k, counting elements from 0.  For the sake of comparison,\n\
non-existing elements are considered to be infinite.  The interesting\n\
property of a heap is that a[0] is always its smallest element.\n\
\n\
Usage:\n\
\n\
heap = []            # creates an empty heap\n\
heappush(heap, item) # pushes a new item on the heap\n\
item = heappop(heap) # pops the smallest item from the heap\n\
item = heap[0]       # smallest item on the heap without popping it\n\
heapify(x)           # transforms list into a heap, in-place, in linear time\n\
item = heapreplace(heap, item) # pops and returns smallest item, and adds\n\
                               # new item; the heap size is unchanged\n\
\n\
Our API differs from textbook heap algorithms as follows:\n\
\n\
- We use 0-based indexing.  This makes the relationship between the\n\
  index for a node and the indexes for its children slightly less\n\
  obvious, but is more suitable since Python uses 0-based indexing.\n\
\n\
- Our heappop() method returns the smallest item, not the largest.\n\
\n\
These two make it possible to view the heap as a regular Python list\n\
without surprises: heap[0] is the smallest item, and heap.sort()\n\
maintains the heap invariant!\n");


PyDoc_STRVAR(__about__,
"Heap queues\n\
\n\
[explanation by Fran\xc3\xa7ois Pinard]\n\
\n\
Heaps are arrays for which a[k] <= a[2*k+1] and a[k] <= a[2*k+2] for\n\
all k, counting elements from 0.  For the sake of comparison,\n\
non-existing elements are considered to be infinite.  The interesting\n\
property of a heap is that a[0] is always its smallest element.\n"
"\n\
The strange invariant above is meant to be an efficient memory\n\
representation for a tournament.  The numbers below are 'k', not a[k]:\n\
\n\
                                   0\n\
\n\
                  1                                 2\n\
\n\
          3               4                5               6\n\
\n\
      7       8       9       10      11      12      13      14\n\
\n\
    15 16   17 18   19 20   21 22   23 24   25 26   27 28   29 30\n\
\n\
\n\
In the tree above, each cell 'k' is topping '2*k+1' and '2*k+2'.  In\n\
a usual binary tournament we see in sports, each cell is the winner\n\
over the two cells it tops, and we can trace the winner down the tree\n\
to see all opponents s/he had.  However, in many computer applications\n\
of such tournaments, we do not need to trace the history of a winner.\n\
To be more memory efficient, when a winner is promoted, we try to\n\
replace it by something else at a lower level, and the rule becomes\n\
that a cell and the two cells it tops contain three different items,\n\
but the top cell \"wins\" over the two topped cells.\n"
"\n\
If this heap invariant is protected at all time, index 0 is clearly\n\
the overall winner.  The simplest algorithmic way to remove it and\n\
find the \"next\" winner is to move some loser (let's say cell 30 in the\n\
diagram above) into the 0 position, and then percolate this new 0 down\n\
the tree, exchanging values, until the invariant is re-established.\n\
This is clearly logarithmic on the total number of items in the tree.\n\
By iterating over all items, you get an O(n ln n) sort.\n"
"\n\
A nice feature of this sort is that you can efficiently insert new\n\
items while the sort is going on, provided that the inserted items are\n\
not \"better\" than the last 0'th element you extracted.  This is\n\
especially useful in simulation contexts, where the tree holds all\n\
incoming events, and the \"win\" condition means the smallest scheduled\n\
time.  When an event schedule other events for execution, they are\n\
scheduled into the future, so they can easily go into the heap.  So, a\n\
heap is a good structure for implementing schedulers (this is what I\n\
used for my MIDI sequencer :-).\n"
"\n\
Various structures for implementing schedulers have been extensively\n\
studied, and heaps are good for this, as they are reasonably speedy,\n\
the speed is almost constant, and the worst case is not much different\n\
than the average case.  However, there are other representations which\n\
are more efficient overall, yet the worst cases might be terrible.\n"
"\n\
Heaps are also very useful in big disk sorts.  You most probably all\n\
know that a big sort implies producing \"runs\" (which are pre-sorted\n\
sequences, which size is usually related to the amount of CPU memory),\n\
followed by a merging passes for these runs, which merging is often\n\
very cleverly organised[1].  It is very important that the initial\n\
sort produces the longest runs possible.  Tournaments are a good way\n\
to that.  If, using all the memory available to hold a tournament, you\n\
replace and percolate items that happen to fit the current run, you'll\n\
produce runs which are twice the size of the memory for random input,\n\
and much better for input fuzzily ordered.\n"
"\n\
Moreover, if you output the 0'th item on disk and get an input which\n\
may not fit in the current tournament (because the value \"wins\" over\n\
the last output value), it cannot fit in the heap, so the size of the\n\
heap decreases.  The freed memory could be cleverly reused immediately\n\
for progressively building a second heap, which grows at exactly the\n\
same rate the first heap is melting.  When the first heap completely\n\
vanishes, you switch heaps and start a new run.  Clever and quite\n\
effective!\n\
\n\
In a word, heaps are useful memory structures to know.  I use them in\n\
a few applications, and I think it is good to keep a 'heap' module\n\
around. :-)\n"
"\n\
--------------------\n\
[1] The disk balancing algorithms which are current, nowadays, are\n\
more annoying than clever, and this is a consequence of the seeking\n\
capabilities of the disks.  On devices which cannot seek, like big\n\
tape drives, the story was quite different, and one had to be very\n\
clever to ensure (far in advance) that each tape movement will be the\n\
most effective possible (that is, will best participate at\n\
\"progressing\" the merge).  Some tapes were even able to read\n\
backwards, and this was also used to avoid the rewinding time.\n\
Believe me, real good tape sorts were quite spectacular to watch!\n\
From all times, sorting has always been a Great Art! :-)\n");


static int
heapq_exec(PyObject *m)
{
    if (PyModule_Add(m, "__about__", PyUnicode_FromString(__about__)) < 0) {
        return -1;
    }
    return 0;
}

static struct PyModuleDef_Slot heapq_slots[] = {
    _Py_ABI_SLOT,
    {Py_mod_exec, heapq_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef _heapqmodule = {
    PyModuleDef_HEAD_INIT,
    "_heapq",
    module_doc,
    0,
    heapq_methods,
    heapq_slots,
    NULL,
    NULL,
    NULL
};

PyMODINIT_FUNC
PyInit__heapq(void)
{
    return PyModuleDef_Init(&_heapqmodule);
}
