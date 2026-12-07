/* The direct-lowering flat-CFG SSA method JIT driver (Python/method_jit.c).
 *
 * Drives method planning (Python/method_plan.c), generic .rop template
 * expansion (Python/method_expand.c), and CFG code generation
 * (Python/method_codegen.c), manages _PyTraceSite OSR slots, word diversion,
 * and provides compact runtime helpers called from method-JIT native code. */

#include "Python.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_DrainPending(), _PyValue_XCloseDraining()
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_jit.h"
#include "pycore_jit_log.h"
#include "pycore_jit_memory.h"
#include "pycore_method_jit.h"
#include "pycore_pystate.h"
#include "pycore_rop_externs_call.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_tstate.h"
#include "pycore_value.h"

#include <stdarg.h>

#ifdef _PY_JIT_SUPPORTED

#include "ceval_tail.h"
#include "method_jit_internal.h"

/* ---- Runtime helpers called from method-JIT generated code ------------- */

void
_PyMethodJit_TakeCallArgs(_PyInterpreterFrame *caller, _PyInterpreterFrame *child,
                          const _PyIRWord *head, int64_t dst_off, int64_t first,
                          int64_t count)
{
    PyValue *cslots = _PyFrame_Slots(caller);
    PyValue *dslots = _PyFrame_Slots(child);
    for (int64_t i = 0; i < count; i++) {
        int idx = (int)(first + i);
        _PyIRWord ops = head[1 + idx / IR_OPERANDS_PER_WORD];
        int k = idx % IR_OPERANDS_PER_WORD;
        int local = (ops & (IR_F_LOCAL_A << k)) != 0;
        int slot = (int)((ops >> (16 + 12 * k)) & IR_FIELD_MAX);
        PyValue v = cslots[slot];
        if (local) {
            v = PyValue_XDUP(v);
        }
        else {
            cslots[slot] = PyValue_NULL;
        }
        dslots[dst_off + i] = v;
    }
}

void
_PyMethodJit_SpendArgs(_PyInterpreterFrame *frame, const _PyIRWord *head,
                       int64_t kept_slot)
{
    PyValue *slots = _PyFrame_Slots(frame);
    const PyValue *kept = kept_slot < 0 ? NULL : &slots[kept_slot];
    int operands = _PyIR_CallSlotOperands(head[0]);
    PyValue owners[operands + 1];
    int taken = 0;
    for (int w = 1, left = operands; left > 0;
         w++, left -= IR_OPERANDS_PER_WORD)
    {
        _PyIRWord ops = head[w];
        uint64_t homes = ops >> 16;
        int count = Py_MIN(left, IR_OPERANDS_PER_WORD);
        for (int k = 0; k < count; k++, homes >>= 12) {
            PyValue *home = &slots[homes & IR_FIELD_MAX];
            if (home != kept && !(ops & (IR_F_LOCAL_A << k))) {
                owners[taken++] = _PyFrame_TakeHome(frame, home);
            }
        }
    }
    while (taken > 0) {
        _PyValue_XCloseDraining(owners[--taken]);
    }
}

_PyInterpreterFrame *
_PyMethodJit_MaterializeInlined(PyThreadState *tstate,
                                _PyInterpreterFrame *caller,
                                const _PyCodeExec *callee_exec,
                                uint64_t packed_meta,
                                uint64_t packed_resume,
                                uint64_t *vframe)
{
    uint32_t call_w = (uint32_t)(packed_meta & 0xFFFFFu);
    uint32_t ret_w = (uint32_t)((packed_meta >> 20) & 0xFFFFFu);
    uint16_t return_slot = (uint16_t)((packed_meta >> 40) & 0xFFFFu);
    uint8_t flags = (uint8_t)(packed_meta >> 56);
    uint32_t resume_cw = (uint32_t)(packed_resume & 0xFFFFFFFFu);

    PyValue func_val = _PyValue_FromTransferWord(vframe[0]);
    if (!(flags & MJ_MAT_F_FN_OWNED)) {
        func_val = PyValue_DUP(func_val);
    }
    if (flags & MJ_MAT_F_BOUND_OWNED) {
        PyValue bound_val = _PyValue_FromTransferWord(vframe[1]);
        PyValue_XCLOSE(bound_val);
    }

    assert(_PyThreadState_HasFrameSpace(
        tstate, _PyFrame_NumSlotsForCodeObject(callee_exec->code)));
    _PyInterpreterFrame *child = _PyFrame_Materialize(
        tstate, caller, func_val, callee_exec);
    caller->instr_ptr = caller->ir_words + call_w;
    caller->return_slot = (flags & MJ_MAT_F_IS_INIT)
        ? (uint16_t)_PyFrame_DiscardSlot(caller)
        : return_slot;
    caller->return_pc = (flags & MJ_MAT_F_IS_INIT)
        ? IR_COMPLETE_HEAD
        : (caller->ir_words + ret_w);

    int nslots = _PyFrame_NumSlotsForCodeObject(callee_exec->code);
    int cfirst = (int)callee_exec->const_first;
    int cend = cfirst + (int)callee_exec->nconst;
    PyValue *cslots = _PyFrame_Slots(child);
    for (int s = 0; s < nslots; s++) {
        if (s >= cfirst && s < cend) {
            continue;
        }
        cslots[s] = _PyValue_FromTransferWord(vframe[2 + s]);
    }
    child->instr_ptr = child->ir_words + resume_cw;
    tstate->current_frame = child;

    if (flags & MJ_MAT_F_RAISE) {
        uint32_t raise_entry = (uint32_t)(packed_resume >> 32);
        _PyEvalActivation *act = ((_PyThreadStateImpl *)tstate)->eval_activation;
        act->exit_next = child->ir_words + resume_cw;
        act->exit_entry = raise_entry;
    }
    if (flags & MJ_MAT_F_DRAIN) {
        _PyFinalizerQueue_DrainPending(tstate);
    }
    return child;
}

PyObject *
_PyMethodJit_AllocInit(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyTypeObject *tp, const _PyIRWord *head)
{
    (void)tstate;
    PyObject *self_o = PyType_GenericAlloc(tp, 0);
    if (self_o == NULL) {
        _PyIRWord word = FT_ATOMIC_LOAD_UINT64_RELAXED(head[0]);
        PyValue *slots = _PyFrame_Slots(frame);
        PyValue *home = &slots[IR_B(word)];
        PyValue class_owner = *home;
        *home = PyValue_NULL;
        _PyEval_rop_call_retire_operands(frame, head);
        *home = class_owner;
        return NULL;
    }
    return self_o;
}

