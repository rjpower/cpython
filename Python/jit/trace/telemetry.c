/*
 * Trace-JIT perf-map configuration (-X perf / -X jit_perf_map,
 * _PyJit_PerfMapEnabled), retired-tree summary capture
 * (_PyTrace_RecordRetiredSummary, _PyTrace_FreeRetiredSummary), and
 * -X trace_dump=summary / _PyTrace_Summary() reporting.
 *
 * Retains bounded top-N (TOP_TREES_LIMIT) retired tree metrics alongside
 * active trees in _PyTraceManager. Trace lifecycle management and budget
 * policy live in manager.c and policy.c.
 */

#include "Python.h"
#define PYJIT_ALLOW_TRACE_MANAGER_IMPL 1
#include "manager_impl.h"
#include "pycore_dict.h"            // PyDict_SetValueString()

#include <inttypes.h>
#include <string.h>

/* Perf map configuration (-X perf / -X jit_perf_map / PYTHON_JIT_PERF_MAP),
 * parsed once in Python/jit/core/config.c. */

int
_PyJit_PerfMapEnabled(PyInterpreterState *interp)
{
    return interp != NULL ? interp->ceval.jit_config.perf_map : 0;
}

#ifdef _PY_JIT_SUPPORTED

/* Summary & observability */

#define TOP_TREES_LIMIT 15

typedef struct {
    const _PyCompiledTrace *root;
    uint64_t iterations;
    size_t code_bytes;
    size_t ntraces;
    size_t sides;
    uint64_t exits_total;
    uint64_t exits_unlinked;
    uint64_t record_ns;
    uint64_t mat_frames;
    uint32_t method_links;
    uint32_t side_eligible_exits;
    uint32_t hot_exit_word;
    uint64_t hot_exit_count;
    uint64_t score;
    char name[160];
} tree_summary_row;

typedef struct {
    size_t n;
    tree_summary_row rows[TOP_TREES_LIMIT];
} retired_summary_table;

static void
measure_tree(const _PyTrace *root, tree_summary_row *row)
{
    const _PyCompiledTrace *ct_root = (const _PyCompiledTrace *)root;
    uint64_t iters = _PyTrace_TreeCompletedIterations(root);
    size_t ntraces = 0;
    uint64_t exits_total = 0;
    uint64_t exits_unlinked = 0;
    uint32_t hot_exit_word = UINT32_MAX;
    uint64_t hot_exit_count = 0;
    for (const _PyTrace *t = root; t != NULL;
         t = t == root ? root->sides : t->next_side) {
        const _PyCompiledTrace *ct = (const _PyCompiledTrace *)t;
        ntraces++;
        for (uint32_t e = 0; e < ct->nexits; e++) {
            uint64_t c = ct->exits[e].count;
            exits_total += c;
            if (ct->exits[e].link == NULL) {
                exits_unlinked += c;
                if (c > hot_exit_count) {
                    hot_exit_count = c;
                    hot_exit_word = ct->exits[e].word;
                }
            }
        }
    }
    *row = (tree_summary_row){
        .root = ct_root,
        .iterations = iters,
        .code_bytes = root->tree_code_bytes,
        .ntraces = ntraces,
        .sides = root->nsides,
        .exits_total = exits_total,
        .exits_unlinked = exits_unlinked,
        .record_ns = root->record_ns,
        .mat_frames = root->mat_frames,
        .method_links = root->method_links,
        .side_eligible_exits = root->side_eligible_exits,
        .hot_exit_word = hot_exit_word,
        .hot_exit_count = hot_exit_count,
        .score = iters + exits_total,
    };
    PyOS_snprintf(row->name, sizeof(row->name), "%s", ct_root->name);
}

static void
insert_top_tree(tree_summary_row *top, size_t *ntop, const tree_summary_row *row)
{
    size_t pos = *ntop;
    if (pos == TOP_TREES_LIMIT && row->score <= top[pos - 1].score) {
        return;
    }
    if (pos < TOP_TREES_LIMIT) {
        (*ntop)++;
    }
    else {
        pos = TOP_TREES_LIMIT - 1;
    }
    while (pos > 0 && row->score > top[pos - 1].score) {
        top[pos] = top[pos - 1];
        pos--;
    }
    top[pos] = *row;
}

