/* statement.c - the statement type
 *
 * Copyright (C) 2005-2010 Gerhard Häring <gh@ghaering.de>
 *
 * This file is part of pysqlite.
 *
 * This software is provided 'as-is', without any express or implied
 * warranty.  In no event will the authors be held liable for any damages
 * arising from the use of this software.
 *
 * Permission is granted to anyone to use this software for any purpose,
 * including commercial applications, and to alter it and redistribute it
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not
 *    claim that you wrote the original software. If you use this software
 *    in a product, an acknowledgment in the product documentation would be
 *    appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be
 *    misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
 */

#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#define Py_VALUE_CORE 1
#include "connection.h"
#include "statement.h"
#include "util.h"

#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_PushCall()
#include "pycore_object.h"        // _PyObject_VisitType()
#include "pycore_pyerrors.h"      // _PyErr_FormatUnraisableDeferred()


#define _pysqlite_Statement_CAST(op)    ((pysqlite_Statement *)(op))

/* prototypes */
static const char *lstrip_sql(const char *sql);

pysqlite_Statement *
pysqlite_statement_create(pysqlite_Connection *connection, PyObject *sql)
{
    pysqlite_state *state = connection->state;
    assert(PyUnicode_Check(sql));
    Py_ssize_t size;
    const char *sql_cstr = PyUnicode_AsUTF8AndSize(sql, &size);
    if (sql_cstr == NULL) {
        return NULL;
    }

    sqlite3 *db = connection->db;
    int max_length = sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, -1);
    if (size > max_length) {
        PyErr_SetString(connection->DataError,
                        "query string is too large");
        return NULL;
    }
    if (strlen(sql_cstr) != (size_t)size) {
        PyErr_SetString(connection->ProgrammingError,
                        "the query contains a null character");
        return NULL;
    }

    sqlite3_stmt *stmt;
    const char *tail;
    int rc;
    Py_BEGIN_ALLOW_THREADS
    rc = sqlite3_prepare_v2(db, sql_cstr, (int)size + 1, &stmt, &tail);
    Py_END_ALLOW_THREADS

    if (rc != SQLITE_OK) {
        set_error_from_db(state, db);
        return NULL;
    }

    if (lstrip_sql(tail) != NULL) {
        PyErr_SetString(connection->ProgrammingError,
                        "You can only execute one statement at a time.");
        goto error;
    }

    /* Determine if the statement is a DML statement.
       SELECT is the only exception. See #9924. */
    int is_dml = 0;
    const char *p = lstrip_sql(sql_cstr);
    if (p != NULL) {
        is_dml = (PyOS_strnicmp(p, "insert", 6) == 0)
                  || (PyOS_strnicmp(p, "update", 6) == 0)
                  || (PyOS_strnicmp(p, "delete", 6) == 0)
                  || (PyOS_strnicmp(p, "replace", 7) == 0);
    }

    pysqlite_Statement *self = PyObject_GC_New(pysqlite_Statement,
                                               state->StatementType);
    if (self == NULL) {
        goto error;
    }

    self->st = stmt;
    self->is_dml = is_dml;

    PyObject_GC_Track(self);
    return self;

error:
    assert(PyErr_Occurred());
    if (sqlite3_finalize(stmt) != SQLITE_OK) {
        PyObject *exc = PyErr_GetRaisedException();
        PyErr_SetString(connection->InternalError, "cannot finalize statement");
        _PyErr_ChainExceptions1(exc);
    }
    return NULL;
}

typedef struct deferred_stmt_node {
    sqlite3_stmt *st;
    PyTypeObject *tp;
    struct deferred_stmt_node *next;
} deferred_stmt_node;

static PyMutex deferred_stmt_lock = {0};
static deferred_stmt_node *deferred_stmt_head = NULL;
static deferred_stmt_node *deferred_stmt_tail = NULL;

static void
deferred_stmt_push(deferred_stmt_node *node)
{
    PyMutex_Lock(&deferred_stmt_lock);
    node->next = NULL;
    if (deferred_stmt_tail == NULL) {
        deferred_stmt_head = node;
        deferred_stmt_tail = node;
    }
    else {
        deferred_stmt_tail->next = node;
        deferred_stmt_tail = node;
    }
    PyMutex_Unlock(&deferred_stmt_lock);
}

static deferred_stmt_node *
deferred_stmt_pop_for_type(PyTypeObject *tp)
{
    PyMutex_Lock(&deferred_stmt_lock);
    deferred_stmt_node *prev = NULL;
    deferred_stmt_node *cur = deferred_stmt_head;
    while (cur != NULL && cur->tp != tp) {
        prev = cur;
        cur = cur->next;
    }
    if (cur != NULL) {
        if (prev == NULL) {
            deferred_stmt_head = cur->next;
        }
        else {
            prev->next = cur->next;
        }
        if (deferred_stmt_tail == cur) {
            deferred_stmt_tail = prev;
        }
        cur->next = NULL;
    }
    PyMutex_Unlock(&deferred_stmt_lock);
    return cur;
}