/* ---- Per-interpreter watched-dict invalidation registry ---------------- */

#define MJ_GLOBAL_WATCH_BUCKETS 256

typedef struct MJWatchedDict {
    PyObject *dict;                     /* borrowed while watched */
    struct _PyMJGlobalWatchState *ws;
    struct MJWatchedDict *next;         /* hash bucket chain */
    MJDictCell *cells;                  /* doubly-linked list of live cells */
} MJWatchedDict;

typedef struct MJLiveExecNode {
    const _PyCodeExec *exec;
    struct MJLiveExecNode *next;
} MJLiveExecNode;

struct _PyMJGlobalWatchState {
    MJWatchedDict *buckets[MJ_GLOBAL_WATCH_BUCKETS];
    MJLiveExecNode *live_execs[MJ_GLOBAL_WATCH_BUCKETS];
};

static inline size_t
mj_ptr_bucket(const void *p)
{
    uintptr_t u = (uintptr_t)p;
    return (size_t)(((u >> 4) ^ (u >> 13)) & (MJ_GLOBAL_WATCH_BUCKETS - 1));
}

static struct _PyMJGlobalWatchState *
mj_ensure_watch_state(PyInterpreterState *interp)
{
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        ws = PyMem_RawCalloc(1, sizeof(*ws));
        if (ws != NULL) {
            interp->ceval.mj_globals = ws;
        }
    }
    return ws;
}

void
_PyMethodJit_TrackLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (interp == NULL || exec == NULL) {
        return;
    }
    struct _PyMJGlobalWatchState *ws = mj_ensure_watch_state(interp);
    if (ws == NULL) {
        return;
    }
    size_t h = mj_ptr_bucket(exec);
    for (MJLiveExecNode *n = ws->live_execs[h]; n != NULL; n = n->next) {
        if (n->exec == exec) {
            return;
        }
    }
    MJLiveExecNode *node = PyMem_RawMalloc(sizeof(*node));
    if (node == NULL) {
        return;
    }
    node->exec = exec;
    node->next = ws->live_execs[h];
    ws->live_execs[h] = node;
}

void
_PyMethodJit_UntrackLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (interp == NULL || exec == NULL) {
        return;
    }
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        return;
    }
    size_t h = mj_ptr_bucket(exec);
    MJLiveExecNode **link = &ws->live_execs[h];
    while (*link != NULL) {
        if ((*link)->exec == exec) {
            MJLiveExecNode *dead = *link;
            *link = dead->next;
            PyMem_RawFree(dead);
            return;
        }
        link = &(*link)->next;
    }
}

int
_PyMethodJit_IsLiveExec(PyInterpreterState *interp, const _PyCodeExec *exec)
{
    if (interp == NULL || exec == NULL) {
        return 0;
    }
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        return 0;
    }
    size_t h = mj_ptr_bucket(exec);
    for (MJLiveExecNode *n = ws->live_execs[h]; n != NULL; n = n->next) {
        if (n->exec == exec) {
            return 1;
        }
    }
    return 0;
}

static inline size_t
mj_dict_bucket(const PyObject *dict)
{
    uintptr_t u = (uintptr_t)dict;
    return (size_t)(((u >> 4) ^ (u >> 13)) & (MJ_GLOBAL_WATCH_BUCKETS - 1));
}

static void
mj_remove_watched_dict(MJWatchedDict *wd, int unwatch)
{
    struct _PyMJGlobalWatchState *ws = wd->ws;
    size_t h = mj_dict_bucket(wd->dict);
    MJWatchedDict **link = &ws->buckets[h];
    while (*link != NULL) {
        if (*link == wd) {
            *link = wd->next;
            break;
        }
        link = &(*link)->next;
    }
    if (unwatch) {
        (void)PyDict_Unwatch(GLOBALS_WATCHER_ID, wd->dict);
    }
    PyMem_RawFree(wd);
}

static void
mj_unlink_cell(MJDictCell *cell, int unwatch_if_empty)
{
    MJWatchedDict *wd = cell->watched;
    if (wd == NULL) {
        return;
    }
    if (cell->prev != NULL) {
        cell->prev->next = cell->next;
    }
    else {
        wd->cells = cell->next;
    }
    if (cell->next != NULL) {
        cell->next->prev = cell->prev;
    }
    cell->watched = NULL;
    cell->prev = NULL;
    cell->next = NULL;
    if (unwatch_if_empty && wd->cells == NULL) {
        mj_remove_watched_dict(wd, 1);
    }
}

static inline int
mj_cell_matches_hash(const MJDictCell *cell, Py_hash_t hash)
{
    for (uint32_t i = 0; i < cell->nhashes; i++) {
        if (cell->hashes[i] == hash) {
            return 1;
        }
    }
    return 0;
}

int
_PyMethodJit_DictCellAddKey(MJDictCell *cell, Py_hash_t hash)
{
    for (uint32_t i = 0; i < cell->nhashes; i++) {
        if (cell->hashes[i] == hash) {
            return 0;
        }
    }
    if (cell->nhashes == cell->cap) {
        uint32_t new_cap = cell->cap * 2;
        Py_hash_t *buf = PyMem_RawMalloc((size_t)new_cap * sizeof(Py_hash_t));
        if (buf == NULL) {
            return -1;
        }
        memcpy(buf, cell->hashes, (size_t)cell->nhashes * sizeof(Py_hash_t));
        if (cell->hashes != cell->inline_hashes) {
            PyMem_RawFree(cell->hashes);
        }
        cell->hashes = buf;
        cell->cap = new_cap;
    }
    cell->hashes[cell->nhashes++] = hash;
    return 0;
}

void
_PyMethodJit_ReleaseDictCell(MJDictCell *cell)
{
    if (cell == NULL) {
        return;
    }
    mj_unlink_cell(cell, 1);
    if (cell->hashes != NULL && cell->hashes != cell->inline_hashes) {
        PyMem_RawFree(cell->hashes);
    }
    PyMem_RawFree(cell);
}