void
_PyTrace_RecordRetiredSummary(_PyTraceManager *mgr, const _PyTrace *root)
{
    retired_summary_table *tbl = (retired_summary_table *)mgr->summary_retired;
    if (tbl == NULL) {
        tbl = PyMem_RawCalloc(1, sizeof(*tbl));
        if (tbl == NULL) {
            return;
        }
        mgr->summary_retired = tbl;
    }
    tree_summary_row row;
    measure_tree(root, &row);
    row.root = NULL;
    insert_top_tree(tbl->rows, &tbl->n, &row);
}

void
_PyTrace_FreeRetiredSummary(_PyTraceManager *mgr)
{
    PyMem_RawFree(mgr->summary_retired);
    mgr->summary_retired = NULL;
}

static void
collect_summary(const _PyTraceManager *mgr, size_t *active_trees, size_t *active_traces,
                tree_summary_row *top, size_t *ntop)
{
    *active_trees = 0;
    *active_traces = 0;
    *ntop = 0;
    const _PyListNode *node;
    _Py_LIST_FOR_EACH(node, &mgr->active_roots) {
        const _PyTrace *root = _Py_LIST_CONST_ENTRY(node, _PyTrace, active_node);
        tree_summary_row row;
        measure_tree(root, &row);
        (*active_trees)++;
        (*active_traces) += row.ntraces;
        insert_top_tree(top, ntop, &row);
    }
}

static uint64_t
count_bypassed_gates(const _PyTraceManager *mgr)
{
    uint64_t n = 0;
    if (mgr->buckets == NULL) {
        return 0;
    }
    for (Py_ssize_t i = 0; i < mgr->nbuckets; i++) {
        for (const _PyTraceEntry *e = mgr->buckets[i]; e != NULL; e = e->next) {
            if (e->gate_bypassed ||
                (e->site.gate == NULL && e->exec != NULL &&
                 e->exec->jit_unit != NULL &&
                 _PyTrace_EntryIsPermanentlyBlacklisted(e)))
            {
                n++;
            }
        }
    }
    return n;
}

void
_PyTrace_DumpSummary(FILE *out, const _PyTraceManager *mgr)
{
    size_t active_trees = 0, active_traces = 0, ntop = 0;
    tree_summary_row top[TOP_TREES_LIMIT];
    collect_summary(mgr, &active_trees, &active_traces, top, &ntop);
    uint64_t gates_bypassed = count_bypassed_gates(mgr);
    fprintf(out, "=== Trace JIT Summary ===\n");
    fprintf(out,
            "roots_compiled=%" PRIu64 " sides_compiled=%" PRIu64
            " active_trees=%zu active_traces=%zu trees_unlinked=%" PRIu64
            " trees_evicted=%" PRIu64 " gates_bypassed=%" PRIu64 "\n",
            mgr->roots_compiled, mgr->sides_compiled,
            active_trees, active_traces, mgr->trees_unlinked,
            mgr->trees_evicted, gates_bypassed);
    fprintf(out,
            "code_bytes=%zu peak=%zu budget=%zu compile_ms=%.2f\n",
            mgr->trace_code_bytes, mgr->trace_code_bytes_peak,
            mgr->code_budget, (double)mgr->compile_ns / 1e6);
    fprintf(out,
            "exits_to_copy=%" PRIu64 " exits_linked=%" PRIu64
            " sides_installed=%" PRIu64 " side_inlined=%" PRIu64 "\n",
            mgr->exits_to_copy, mgr->exits_linked,
            mgr->sides_installed, mgr->side_inlined);
    int any_aborts = 0;
    for (int c = 0; c < _PyTrace_STATUS_COUNT; c++) {
        if (mgr->aborts[c] != 0) {
            if (!any_aborts) {
                fprintf(out, "aborts:");
                any_aborts = 1;
            }
            fprintf(out, " %s=%" PRIu64, _PyTrace_StatusName(c), mgr->aborts[c]);
        }
    }
    if (any_aborts) {
        fprintf(out, "\n");
    }
    int any_unlinks = 0;
    for (int c = 0; c < _PyTRACE_UNLINK_COUNT; c++) {
        if (mgr->unlinks_by_cause[c] != 0) {
            if (!any_unlinks) {
                fprintf(out, "unlinks:");
                any_unlinks = 1;
            }
            fprintf(out, " %s=%" PRIu64,
                    _PyTrace_UnlinkName(c), mgr->unlinks_by_cause[c]);
        }
    }
    if (any_unlinks) {
        fprintf(out, "\n");
    }
    if (mgr->summary_retired != NULL) {
        const retired_summary_table *tbl = (const retired_summary_table *)mgr->summary_retired;
        for (size_t i = 0; i < tbl->n; i++) {
            insert_top_tree(top, &ntop, &tbl->rows[i]);
        }
    }
    if (ntop > 0) {
        fprintf(out, "Top trees (by iterations + exits):\n");
        fprintf(out, "  %10s %10s %10s %5s %8s  %s\n",
                "iters", "exits", "unlinked", "sides", "bytes", "trace");
        for (size_t i = 0; i < ntop; i++) {
            const tree_summary_row *r = &top[i];
            fprintf(out, "  %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %5zu %8zu  %s\n",
                    r->iterations, r->exits_total, r->exits_unlinked,
                    r->sides, r->code_bytes, r->name);
        }
    }
    fflush(out);
}