static void
stmt_finalize_raw(sqlite3_stmt *st, PyTypeObject *tp,
                  bool has_tstate, bool deferred_err)
{
    int rc;
    if (has_tstate) {
        Py_BEGIN_ALLOW_THREADS
        rc = sqlite3_finalize(st);
        Py_END_ALLOW_THREADS
    }
    else {
        rc = sqlite3_finalize(st);
    }
    if (rc != SQLITE_OK && has_tstate) {
        PyObject *exc = PyErr_GetRaisedException();
        pysqlite_state *state = PyType_GetModuleState(tp);
        PyErr_SetString(state->InternalError, "cannot finalize statement");
        if (deferred_err) {
            _PyErr_FormatUnraisableDeferred("Exception ignored in stmt_dealloc()");
        }
        else {
            PyErr_FormatUnraisable("Exception ignored in stmt_dealloc()");
        }
        PyErr_SetRaisedException(exc);
    }
}

static void
stmt_deferred_finalize(PyObject *tp_op, PyObject *Py_UNUSED(unused))
{
    PyTypeObject *tp = (PyTypeObject *)tp_op;
    deferred_stmt_node *node = deferred_stmt_pop_for_type(tp);
    if (node == NULL) {
        return;
    }
    sqlite3_stmt *st = node->st;
    free(node);
    stmt_finalize_raw(st, tp, /*has_tstate=*/true, /*deferred_err=*/false);
}

static void
stmt_dealloc(PyObject *op)
{
    pysqlite_Statement *self = _pysqlite_Statement_CAST(op);
    PyTypeObject *tp = Py_TYPE(self);
    PyObject_GC_UnTrack(op);
    sqlite3_stmt *st = self->st;
    self->st = NULL;
    if (st != NULL) {
        /* Never call sqlite3_finalize() synchronously inside stmt_dealloc()
         * during normal execution: it can invoke Python window/aggregate
         * finalize() or zombie-connection destructor callbacks inside
         * Py_DECREF.  Detaching st and deferring via _PyFinalizerQueue_PushCall
         * keeps sqlite3.Statement free of tp_finalize while preserving the
         * deferred-finalization invariant (and runs synchronously during
         * shutdown teardown / when no thread state is active). */
        PyThreadState *tstate = _PyThreadState_GET();
        deferred_stmt_node *node = (tstate != NULL) ? malloc(sizeof(*node)) : NULL;
        if (node != NULL) {
            node->st = st;
            node->tp = tp;
            node->next = NULL;
            deferred_stmt_push(node);
            _PyFinalizerQueue_PushCall(tstate,
                                       stmt_deferred_finalize,
                                       Py_NewRef((PyObject *)tp),
                                       NULL);
        }
        else {
            stmt_finalize_raw(st, tp, /*has_tstate=*/(tstate != NULL),
                              /*deferred_err=*/(tstate != NULL));
        }
    }
    tp->tp_free(self);
    Py_DECREF(tp);
}

/*
 * Strip leading whitespace and comments from incoming SQL (null terminated C
 * string) and return a pointer to the first non-whitespace, non-comment
 * character.
 *
 * This is used to check if somebody tries to execute more than one SQL query
 * with one execute()/executemany() command, which the DB-API don't allow.
 *
 * It is also used to harden DML query detection.
 */
static inline const char *
lstrip_sql(const char *sql)
{
    // This loop is borrowed from the SQLite source code.
    for (const char *pos = sql; *pos; pos++) {
        switch (*pos) {
            case ' ':
            case '\t':
            case '\f':
            case '\n':
            case '\r':
                // Skip whitespace.
                break;
            case '-':
                // Skip line comments.
                if (pos[1] == '-') {
                    pos += 2;
                    while (pos[0] && pos[0] != '\n') {
                        pos++;
                    }
                    if (pos[0] == '\0') {
                        return NULL;
                    }
                    continue;
                }
                return pos;
            case '/':
                // Skip C style comments.
                if (pos[1] == '*') {
                    pos += 2;
                    while (pos[0] && (pos[0] != '*' || pos[1] != '/')) {
                        pos++;
                    }
                    if (pos[0] == '\0') {
                        return NULL;
                    }
                    pos++;
                    continue;
                }
                return pos;
            default:
                return pos;
        }
    }

    return NULL;
}

static PyType_Slot stmt_slots[] = {
    {Py_tp_dealloc, stmt_dealloc},
    {Py_tp_traverse, _PyObject_VisitType},
    {0, NULL},
};

static PyType_Spec stmt_spec = {
    .name = MODULE_NAME ".Statement",
    .basicsize = sizeof(pysqlite_Statement),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE | Py_TPFLAGS_DISALLOW_INSTANTIATION),
    .slots = stmt_slots,
};

int
pysqlite_statement_setup_types(PyObject *module)
{
    PyObject *type = PyType_FromModuleAndSpec(module, &stmt_spec, NULL);
    if (type == NULL) {
        return -1;
    }
    pysqlite_state *state = pysqlite_get_state(module);
    state->StatementType = (PyTypeObject *)type;
    return 0;
}