static int
mj_globals_dict_watcher(PyDict_WatchEvent event, PyObject *dict,
                        PyValueBorrow key,
                        PyValueBorrow Py_UNUSED(new_value))
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws == NULL) {
        return 0;
    }
    size_t h = mj_dict_bucket(dict);
    MJWatchedDict *wd = ws->buckets[h];
    while (wd != NULL && wd->dict != dict) {
        wd = wd->next;
    }
    if (wd == NULL) {
        return 0;
    }

    int match_all = 1;
    Py_hash_t khash = -1;
    if (event == PyDict_EVENT_ADDED ||
        event == PyDict_EVENT_MODIFIED ||
        event == PyDict_EVENT_DELETED)
    {
        if (PyValue_IsObject(key)) {
            PyObject *kobj = PyValue_AsKnownObjectBorrow(key);
            if (PyUnicode_CheckExact(kobj)) {
                Py_hash_t h = PyUnstable_Unicode_GET_CACHED_HASH(kobj);
                if (h != -1) {
                    khash = h;
                    match_all = 0;
                }
            }
        }
    }

    if (match_all) {
        MJDictCell *cell = wd->cells;
        wd->cells = NULL;
        while (cell != NULL) {
            MJDictCell *next = cell->next;
            FT_ATOMIC_STORE_UINT8_RELAXED(cell->valid, 0);
            cell->watched = NULL;
            cell->prev = NULL;
            cell->next = NULL;
            cell = next;
        }
        mj_remove_watched_dict(wd, event != PyDict_EVENT_DEALLOCATED);
        return 0;
    }

    MJDictCell *cell = wd->cells;
    while (cell != NULL) {
        MJDictCell *next = cell->next;
        if (mj_cell_matches_hash(cell, khash)) {
            FT_ATOMIC_STORE_UINT8_RELAXED(cell->valid, 0);
            mj_unlink_cell(cell, 0);
        }
        cell = next;
    }
    if (wd->cells == NULL) {
        mj_remove_watched_dict(wd, 1);
    }
    return 0;
}

MJDictCell *
_PyMethodJit_AcquireDictCell(PyInterpreterState *interp, PyObject *dict)
{
    if (dict == NULL || !PyDict_CheckExact(dict)) {
        return NULL;
    }
    struct _PyMJGlobalWatchState *ws = mj_ensure_watch_state(interp);
    if (ws == NULL) {
        return NULL;
    }
    if (interp->dict_state.watchers[GLOBALS_WATCHER_ID] == NULL) {
        FT_ATOMIC_STORE_PTR_RELEASE(
            interp->dict_state.watchers[GLOBALS_WATCHER_ID],
            mj_globals_dict_watcher);
    }
    else if (interp->dict_state.watchers[GLOBALS_WATCHER_ID] !=
             mj_globals_dict_watcher) {
        return NULL;
    }
    size_t h = mj_dict_bucket(dict);
    MJWatchedDict *wd = ws->buckets[h];
    while (wd != NULL && wd->dict != dict) {
        wd = wd->next;
    }
    int created_wd = 0;
    if (wd == NULL) {
        wd = PyMem_RawMalloc(sizeof(*wd));
        if (wd == NULL) {
            return NULL;
        }
        wd->dict = dict;
        wd->ws = ws;
        wd->cells = NULL;
        wd->next = ws->buckets[h];
        ws->buckets[h] = wd;
        if (PyDict_Watch(GLOBALS_WATCHER_ID, dict) < 0) {
            PyErr_Clear();
            ws->buckets[h] = wd->next;
            PyMem_RawFree(wd);
            return NULL;
        }
        created_wd = 1;
    }
    MJDictCell *cell = PyMem_RawMalloc(sizeof(*cell));
    if (cell == NULL) {
        if (created_wd) {
            mj_remove_watched_dict(wd, 1);
        }
        return NULL;
    }
    cell->valid = 1;
    cell->nhashes = 0;
    cell->cap = MJ_DICT_CELL_INLINE_HASHES;
    cell->hashes = cell->inline_hashes;
    cell->watched = wd;
    cell->prev = NULL;
    cell->next = wd->cells;
    if (wd->cells != NULL) {
        wd->cells->prev = cell;
    }
    wd->cells = cell;
    return cell;
}

void
_PyMethodJit_FiniInterpreter(PyInterpreterState *interp)
{
    if (interp->dict_state.watchers[GLOBALS_WATCHER_ID] == mj_globals_dict_watcher) {
        FT_ATOMIC_STORE_PTR_RELEASE(
            interp->dict_state.watchers[GLOBALS_WATCHER_ID], NULL);
    }
    struct _PyMJGlobalWatchState *ws = interp->ceval.mj_globals;
    if (ws != NULL) {
        interp->ceval.mj_globals = NULL;
        for (size_t i = 0; i < MJ_GLOBAL_WATCH_BUCKETS; i++) {
            MJWatchedDict *wd = ws->buckets[i];
            while (wd != NULL) {
                MJWatchedDict *next_wd = wd->next;
                MJDictCell *cell = wd->cells;
                while (cell != NULL) {
                    MJDictCell *next_cell = cell->next;
                    FT_ATOMIC_STORE_UINT8_RELAXED(cell->valid, 0);
                    cell->watched = NULL;
                    cell->prev = NULL;
                    cell->next = NULL;
                    cell = next_cell;
                }
                PyMem_RawFree(wd);
                wd = next_wd;
            }
            MJLiveExecNode *ln = ws->live_execs[i];
            while (ln != NULL) {
                MJLiveExecNode *next_ln = ln->next;
                PyMem_RawFree(ln);
                ln = next_ln;
            }
        }
        PyMem_RawFree(ws);
    }
    if (_Py_IsMainInterpreter(interp)) {
        _PyMethodTarget_FiniSharedDealloc();
    }
}

/* ---- Diversion and metadata lifecycle ---------------------------------- */

int
_PyMethodJit_DivertWord(_PyJitUnit *unit, uint32_t i)
{
    assert(i < unit->nwords);
    if (unit->arms[i] == 0) {
        return 0;
    }
    if (unit->rejoin_bits != NULL) {
        unit->rejoin_bits[i >> 6] &= ~((uint64_t)1 << (i & 63));
    }
    uint8_t *start = (uint8_t *)unit->entries[i];
    assert((unit->code.start != NULL &&
            start >= unit->code.start && start < unit->code.start + unit->code.size) ||
           (unit->cold_code.start != NULL &&
            start >= unit->cold_code.start &&
            start < unit->cold_code.start + unit->cold_code.size));
    if (_PyJitTarget_DivertEntry(start, (const void *)_PyEval_JitDiverted) < 0) {
        Py_FatalError("method JIT: external entry cannot be diverted");
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
        assert(meta->divert_stub_off[i] != UINT32_MAX);
        if (unit->rejoin_bits != NULL && meta->gate_word != NULL &&
            meta->gate_word[i] < unit->nwords) {
            uint32_t gw = meta->gate_word[i];
            unit->rejoin_bits[gw >> 6] &= ~((uint64_t)1 << (gw & 63));
        }
        uint8_t *gate = _PyJitAsm_ResolveOffset(
            meta->body_gate_off[i], unit->hot_bytes,
            unit->code.start, unit->cold_code.start);
        const void *stub = _PyJitAsm_ResolveOffset(
            meta->divert_stub_off[i], unit->hot_bytes,
            unit->code.start, unit->cold_code.start);
        if (_PyJitTarget_DivertGate(gate, stub) < 0) {
            Py_FatalError("method JIT: internal body gate cannot be diverted");
        }
        return 1;
    }
    return 0;
}

