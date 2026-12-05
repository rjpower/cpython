#ifndef Py_INTERNAL_INTRUSIVE_LIST_H
#define Py_INTERNAL_INTRUSIVE_LIST_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include <assert.h>
#include <stddef.h>

/* Lightweight, zero-overhead intrusive doubly-linked lists for PyJIT and
 * runtime structures.
 *
 * Unlike pycore_llist.h (circular sentinel list requiring explicit head
 * initialization), both forms here are NULL-terminated so zero-initialized
 * structs (e.g. from PyMem_RawCalloc) are immediately valid empty lists.
 *
 * Two complementary forms are provided:
 *
 * 1. _PyListHead / _PyListNode: embedded node with a head+tail header,
 *    supporting O(1) InsertHead, InsertTail, Remove, PopHead, PopTail,
 *    and MoveToHead (suitable for active lists, slab/free lists, and
 *    LRU caches).
 *
 * 2. _Py_DLIST_* typed field macros: operate directly on a plain `T *head`
 *    pointer and named `prev_f` / `next_f` pointer fields on `T`, for
 *    compact structs (such as _PyCodeExec.trace_entries) where a single
 *    pointer field is preferred over a two-pointer head struct.
 */

/* ---- Embedded head+tail intrusive list (_PyListHead / _PyListNode) ---- */

typedef struct _PyListNode {
    struct _PyListNode *prev;
    struct _PyListNode *next;
} _PyListNode;

typedef struct _PyListHead {
    _PyListNode *head;
    _PyListNode *tail;
} _PyListHead;

#define _Py_LIST_HEAD_INIT { NULL, NULL }
#define _Py_LIST_NODE_INIT { NULL, NULL }

#define _Py_LIST_ENTRY(node, type, member) \
    ((type *)((char *)(node) - offsetof(type, member)))

#define _Py_LIST_CONST_ENTRY(node, type, member) \
    ((const type *)((const char *)(node) - offsetof(type, member)))

#define _Py_LIST_FOR_EACH(node, list) \
    for ((node) = (list)->head; (node) != NULL; (node) = (node)->next)

#define _Py_LIST_FOR_EACH_SAFE(node, next_node, list) \
    for ((node) = (list)->head; \
         (node) != NULL && ((next_node) = (node)->next, 1); \
         (node) = (next_node))

static inline void
_PyList_Init(_PyListHead *list)
{
    list->head = NULL;
    list->tail = NULL;
}

static inline void
_PyList_NodeInit(_PyListNode *node)
{
    node->prev = NULL;
    node->next = NULL;
}

static inline int
_PyList_Empty(const _PyListHead *list)
{
    assert((list->head == NULL) == (list->tail == NULL));
    return list->head == NULL;
}

static inline int
_PyList_IsLinked(const _PyListHead *list, const _PyListNode *node)
{
    assert(node != NULL);
    return list->head == node || list->tail == node ||
           node->prev != NULL || node->next != NULL;
}

static inline void
_PyList_InsertHead(_PyListHead *list, _PyListNode *node)
{
    assert(node != NULL);
    assert(!_PyList_IsLinked(list, node));
    node->prev = NULL;
    node->next = list->head;
    if (list->head != NULL) {
        assert(list->head->prev == NULL);
        list->head->prev = node;
    }
    else {
        assert(list->tail == NULL);
        list->tail = node;
    }
    list->head = node;
}

static inline void
_PyList_InsertTail(_PyListHead *list, _PyListNode *node)
{
    assert(node != NULL);
    assert(!_PyList_IsLinked(list, node));
    node->next = NULL;
    node->prev = list->tail;
    if (list->tail != NULL) {
        assert(list->tail->next == NULL);
        list->tail->next = node;
    }
    else {
        assert(list->head == NULL);
        list->head = node;
    }
    list->tail = node;
}

static inline void
_PyList_Remove(_PyListHead *list, _PyListNode *node)
{
    assert(node != NULL);
    assert(_PyList_IsLinked(list, node));
    if (node->prev != NULL) {
        assert(node->prev->next == node);
        node->prev->next = node->next;
    }
    else {
        assert(list->head == node);
        list->head = node->next;
    }
    if (node->next != NULL) {
        assert(node->next->prev == node);
        node->next->prev = node->prev;
    }
    else {
        assert(list->tail == node);
        list->tail = node->prev;
    }
    node->prev = NULL;
    node->next = NULL;
}