static PyObject *
build_aborts_dict(const _PyTraceManager *mgr)
{
    PyObject *aborts = PyDict_New();
    if (aborts == NULL) {
        return NULL;
    }
    for (int cause = 0; cause < _PyTrace_STATUS_COUNT; cause++) {
        if (mgr->aborts[cause] == 0) {
            continue;
        }
        PyObject *cnt = PyLong_FromUnsignedLongLong(mgr->aborts[cause]);
        if (cnt == NULL ||
            PyDict_SetValueString(aborts, _PyTrace_StatusName(cause),
                                  PyValue_FromObjectBorrow(cnt)) < 0) {
            Py_XDECREF(cnt);
            Py_DECREF(aborts);
            return NULL;
        }
        Py_DECREF(cnt);
    }
    return aborts;
}

static PyObject *
build_unlinks_dict(const _PyTraceManager *mgr)
{
    PyObject *unlinks = PyDict_New();
    if (unlinks == NULL) {
        return NULL;
    }
    for (int cause = 0; cause < _PyTRACE_UNLINK_COUNT; cause++) {
        if (mgr->unlinks_by_cause[cause] == 0) {
            continue;
        }
        PyObject *cnt = PyLong_FromUnsignedLongLong(mgr->unlinks_by_cause[cause]);
        if (cnt == NULL ||
            PyDict_SetValueString(unlinks, _PyTrace_UnlinkName(cause),
                                  PyValue_FromObjectBorrow(cnt)) < 0) {
            Py_XDECREF(cnt);
            Py_DECREF(unlinks);
            return NULL;
        }
        Py_DECREF(cnt);
    }
    return unlinks;
}

static PyObject *
build_top_trees_list(const tree_summary_row *top, size_t ntop)
{
    PyObject *top_list = PyList_New((Py_ssize_t)ntop);
    if (top_list == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < ntop; i++) {
        const tree_summary_row *r = &top[i];
        PyObject *qualname = r->root->root != NULL
                             ? Py_NewRef(r->root->root->co_qualname)
                             : PyUnicode_FromString("<kernel>");
        PyObject *filename = r->root->root != NULL
                             ? Py_NewRef(r->root->root->co_filename)
                             : PyUnicode_FromString("");
        if (qualname == NULL || filename == NULL) {
            Py_XDECREF(qualname);
            Py_XDECREF(filename);
            Py_DECREF(top_list);
            return NULL;
        }
        PyObject *item = Py_BuildValue(
            "{s:N,s:N,s:I,s:K,s:K,s:K,s:K,s:K,s:K}",
            "qualname", qualname,
            "filename", filename,
            "anchor", (unsigned int)r->root->anchor,
            "iterations", (unsigned long long)r->iterations,
            "code_bytes", (unsigned long long)r->code_bytes,
            "ntraces", (unsigned long long)r->ntraces,
            "sides", (unsigned long long)r->sides,
            "exits_total", (unsigned long long)r->exits_total,
            "exits_unlinked", (unsigned long long)r->exits_unlinked);
        if (item == NULL) {
            Py_DECREF(top_list);
            return NULL;
        }
        PyList_SET_VALUE(top_list, (Py_ssize_t)i, PyValue_PrepareOwned(item));
    }
    return top_list;
}