void
_PyMethodJit_DivertAll(_PyJitUnit *unit)
{
    if (unit->rejoin_bits != NULL) {
        memset(unit->rejoin_bits, 0,
               (((size_t)unit->nwords + 63u) / 64u) * sizeof(uint64_t));
    }
    if (unit->code.start != NULL && _PyJitMemory_Unseal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be unsealed");
    }
    if (unit->cold_code.start != NULL && _PyJitMemory_Unseal(&unit->cold_code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be unsealed");
    }
    const MJUnitMeta *meta = (const MJUnitMeta *)unit->method_meta;
    for (uint32_t i = 0; i < unit->nwords; i++) {
        if (unit->arms[i] == 0) {
            continue;
        }
        if (_PyJitTarget_DivertEntryUnsealed((void *)unit->entries[i],
                                             (const void *)_PyEval_JitDiverted) < 0) {
            Py_FatalError("method JIT: external entry cannot be diverted");
        }
        if (meta != NULL && meta->body_gate_off[i] != UINT32_MAX) {
            uint8_t *gate = _PyJitAsm_ResolveOffset(
                meta->body_gate_off[i], unit->hot_bytes,
                unit->code.start, unit->cold_code.start);
            const void *stub = _PyJitAsm_ResolveOffset(
                meta->divert_stub_off[i], unit->hot_bytes,
                unit->code.start, unit->cold_code.start);
            if (_PyJitTarget_DivertGateUnsealed(gate, stub) < 0) {
                Py_FatalError("method JIT: internal body gate cannot be diverted");
            }
        }
    }
    if (unit->cold_code.start != NULL && _PyJitMemory_Seal(&unit->cold_code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be sealed");
    }
    if (unit->code.start != NULL && _PyJitMemory_Seal(&unit->code) < 0) {
        Py_FatalError("method JIT: superseded unit cannot be sealed");
    }
}

void
_PyMethodJit_FreeUnit(_PyJitUnit *unit)
{
    if (unit->rejoin_bits != NULL && unit->rejoin_bits != &unit->rejoin_inline) {
        PyMem_RawFree(unit->rejoin_bits);
    }
    unit->rejoin_bits = NULL;
    MJUnitMeta *meta = (MJUnitMeta *)unit->method_meta;
    if (meta != NULL) {
        _PyMethodJit_ReleaseDictCell(meta->globals_cell);
        _PyMethodJit_ReleaseDictCell(meta->builtins_cell);
        PyMem_RawFree(meta->body_gate_off);
        PyMem_RawFree(meta->divert_stub_off);
        PyMem_RawFree(meta->gate_word);
        PyMem_RawFree(meta);
        unit->method_meta = NULL;
    }
}

/* ---- CFG construction helpers ------------------------------------------ */

int
_PyMethodJit_StaticTarget(const _PyIRWord *words, uint32_t i)
{
    _PyIRWord w = words[i];
    const _PyIRFormat *fmt = _PyIR_FormatOf(IR_HANDLER(w));
    if (fmt->flags & _PyIR_NAMES_TARGET) {
        return -1;
    }
    if (fmt->flags & _PyIR_JUMPS) {
        return (int)IR_CD(w);
    }
    if (fmt->flags & _PyIR_FORWARD) {
        return (int)i + 1 + _PyIR_FormatDistance(fmt, w);
    }
    return -1;
}

int32_t
_PyMethodJit_NewBlock(MJMethod *m, int32_t py_word, uint8_t is_cold)
{
    if (m->failed) {
        return -1;
    }
    if (m->nblocks == m->blocks_cap) {
        uint32_t want = m->blocks_cap ? m->blocks_cap * 2 : 32;
        MJBlock *more = _PyJitZone_Grow(&m->zone, m->blocks,
                                          (size_t)m->blocks_cap * sizeof(MJBlock),
                                          (size_t)want * sizeof(MJBlock));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        m->blocks = more;
        m->blocks_cap = want;
    }
    uint32_t id = m->nblocks++;
    MJBlock *b = &m->blocks[id];
    memset(b, 0, sizeof(*b));
    b->id = id;
    b->py_word = py_word;
    b->is_cold = is_cold;
    b->cond = _PyJIT_NO_REF;
    b->call_out_slot = _PyJIT_NO_REF;
    b->helper_child = _PyJIT_NO_REF;
    b->helper_dst_off = _PyJIT_NO_REF;
    b->helper_first = _PyJIT_NO_REF;
    b->helper_count = _PyJIT_NO_REF;
    b->helper_kept_slot = -1;
    b->disp_frame = _PyJIT_NO_REF;
    b->disp_pc = _PyJIT_NO_REF;
    b->label = -1;
    for (int i = 0; i < MJ_MAX_CASES; i++) {
        b->succ[i] = -1;
        b->payload_slot[i] = -1;
        b->second_slot[i] = -1;
    }
    b->ir = _PyJitIR_New(&m->zone, 0);
    if (b->ir == NULL) {
        m->failed = 1;
        return -1;
    }
    return (int32_t)id;
}

int
_PyMethodJit_AddGuard(MJMethod *m, MJBlock *b, int32_t target_block)
{
    if (m->failed) {
        return -1;
    }
    if (b->nguards >= MJ_MAX_BLOCK_GUARDS) {
        m->failed = 1;
        return -1;
    }
    if (b->nguards == b->guards_cap) {
        uint16_t want = b->guards_cap ? (uint16_t)(b->guards_cap * 2) : 8;
        int32_t *more = _PyJitZone_Grow(&m->zone, b->guard_targets,
                                          (size_t)b->guards_cap * sizeof(int32_t),
                                          (size_t)want * sizeof(int32_t));
        if (more == NULL) {
            m->failed = 1;
            return -1;
        }
        b->guard_targets = more;
        b->guards_cap = want;
    }
    int idx = (int)b->nguards++;
    b->guard_targets[idx] = target_block;
    uint16_t snap = _PyJitIR_Snapshot(b->ir, _PyTRACE_SNAP_BEFORE, 0, 0,
                                        NULL, 0, NULL, 0, NULL, 0);
    if (snap == _PyJIT_NO_SNAP || (int)snap != idx) {
        m->failed = 1;
        return -1;
    }
    return idx;
}

int32_t
_PyMethodJit_GetMissBlock(MJMethod *m, uint32_t w)
{
    if (m->winfo[w].miss_block >= 0) {
        return m->winfo[w].miss_block;
    }
    int32_t id = _PyMethodJit_NewBlock(m, -1, 1);
    if (id < 0) {
        return -1;
    }
    m->blocks[id].term = MJ_TERM_EXIT_MISS;
    m->blocks[id].exit_word = w;
    m->winfo[w].miss_block = id;
    return id;
}

int32_t
_PyMethodJit_GetInterpretBlock(MJMethod *m, uint32_t w)
{
    if (m->winfo[w].interpret_block >= 0) {
        return m->winfo[w].interpret_block;
    }
    int32_t id = _PyMethodJit_NewBlock(m, -1, 1);
    if (id < 0) {
        return -1;
    }
    m->blocks[id].term = MJ_TERM_EXIT_INTERPRET;
    m->blocks[id].exit_word = w;
    m->winfo[w].interpret_block = id;
    return id;
}

static int
alloc_osr_sites(MJMethod *m)
{
    if (m->nsites == 0) {
        return 0;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    m->unit->sites = PyMem_RawCalloc(m->nsites, sizeof(m->unit->sites[0]));
    if (m->unit->sites == NULL) {
        return -1;
    }
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || m->winfo[w].site_idx == UINT32_MAX) {
            continue;
        }
        _PyTraceSlot *slot = _PyTrace_SlotAlloc(interp);
        if (slot == NULL) {
            return -1;
        }
        slot->count = INT32_MAX;
        slot->word = w;
        uint32_t idx = m->winfo[w].site_idx;
        m->unit->sites[idx].slot = slot;
        m->unit->nsites++;
    }
    assert(m->unit->nsites == m->nsites);
    return 0;
}

/* ---- Diagnostic dumping via _PyJitLog_* -------------------------------- */

static void
mj_dump_term(const PyInterpreterState *interp, const MJBlock *b)
{
    switch (b->term) {
        case MJ_TERM_JUMP:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "jump(%B)", (int)b->succ[0]);
            break;
        case MJ_TERM_BRANCH:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "branch(%R ? %B : %B)",
                         (unsigned)b->cond, (int)b->succ[0], (int)b->succ[1]);
            break;
        case MJ_TERM_CASES: {
            const char *opname = b->call_op < _PyJIT_OP_COUNT
                ? _PyJit_Ops[b->call_op].name : "?";
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "cases(%s", opname);
            for (int i = 0; i < b->call_nargs; i++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             i == 0 ? " %R" : ",%R",
                             (unsigned)b->call_args[i]);
            }
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " ->");
            for (int ci = 0; ci < b->ncases; ci++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             ci == 0 ? " %B" : "|%B", (int)b->succ[ci]);
                if (b->payload_slot[ci] >= 0) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                                 "[t%d]", (int)b->payload_slot[ci]);
                }
                if (b->second_slot[ci] >= 0) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                                 "[t%d]", (int)b->second_slot[ci]);
                }
            }
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, ")%s",
                         b->drain_after ? " [drain]" : "");
            break;
        }
        case MJ_TERM_JUMP_WARM:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "jump_warm(w%u->w%u %B site=%u)",
                         b->warm_word, b->warm_target, (int)b->succ[0], b->site_idx);
            break;
        case MJ_TERM_TAKE_ARGS:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "take_args(w%u child=%R dst=%R first=%R n=%R -> %B)",
                         b->helper_word, (unsigned)b->helper_child,
                         (unsigned)b->helper_dst_off, (unsigned)b->helper_first,
                         (unsigned)b->helper_count, (int)b->succ[0]);
            break;
        case MJ_TERM_SPEND_ARGS:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "spend_args(w%u kept=%lld -> %B)",
                         b->helper_word, (long long)b->helper_kept_slot, (int)b->succ[0]);
            break;
        case MJ_TERM_ALLOC_INIT:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "alloc_init(w%u tp=%R -> %B[t%d]|%B)",
                         b->helper_word, (unsigned)b->helper_child,
                         (int)b->succ[0], (int)b->payload_slot[0], (int)b->succ[1]);
            break;
        case MJ_TERM_MATERIALIZE:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "materialize(w%u->cw%u base=t%u n=%u flags=0x%x)",
                         b->mat->call_w, b->mat->resume_cw,
                         (unsigned)b->mat->tpl_base, (unsigned)b->mat->tpl_count,
                         (unsigned)b->mat->flags);
            break;
        case MJ_TERM_GEN_SUSPEND:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "gen_suspend(w%u val=%R slot=%u state=%u)",
                         b->helper_word, (unsigned)b->helper_child,
                         (unsigned)(b->raise_entry & 0xFFFFu),
                         (unsigned)(b->raise_entry >> 16));
            break;
        case MJ_TERM_GEN_RETURN:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "gen_return(w%u val=%R empty=%u)",
                         b->helper_word, (unsigned)b->helper_child,
                         (unsigned)b->disp_entry_zero);
            break;
        case MJ_TERM_EXIT_INTERPRET:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "exit_interpret(w%u)", b->exit_word);
            break;
        case MJ_TERM_EXIT_MISS:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "exit_miss(w%u)", b->exit_word);
            break;
        case MJ_TERM_EXIT_RAISE:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                         "exit_raise(w%u entry=%u%s)",
                         b->exit_word, b->raise_entry,
                         b->raise_use_frame_ip ? " frame_ip" : "");
            break;
        case MJ_TERM_EXIT_REDIRECT:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "exit_redirect()");
            break;
        case MJ_TERM_EXIT_DISPATCH:
            if (b->disp_pc == _PyJIT_NO_REF) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_dispatch(frame=%R, pc=frame->ip)",
                             (unsigned)b->disp_frame);
            }
            else {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                             "exit_dispatch(frame=%R, pc=%R)",
                             (unsigned)b->disp_frame, (unsigned)b->disp_pc);
            }
            break;
        case MJ_TERM_NONE:
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "NONE");
            break;
    }
}