static inline _PyListNode *
_PyList_PopHead(_PyListHead *list)
{
    _PyListNode *node = list->head;
    if (node != NULL) {
        _PyList_Remove(list, node);
    }
    return node;
}

static inline _PyListNode *
_PyList_PopTail(_PyListHead *list)
{
    _PyListNode *node = list->tail;
    if (node != NULL) {
        _PyList_Remove(list, node);
    }
    return node;
}

static inline void
_PyList_MoveToHead(_PyListHead *list, _PyListNode *node)
{
    assert(node != NULL);
    assert(_PyList_IsLinked(list, node));
    if (list->head == node) {
        return;
    }
    _PyList_Remove(list, node);
    _PyList_InsertHead(list, node);
}

/* ---- Typed pointer-head intrusive doubly-linked list macros ----------- */

#define _Py_DLIST_INIT(head) \
    do { \
        (head) = NULL; \
    } while (0)

#define _Py_DLIST_NODE_INIT(node, prev_f, next_f) \
    do { \
        (node)->prev_f = NULL; \
        (node)->next_f = NULL; \
    } while (0)

#define _Py_DLIST_EMPTY(head) \
    ((head) == NULL)

#define _Py_DLIST_IS_LINKED(head, node, prev_f, next_f) \
    ((head) == (node) || (node)->prev_f != NULL || (node)->next_f != NULL)

#define _Py_DLIST_INSERT_HEAD(head, node, prev_f, next_f) \
    do { \
        assert((node) != NULL); \
        assert(!_Py_DLIST_IS_LINKED((head), (node), prev_f, next_f)); \
        (node)->prev_f = NULL; \
        (node)->next_f = (head); \
        if ((head) != NULL) { \
            assert((head)->prev_f == NULL); \
            (head)->prev_f = (node); \
        } \
        (head) = (node); \
    } while (0)

#define _Py_DLIST_INSERT_TAIL(head, tail, node, prev_f, next_f) \
    do { \
        assert((node) != NULL); \
        assert(!_Py_DLIST_IS_LINKED((head), (node), prev_f, next_f)); \
        (node)->next_f = NULL; \
        (node)->prev_f = (tail); \
        if ((tail) != NULL) { \
            assert((tail)->next_f == NULL); \
            (tail)->next_f = (node); \
        } \
        else { \
            assert((head) == NULL); \
            (head) = (node); \
        } \
        (tail) = (node); \
    } while (0)

#define _Py_DLIST_REMOVE(head, node, prev_f, next_f) \
    do { \
        assert((node) != NULL); \
        assert(_Py_DLIST_IS_LINKED((head), (node), prev_f, next_f)); \
        if ((node)->prev_f != NULL) { \
            assert((node)->prev_f->next_f == (node)); \
            (node)->prev_f->next_f = (node)->next_f; \
        } \
        else { \
            assert((head) == (node)); \
            (head) = (node)->next_f; \
        } \
        if ((node)->next_f != NULL) { \
            assert((node)->next_f->prev_f == (node)); \
            (node)->next_f->prev_f = (node)->prev_f; \
        } \
        (node)->prev_f = NULL; \
        (node)->next_f = NULL; \
    } while (0)

#define _Py_DLIST_REMOVE_TAIL(head, tail, node, prev_f, next_f) \
    do { \
        assert((node) != NULL); \
        assert(_Py_DLIST_IS_LINKED((head), (node), prev_f, next_f)); \
        if ((node)->prev_f != NULL) { \
            assert((node)->prev_f->next_f == (node)); \
            (node)->prev_f->next_f = (node)->next_f; \
        } \
        else { \
            assert((head) == (node)); \
            (head) = (node)->next_f; \
        } \
        if ((node)->next_f != NULL) { \
            assert((node)->next_f->prev_f == (node)); \
            (node)->next_f->prev_f = (node)->prev_f; \
        } \
        else { \
            assert((tail) == (node)); \
            (tail) = (node)->prev_f; \
        } \
        (node)->prev_f = NULL; \
        (node)->next_f = NULL; \
    } while (0)

#define _Py_DLIST_FOR_EACH(var, head, next_f) \
    for ((var) = (head); (var) != NULL; (var) = (var)->next_f)

#define _Py_DLIST_FOR_EACH_SAFE(var, next_var, head, next_f) \
    for ((var) = (head); \
         (var) != NULL && ((next_var) = (var)->next_f, 1); \
         (var) = (next_var))

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_INTRUSIVE_LIST_H */