static PyObject *
build_root_stats_list(const tree_summary_row *top, size_t ntop)
{
    PyObject *stats_list = PyList_New((Py_ssize_t)ntop);
    if (stats_list == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < ntop; i++) {
        const tree_summary_row *r = &top[i];
        PyObject *qualname = r->root->root != NULL
                             ? Py_NewRef(r->root->root->co_qualname)
                             : PyUnicode_FromString("<kernel>");
        PyObject *filename = r->root->root != NULL
                             ? Py_NewRef(r->root->root->co_filename)
                             : PyUnicode_FromString("");
        if (qualname == NULL || filename == NULL) {
            Py_XDECREF(qualname);
            Py_XDECREF(filename);
            Py_DECREF(stats_list);
            return NULL;
        }
        PyObject *item = Py_BuildValue(
            "{s:N,s:N,s:I,s:K,s:K,s:K,s:I,s:I,s:I,s:K}",
            "qualname", qualname,
            "filename", filename,
            "anchor", (unsigned int)r->root->anchor,
            "iterations", (unsigned long long)r->iterations,
            "record_ns", (unsigned long long)r->record_ns,
            "mat_frames", (unsigned long long)r->mat_frames,
            "method_links", (unsigned int)r->method_links,
            "side_eligible_exits", (unsigned int)r->side_eligible_exits,
            "hot_exit_word", (unsigned int)r->hot_exit_word,
            "hot_exit_count", (unsigned long long)r->hot_exit_count);
        if (item == NULL) {
            Py_DECREF(stats_list);
            return NULL;
        }
        PyList_SET_VALUE(stats_list, (Py_ssize_t)i, PyValue_PrepareOwned(item));
    }
    return stats_list;
}

PyObject *
_PyTrace_Summary(PyInterpreterState *interp)
{
    _PyTraceManager *mgr = interp->ceval.trace;
    if (mgr == NULL) {
        Py_RETURN_NONE;
    }
    size_t active_trees = 0, active_traces = 0, ntop = 0;
    tree_summary_row top[TOP_TREES_LIMIT];
    collect_summary(mgr, &active_trees, &active_traces, top, &ntop);
    uint64_t gates_bypassed = count_bypassed_gates(mgr);

    PyObject *aborts = build_aborts_dict(mgr);
    if (aborts == NULL) {
        return NULL;
    }
    PyObject *unlinks = build_unlinks_dict(mgr);
    if (unlinks == NULL) {
        Py_DECREF(aborts);
        return NULL;
    }
    PyObject *top_list = build_top_trees_list(top, ntop);
    if (top_list == NULL) {
        Py_DECREF(unlinks);
        Py_DECREF(aborts);
        return NULL;
    }
    PyObject *root_stats = build_root_stats_list(top, ntop);
    if (root_stats == NULL) {
        Py_DECREF(top_list);
        Py_DECREF(unlinks);
        Py_DECREF(aborts);
        return NULL;
    }

    return Py_BuildValue(
        "{s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:d,s:K,s:K,s:K,s:K,s:K,s:N,s:N,s:N,s:N}",
        "roots_compiled", (unsigned long long)mgr->roots_compiled,
        "sides_compiled", (unsigned long long)mgr->sides_compiled,
        "active_trees", (unsigned long long)active_trees,
        "active_traces", (unsigned long long)active_traces,
        "trees_unlinked", (unsigned long long)mgr->trees_unlinked,
        "trees_evicted", (unsigned long long)mgr->trees_evicted,
        "trace_code_bytes", (unsigned long long)mgr->trace_code_bytes,
        "trace_code_bytes_peak", (unsigned long long)mgr->trace_code_bytes_peak,
        "code_budget", (unsigned long long)mgr->code_budget,
        "compile_ms", (double)mgr->compile_ns / 1e6,
        "exits_to_copy", (unsigned long long)mgr->exits_to_copy,
        "exits_linked", (unsigned long long)mgr->exits_linked,
        "sides_installed", (unsigned long long)mgr->sides_installed,
        "side_inlined", (unsigned long long)mgr->side_inlined,
        "gates_bypassed", (unsigned long long)gates_bypassed,
        "aborts", aborts,
        "unlinks", unlinks,
        "top_trees", top_list,
        "root_stats", root_stats);
}

#endif  /* _PY_JIT_SUPPORTED */