static void
mj_dump_method(const PyInterpreterState *interp, const MJMethod *m)
{
    uint32_t nheads = 0, nlowered = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (m->winfo[w].is_head) {
            nheads++;
            if (m->winfo[w].lowered) {
                nlowered++;
            }
        }
    }
    uint32_t nreach = 0, nhot_blk = 0, ncold_blk = 0;
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (m->reachable != NULL && !m->reachable[bi]) {
            continue;
        }
        nreach++;
        if (m->blocks[bi].is_cold) {
            ncold_blk++;
        }
        else {
            nhot_blk++;
        }
    }
    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_SUMMARY,
                 "[method-jit] %C words=%u lowered=%u/%u blocks=%u(%u/%u) hot=%u cold=%u miss_copies=%u sites=%u\n",
                 m->code, m->nwords, nlowered, nheads, nreach, nhot_blk, ncold_blk,
                 m->unit->hot_bytes, m->unit->cold_bytes, m->unit->miss_copies, m->nsites);

    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_ALL,
                 "  code=[%p, %p) cold=[%p, %p) frame_size=%u max_tpl_slots=%u\n",
                 (const void *)m->unit->code.start,
                 (const void *)(m->unit->code.start + m->unit->code.size),
                 (const void *)m->unit->cold_code.start,
                 (const void *)(m->unit->cold_code.start + m->unit->cold_code.size),
                 m->frame_size, m->max_tpl_slots);
    if (!_PyJitLog_ChannelOn(interp, _PyJIT_LOG_METHOD_CFG)) {
        return;
    }
    int dump_ir = _PyJitLog_ChannelOn(interp, _PyJIT_LOG_METHOD_IR);
    FILE *sink = _PyJitLog_Sink(interp);
    for (uint32_t bi = 0; bi < m->nblocks; bi++) {
        if (m->reachable != NULL && !m->reachable[bi]) {
            continue;
        }
        const MJBlock *b = &m->blocks[bi];
        JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG,
                     "  %B [%s]", (int)b->id, b->is_cold ? "cold" : "hot");
        if (b->py_word >= 0 && (uint32_t)b->py_word < m->nwords) {
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " [w%d %W]",
                         b->py_word, m->words[b->py_word]);
        }
        if (b->has_body_gate) {
            JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " [gate]");
        }
        JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, " nins=%u guards=%u -> ",
                     b->ir != NULL ? b->ir->nins : 0u, (unsigned)b->nguards);
        mj_dump_term(interp, b);
        JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_CFG, "\n");
        if (dump_ir && b->ir != NULL) {
            for (uint32_t k = 0; k < b->ir->nins; k++) {
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_IR, "    ");
                (void)_PyJitIR_WriteIns(sink, b->ir, NULL, k);
                const _PyJitIns *ins = &b->ir->ins[k];
                if (ins->snap != _PyJIT_NO_SNAP && ins->snap < b->nguards) {
                    JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_IR, " -> %B",
                                 (int)b->guard_targets[ins->snap]);
                }
                JIT_LOG_CONT(interp, _PyJIT_LOG_METHOD_IR, "\n");
            }
        }
    }
}

/* ---- CFG & SSA structural verifier (assert/debug builds) --------------- */

#ifndef NDEBUG
static void
mj_verify_fail(const PyCodeObject *code, const char *fmt, ...)
{
    FILE *sink = _PyJitLog_Sink(_PyInterpreterState_GET());
    (void)fputs("method-jit verify failed in ", sink);
    (void)_PyJitLog_WriteCodeName(sink, code);
    (void)fputs(": ", sink);
    va_list ap;
    va_start(ap, fmt);
    (void)vfprintf(sink, fmt, ap);
    va_end(ap);
    (void)fputc('\n', sink);
    assert(0);
}

#define MJ_VERIFY_CHECK(cond, ...)                                           \
    do {                                                                     \
        if (!(cond)) {                                                       \
            mj_verify_fail(m->code, __VA_ARGS__);                            \
        }                                                                    \
    } while (0)

void
_PyMethodJit_Verify(const MJMethod *m)
{
    uint32_t nb = m->nblocks;
    MJ_VERIFY_CHECK(nb > 0 && m->blocks != NULL, "no blocks allocated");

    uint8_t *reach = PyMem_RawCalloc(nb, 1);
    uint32_t *q = PyMem_RawMalloc((size_t)nb * sizeof(uint32_t));
    if (reach == NULL || q == NULL) {
        PyMem_RawFree(reach);
        PyMem_RawFree(q);
        return;
    }

    uint32_t qh = 0, qt = 0;
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head) {
            continue;
        }
        if (m->winfo[w].miss_block >= 0) {
            MJ_VERIFY_CHECK((uint32_t)m->winfo[w].miss_block < nb,
                            "w%u miss_block=%d out of range [0,%u)",
                            w, m->winfo[w].miss_block, nb);
        }
        if (m->winfo[w].interpret_block >= 0) {
            MJ_VERIFY_CHECK((uint32_t)m->winfo[w].interpret_block < nb,
                            "w%u interpret_block=%d out of range [0,%u)",
                            w, m->winfo[w].interpret_block, nb);
        }
        if (m->winfo[w].lowered) {
            if (m->winfo[w].ebb_head == w) {
                int32_t eb = m->winfo[w].entry_block;
                MJ_VERIFY_CHECK(eb >= 0 && (uint32_t)eb < nb,
                                "lowered EBB head w%u has invalid entry_block=%d (nblocks=%u)",
                                w, eb, nb);
                if (!reach[eb]) {
                    reach[eb] = 1;
                    q[qt++] = (uint32_t)eb;
                }
            }
            else {
                MJ_VERIFY_CHECK(m->winfo[w].entry_block == -1,
                                "merged EBB word w%u must not own entry_block=%d",
                                w, m->winfo[w].entry_block);
            }
        }
    }

    while (qh < qt) {
        uint32_t bi = q[qh++];
        const MJBlock *b = &m->blocks[bi];
        MJ_VERIFY_CHECK(b->id == bi, "B%u has mismatched id=%u", bi, b->id);
        MJ_VERIFY_CHECK(b->ir != NULL, "B%u has NULL ir", bi);
        MJ_VERIFY_CHECK(b->term != MJ_TERM_NONE, "B%u has MJ_TERM_NONE", bi);
        MJ_VERIFY_CHECK(b->nguards == b->ir->nsnaps,
                        "B%u nguards=%u != ir->nsnaps=%u",
                        bi, (unsigned)b->nguards, b->ir->nsnaps);

        char vmsg[256] = "";
        if (_PyJitIR_VerifyBlockStruct(b->ir, _PyJIT_VERIFY_METHOD,
                                         vmsg, sizeof(vmsg)) < 0) {
            mj_verify_fail(m->code, "B%u: %s", bi, vmsg);
        }

        uint32_t nins = b->ir->nins;
        for (uint16_t g = 0; g < b->nguards; g++) {
            int32_t tgt = b->guard_targets[g];
            MJ_VERIFY_CHECK(tgt >= 0 && (uint32_t)tgt < nb,
                            "B%u guard[%u]=%d out of range [0,%u)",
                            bi, (unsigned)g, tgt, nb);
            if (!reach[tgt]) {
                reach[tgt] = 1;
                q[qt++] = (uint32_t)tgt;
            }
        }

        int nsucc = 0;
        switch (b->term) {
            case MJ_TERM_JUMP:
                nsucc = 1;
                break;
            case MJ_TERM_BRANCH:
                nsucc = 2;
                MJ_VERIFY_CHECK(b->cond < nins,
                                "B%u BRANCH cond=%%%u >= nins=%u",
                                bi, (unsigned)b->cond, nins);
                MJ_VERIFY_CHECK(_PyJitRep_Accepts(_PyJIT_REP_BOOL, b->ir->ins[b->cond].rep),
                                "B%u BRANCH cond=%%%u has non-bool rep %u",
                                bi, (unsigned)b->cond, (unsigned)b->ir->ins[b->cond].rep);
                break;
            case MJ_TERM_CASES: {
                MJ_VERIFY_CHECK(b->ncases >= 1 && b->ncases <= MJ_MAX_CASES,
                                "B%u CASES ncases=%u invalid", bi, (unsigned)b->ncases);
                MJ_VERIFY_CHECK(b->call_op < _PyJIT_OP_COUNT &&
                                _PyJit_Ops[b->call_op].lowering == _PyJIT_LOWER_CALL,
                                "B%u CASES call_op=%u is not LOWER_CALL",
                                bi, (unsigned)b->call_op);
                const _PyJitOpInfo *cinfo = &_PyJit_Ops[b->call_op];
                MJ_VERIFY_CHECK(b->call_nargs <= _PyJIT_MAX_ARGS + 1,
                                "B%u CASES call_nargs=%u out of range",
                                bi, (unsigned)b->call_nargs);
                for (int i = 0; i < b->call_nargs; i++) {
                    MJ_VERIFY_CHECK(b->call_args[i] < nins,
                                    "B%u CASES call_args[%d]=%%%u >= nins=%u",
                                    bi, i, (unsigned)b->call_args[i], nins);
                    uint8_t want = i < cinfo->nargs ? cinfo->args[i] : _PyJIT_REP_PTR;
                    uint8_t have = b->ir->ins[b->call_args[i]].rep;
                    MJ_VERIFY_CHECK(_PyJitRep_Accepts(want, have),
                                    "B%u CASES %s arg[%d]=%%%u has rep %u, not %u",
                                    bi, cinfo->name, i, (unsigned)b->call_args[i],
                                    (unsigned)have, (unsigned)want);
                }
                MJ_VERIFY_CHECK(b->call_out_slot == _PyJIT_NO_REF ||
                                (b->call_out_slot < nins &&
                                 b->ir->ins[b->call_out_slot].rep == _PyJIT_REP_PTR),
                                "B%u CASES call_out_slot=%%%u invalid or non-PTR",
                                bi, (unsigned)b->call_out_slot);
                for (int ci = 0; ci < b->ncases; ci++) {
                    MJ_VERIFY_CHECK(b->payload_slot[ci] == -1 ||
                                    (b->payload_slot[ci] >= 0 &&
                                     b->payload_slot[ci] < (int)m->max_tpl_slots),
                                    "B%u CASES payload_slot[%d]=%d out of range [0,%u)",
                                    bi, ci, (int)b->payload_slot[ci], m->max_tpl_slots);
                    MJ_VERIFY_CHECK(b->second_slot[ci] == -1 ||
                                    (b->second_slot[ci] >= 0 &&
                                     b->second_slot[ci] < (int)m->max_tpl_slots),
                                    "B%u CASES second_slot[%d]=%d out of range [0,%u)",
                                    bi, ci, (int)b->second_slot[ci], m->max_tpl_slots);
                }
                nsucc = b->ncases;
                break;
            }
            case MJ_TERM_JUMP_WARM:
                nsucc = 1;
                MJ_VERIFY_CHECK(b->warm_word < m->nwords && b->warm_target < m->nwords,
                                "B%u JUMP_WARM words (%u->%u) out of range [0,%u)",
                                bi, b->warm_word, b->warm_target, m->nwords);
                MJ_VERIFY_CHECK(b->site_idx < m->nsites,
                                "B%u JUMP_WARM site_idx=%u >= nsites=%u",
                                bi, b->site_idx, m->nsites);
                break;
            case MJ_TERM_TAKE_ARGS:
                nsucc = 1;
                MJ_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u TAKE_ARGS helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                MJ_VERIFY_CHECK(b->helper_child < nins && b->helper_dst_off < nins &&
                                b->helper_first < nins && b->helper_count < nins,
                                "B%u TAKE_ARGS refs out of range (nins=%u)", bi, nins);
                MJ_VERIFY_CHECK(b->ir->ins[b->helper_child].rep == _PyJIT_REP_PTR &&
                                _PyJitRep_Accepts(_PyJIT_REP_I64, b->ir->ins[b->helper_dst_off].rep) &&
                                _PyJitRep_Accepts(_PyJIT_REP_I64, b->ir->ins[b->helper_first].rep) &&
                                _PyJitRep_Accepts(_PyJIT_REP_I64, b->ir->ins[b->helper_count].rep),
                                "B%u TAKE_ARGS operand rep mismatch", bi);
                break;
            case MJ_TERM_SPEND_ARGS:
                nsucc = 1;
                MJ_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u SPEND_ARGS helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                break;
            case MJ_TERM_ALLOC_INIT:
                nsucc = 2;
                MJ_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u ALLOC_INIT helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                MJ_VERIFY_CHECK(b->helper_child < nins &&
                                b->ir->ins[b->helper_child].rep == _PyJIT_REP_PTR,
                                "B%u ALLOC_INIT tp=%%%u invalid or non-PTR",
                                bi, (unsigned)b->helper_child);
                MJ_VERIFY_CHECK(b->payload_slot[0] >= 0 &&
                                b->payload_slot[0] < (int)m->max_tpl_slots,
                                "B%u ALLOC_INIT payload_slot=%d out of range",
                                bi, (int)b->payload_slot[0]);
                break;
            case MJ_TERM_MATERIALIZE:
                MJ_VERIFY_CHECK(b->mat != NULL && b->mat->callee_exec != NULL,
                                "B%u MATERIALIZE missing mat desc", bi);
                MJ_VERIFY_CHECK(b->mat->call_w < m->nwords,
                                "B%u MATERIALIZE call_w=%u >= nwords=%u",
                                bi, b->mat->call_w, m->nwords);
                MJ_VERIFY_CHECK((uint32_t)b->mat->tpl_base + b->mat->tpl_count <= m->max_tpl_slots,
                                "B%u MATERIALIZE tpl range [%u,%u) exceeds max_tpl_slots=%u",
                                bi, (unsigned)b->mat->tpl_base,
                                (unsigned)b->mat->tpl_base + b->mat->tpl_count,
                                m->max_tpl_slots);
                break;
            case MJ_TERM_GEN_SUSPEND:
            case MJ_TERM_GEN_RETURN:
                MJ_VERIFY_CHECK(b->helper_word < m->nwords,
                                "B%u GEN term helper_word=%u >= nwords=%u",
                                bi, b->helper_word, m->nwords);
                MJ_VERIFY_CHECK(b->helper_child < nins &&
                                b->ir->ins[b->helper_child].rep == _PyJIT_REP_WORD,
                                "B%u GEN term val=%%%u invalid or non-WORD",
                                bi, (unsigned)b->helper_child);
                break;
            case MJ_TERM_EXIT_INTERPRET:
            case MJ_TERM_EXIT_MISS:
            case MJ_TERM_EXIT_RAISE:
                MJ_VERIFY_CHECK(b->exit_word < m->nwords,
                                "B%u EXIT word=%u >= nwords=%u",
                                bi, b->exit_word, m->nwords);
                break;
            case MJ_TERM_EXIT_REDIRECT:
                break;
            case MJ_TERM_EXIT_DISPATCH:
                MJ_VERIFY_CHECK(b->disp_frame < nins,
                                "B%u EXIT_DISPATCH disp_frame=%%%u >= nins=%u",
                                bi, (unsigned)b->disp_frame, nins);
                MJ_VERIFY_CHECK(b->ir->ins[b->disp_frame].rep == _PyJIT_REP_PTR,
                                "B%u EXIT_DISPATCH disp_frame=%%%u has rep %u, not PTR",
                                bi, (unsigned)b->disp_frame,
                                (unsigned)b->ir->ins[b->disp_frame].rep);
                MJ_VERIFY_CHECK(b->disp_pc == _PyJIT_NO_REF ||
                                (b->disp_pc < nins &&
                                 b->ir->ins[b->disp_pc].rep == _PyJIT_REP_PTR),
                                "B%u EXIT_DISPATCH disp_pc=%%%u invalid or non-PTR",
                                bi, (unsigned)b->disp_pc);
                break;
            case MJ_TERM_NONE:
                Py_UNREACHABLE();
        }
        for (int i = 0; i < nsucc; i++) {
            int32_t s = b->succ[i];
            MJ_VERIFY_CHECK(s >= 0 && (uint32_t)s < nb,
                            "B%u succ[%d]=%d out of range [0,%u)", bi, i, s, nb);
            if (!reach[s]) {
                reach[s] = 1;
                q[qt++] = (uint32_t)s;
            }
        }
    }

    PyMem_RawFree(reach);
    PyMem_RawFree(q);
}
#undef MJ_VERIFY_CHECK
#endif  /* !NDEBUG */

_PyMethodJitCompileStatus
_PyMethodJit_Compile(PyCodeObject *code, _PyCodeExec *exec, _PyJitUnit *unit,
                     _PyInterpreterFrame *evaluating)
{
    /* Defer compilation when the C stack is already near its soft limit
     * (e.g. deep C recursion) so compiler frames never touch the guard page. */
    PyThreadState *tstate = _PyThreadState_GET();
    if (tstate != NULL) {
        uintptr_t here = _Py_get_machine_stack_pointer();
        uintptr_t limit = ((_PyThreadStateImpl *)tstate)->c_stack_soft_limit;
        if (limit != 0 && (here < limit || (here - limit) < 65536)) {
            return _PyMJ_COMPILE_DEFER;
        }
    }

    MJMethod m;
    memset(&m, 0, sizeof(m));
    m.code = code;
    m.exec = exec;
    m.unit = unit;
    m.words = exec->words;
    m.nwords = exec->nwords;
    if (evaluating != NULL && evaluating->f_globals != NULL &&
        PyDict_CheckExact(evaluating->f_globals)) {
        m.compile_globals = evaluating->f_globals;
        if (evaluating->f_funcobj != NULL &&
            PyFunction_Check(evaluating->f_funcobj)) {
            PyObject *b = ((PyFunctionObject *)evaluating->f_funcobj)->func_builtins;
            if (b != NULL && PyDict_CheckExact(b)) {
                m.compile_builtins = b;
            }
        }
    }
    _PyJitZone_Init(&m.zone);

    int rc = -1;
    if (_PyMethodPlan_Build(&m) < 0) {
        goto done;
    }
    if (alloc_osr_sites(&m) < 0) {
        goto done;
    }
    if (_PyMethodJit_ExpandMethod(&m) < 0 || m.failed) {
        goto done;
    }
    _PyMethodJit_Verify(&m);
    rc = _PyMethodJit_EmitMethod(&m);
    if (rc == 0) {
        PyInterpreterState *interp = _PyInterpreterState_GET();
        if (_PyJitLog_Enabled(interp, _PyJIT_LOG_METHOD_SUMMARY, code)) {
            mj_dump_method(interp, &m);
        }
    }

done:
    _PyMethodJit_ReleaseDictCell(m.globals_cell);
    _PyMethodJit_ReleaseDictCell(m.builtins_cell);
    _PyJitZone_Fini(&m.zone);
    return rc == 0 ? _PyMJ_COMPILE_OK : _PyMJ_COMPILE_UNCOMPILABLE;
}

#endif  /* _PY_JIT_SUPPORTED */
