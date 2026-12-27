/*
 * Abstract frame stack and slot-home model (_PyTraceState_*) for carry
 * analysis and template expansion. Level 0 is the root frame and levels
 * d > 0 are inlined callees.
 *
 * Tracks per-slot values (home), HOME_UNTOUCHED/HOME_DIRTY/HOME_COMMITTED
 * state, first-write order, trace.Flush, exit snapshots, and inlined frame
 * push/enter/retirement while exposing only the read-only innermost
 * compiler.act to other modules. Snapshots and flushes emit exact dirty
 * homes and release sets; virtual levels hold VFRAME markers until
 * passes/vframe.c materializes them.
 */

#include "Python.h"
#include "pycore_ceval.h"         // IR_COMPLETE_HEAD
#include "pycore_interpframe.h"   // _PyFrame_NumSlotsForCodeObject()
#include "pycore_typeobject.h"    // _PyType_LookupByVersion()

#include "jit_trace.h"        // _Py_TRACE_RECORDING

#if _Py_TRACE_RECORDING

#define PYJIT_ALLOW_TRACE_BUILD_IMPL 1
#include "build_impl.h"

/* A frame of the trace's stack.  Its logical frame (ir->lframes) is what
 * the trace records of the activation; the rest is the walk's.  A caller's
 * fields wait here while its callee runs. */
typedef struct {
    _PyJitRef frame;
    uint16_t lframe;
    PyCodeObject *code;
    const _PyIRWord *words;
    int nslots;
    _PyJitRef *home;
    _PyJitRef *mem_val;
    uint16_t *dirty_list;
    uint8_t *dirty;
    uint8_t *ever_written;
    uint8_t *flushed_nonzero;
    uint8_t *mem_state;
    int ndirty;
    /* A caller's: whether a row that ran Python since the enter may have
     * moved its return head (a monitoring walk) */
    int python;
    int call_entry;         // the log entry of the call word
    /* The frame was bound by a row (push_plan, push_init): its slots are
     * in memory */
    int bound;
    /* A frame already on the stack at trace entry (level 0 always; levels
     * 1..log->side_depth for a side trace started inside an inlined frame) */
    int preexisting;
    /* A virtual level (frame is its VFRAME marker) and its function, an
     * owner the level holds until its materialization takes it */
    int virt;
    _PyJitRef func;
    /* Whether any dirty owned word was recorded on this level since its last
     * frame/full flush (so retire_level emits a clean flush snapshot even if
     * all slots were later cleared back to MEM_ZERO). */
    uint8_t had_dirty_owner;
    /* Caller provenance scope saved on PushInline; restored when level pops. */
    JitLocScope loc_scope;
} level;

struct frame_state {
    level lv[MAX_LEVELS];
    /* The frame that the word's push allocated (frame.Allocate) and the
     * slots it filled, which are the callee's dirty homes at the enter, or
     * that a row bound in memory (push_bound); the call word's recursion
     * guard */
    _PyJitRef push_frame;
    int push_bound;
    uint16_t push_slot[MAX_PENDING];
    _PyJitRef push_value[MAX_PENDING];
    int npush;
    /* The push is virtual (push_frame is a VFRAME marker), and the function
     * its header takes */
    int push_virtual;
    _PyJitRef push_func;
    /* The owners of a virtual level that the word's return retired, which
     * the deliver closes once the caller's home has the result */
    _PyJitRef retired[MAX_PENDING];
    int nretired;
    _PyJitRef recursion_left;
    /* The walk's enters so far, and the logical frame of each enter of the
     * peeled iteration, which the loop's same enter shares */
    int peeling;
    uint32_t nenters;
    uint16_t *peel_lframes;
    uint32_t npeel_lframes, peel_lframes_cap;
    int nflush;
};

/* A home's state in a level's slot map (level.dirty) */
enum {
    HOME_UNTOUCHED,         // the frame's slot holds the value; no snapshot lists it
    HOME_DIRTY,             // written by the trace and not stored: exits store it
    HOME_COMMITTED,         // stored by a trace.Flush since the trace wrote it
};

/* What frame memory currently holds for a slot (level.mem_state), used to
 * elide redundant trace.Flush and exit stores when memory already matches. */
enum {
    MEM_UNKNOWN = 0,        // unknown contents in frame memory
    MEM_ZERO = 1,           // frame slot in memory is provably PyValue_NULL (0)
    MEM_VAL = 2,            // frame slot in memory holds uncounted non-object mem_val[slot]
};

static inline int
is_const_zero_word(compiler *c, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    return r < sp.n && sp.ins[r].op == _PyJIT_OP_core_Const &&
           sp.ins[r].rep == _PyJIT_REP_WORD &&
           _PyJitV_core_Const_sp(sp, r).value == 0;
}

static int
is_dse_safe_val(compiler *c, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (r == _PyJIT_NO_REF || r >= sp.n) {
        return 0;
    }
    if (sp.ins[r].rep != _PyJIT_REP_WORD || !uncounted(c, r)) {
        return 0;
    }
    int k = kind_of(c, r);
    return k == _PyJIT_KIND_INT || k == _PyJIT_KIND_FLOAT ||
           k == _PyJIT_KIND_INDEX;
}

static int
same_dse_val(compiler *c, _PyJitRef a, _PyJitRef b)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (a == _PyJIT_NO_REF || b == _PyJIT_NO_REF ||
        a >= sp.n || b >= sp.n)
    {
        return 0;
    }
    if (a == b) {
        return 1;
    }
    return sp.ins[a].op == _PyJIT_OP_core_Const &&
           sp.ins[b].op == _PyJIT_OP_core_Const &&
           sp.ins[a].rep == sp.ins[b].rep &&
           _PyJitV_core_Const_sp(sp, a).value == _PyJitV_core_Const_sp(sp, b).value;
}

static void
dirty_remove(level *l, int slot)
{
    if (l->dirty[slot] == HOME_UNTOUCHED) {
        return;
    }
    l->dirty[slot] = HOME_UNTOUCHED;
    for (int i = 0; i < l->ndirty; i++) {
        if (l->dirty_list[i] == (uint16_t)slot) {
            for (int j = i; j + 1 < l->ndirty; j++) {
                l->dirty_list[j] = l->dirty_list[j + 1];
            }
            l->ndirty--;
            return;
        }
    }
}

static int
alloc_level_slots(_PyJitZone *zone, level *l, int nslots)
{
    size_t bytes = (size_t)nslots * (2 * sizeof(_PyJitRef) + sizeof(uint16_t) + 4) + 32;
    char *mem = _PyJitZone_Alloc(zone, bytes);
    if (mem == NULL) {
        return -1;
    }
    l->nslots = nslots;
    l->home = (_PyJitRef *)mem;
    l->mem_val = l->home + nslots;
    l->dirty_list = (uint16_t *)(l->mem_val + nslots);
    l->dirty = (uint8_t *)(l->dirty_list + nslots);
    l->ever_written = l->dirty + nslots;
    l->flushed_nonzero = l->ever_written + nslots;
    l->mem_state = l->flushed_nonzero + nslots;
    for (int i = 0; i < nslots; i++) {
        l->home[i] = _PyJIT_NO_REF;
        l->mem_val[i] = _PyJIT_NO_REF;
    }
    return 0;
}

/* The innermost level */
#define TOP(c) (&(c)->fs->lv[(c)->act.depth])

/* The innermost activation, as the other modules see it */
static void
sync_act(compiler *c)
{
    const level *l = TOP(c);
    c->act.frame = l->frame;
    c->act.code = l->code;
    c->act.words = l->words;
    c->act.nslots = l->nslots;
}

int
_PyTraceState_New(compiler *c, PyCodeObject *code)
{
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    c->fs = _PyJitZone_Alloc(c->zone, sizeof(struct frame_state));
    if (c->fs == NULL) {
        return -1;
    }
    memset(c->fs, 0, sizeof(*c->fs));
    level *root = &c->fs->lv[0];
    root->code = code;
    root->words = code->_co_exec->words;
    if (alloc_level_slots(c->zone, root, nslots) < 0) {
        c->fs = NULL;
        return -1;
    }
    c->act.depth = 0;
    sync_act(c);
    return 0;
}

/* Back to the root's level (a refused walk may stop inside a callee), with
 * no home touched; the trace's first code and logical frame are the root's */
void
_PyTraceState_Begin(compiler *c)
{
    c->act.depth = 0;
    sync_act(c);
    JitLocTable *loctab = _PyJitIR_LocTab(c->ir);
    if (loctab != NULL) {
        uint32_t root_cw = (c->lp.side && c->log != NULL && c->log->side_depth > 0)
            ? c->log->side_frames[0].call_word
            : c->lp.start;
        _PyJitLocCursor_Init(&c->loc, loctab, 0, root_cw);
    }
    (void)_PyJitIR_Code(c->ir, c->act.code);
    (void)_PyJitIR_LFrame(c->ir, &(_PyTraceLFrame){
        .code = 0, .caller = _PyTRACE_NO_LFRAME, .kind = _PyTRACE_LFRAME_ROOT,
        .exc = _PyTRACE_EXC_THREAD, .nlocals = (uint16_t)c->act.code->co_nlocalsplus});
    c->fs->lv[0].lframe = 0;
    c->fs->lv[0].preexisting = 1;
    c->fs->lv[0].call_entry = -1;
    c->fs->lv[0].python = 0;
    c->fs->nflush = 0;
    c->fs->nretired = 0;
    c->fs->recursion_left = _PyJIT_NO_REF;
    c->fs->push_frame = _PyJIT_NO_REF;
    for (int i = 0; i < c->act.nslots; i++) {
        TOP(c)->home[i] = _PyJIT_NO_REF;
        TOP(c)->mem_val[i] = _PyJIT_NO_REF;
    }
    memset(TOP(c)->dirty, 0, c->act.nslots);
    memset(TOP(c)->ever_written, 0, c->act.nslots);
    memset(TOP(c)->flushed_nonzero, 0, c->act.nslots);
    memset(TOP(c)->mem_state, 0, c->act.nslots);
    TOP(c)->ndirty = 0;
}

void
_PyTraceState_SetRootFrame(compiler *c, _PyJitRef frame)
{
    c->fs->lv[0].frame = frame;
    sync_act(c);
}

_PyJitRef
_PyTraceState_Home(compiler *c, int slot)
{
    return TOP(c)->home[slot];
}

_PyJitRef
_PyTraceState_LevelHome(compiler *c, int lev, int slot)
{
    return c->fs->lv[lev].home[slot];
}

void
_PyTraceState_SetLevelEntryHome(compiler *c, int lev, int slot, _PyJitRef r)
{
    c->fs->lv[lev].home[slot] = r;
}

void
_PyTraceState_SetEntryHome(compiler *c, int slot, _PyJitRef r)
{
    _PyTraceState_SetLevelEntryHome(c, 0, slot, r);
}

void
_PyTraceState_DirtyLevelHome(compiler *c, int lev, int slot)
{
    level *l = &c->fs->lv[lev];
    l->ever_written[slot] = 1;
    if (l->dirty[slot] == HOME_UNTOUCHED) {
        l->dirty_list[l->ndirty++] = (uint16_t)slot;
    }
    l->dirty[slot] = HOME_DIRTY;
    _PyJitRef hv = l->home[slot];
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (hv < sp.n && sp.ins[hv].rep == _PyJIT_REP_WORD &&
        sp.ins[hv].own == _PyJIT_OWN_OWNED)
    {
        l->had_dirty_owner = 1;
    }
}

int
_PyTraceState_LevelWritten(compiler *c, int lev, int slot)
{
    return c->fs->lv[lev].ever_written[slot] != 0;
}

int
_PyTraceState_RootWritten(compiler *c, int slot)
{
    return _PyTraceState_LevelWritten(c, 0, slot);
}

int
_PyTraceState_RootFlushedNonZero(compiler *c, int slot)
{
    return c->fs->lv[0].flushed_nonzero[slot] != 0;
}

void
_PyTraceState_InitMemZero(compiler *c, int slot)
{
    level *l = &c->fs->lv[0];
    l->mem_state[slot] = MEM_ZERO;
    l->mem_val[slot] = _PyJIT_NO_REF;
}

void
_PyTraceState_InvalidateMemSlot(compiler *c, int slot)
{
    level *l = TOP(c);
    if (slot >= 0 && slot < l->nslots) {
        l->mem_state[slot] = MEM_UNKNOWN;
        l->mem_val[slot] = _PyJIT_NO_REF;
    }
}

void
_PyTraceState_InvalidateRootMem(compiler *c, int keep_cleared_zero,
                                const uint8_t *cleared,
                                const uint8_t *flushed_nonzero)
{
    level *l = &c->fs->lv[0];
    for (int slot = 0; slot < l->nslots; slot++) {
        if (keep_cleared_zero && cleared[slot] && !flushed_nonzero[slot] &&
            l->mem_state[slot] == MEM_ZERO)
        {
            continue;
        }
        l->mem_state[slot] = MEM_UNKNOWN;
        l->mem_val[slot] = _PyJIT_NO_REF;
    }
}

int
_PyTraceState_RootMemIsZero(compiler *c, int slot)
{
    return c->fs->lv[0].mem_state[slot] == MEM_ZERO;
}

int
_PyTraceState_Flushes(compiler *c)
{
    return c->fs->nflush;
}

void
_PyTraceState_Peeling(compiler *c, int on)
{
    c->fs->peeling = on;
    c->fs->nenters = 0;
}

int
_PyTraceState_CallEntry(compiler *c)
{
    return c->act.depth > 0 ? c->fs->lv[c->act.depth - 1].call_entry : -1;
}

/* ---- Homes ---- */

/* Write home slot.  The home map holds a value of any rep (jit.md 4.6): a
 * word that a box made is held as the unboxed value it boxes, which a
 * snapshot restores by its rep's action and a read boxes again */
void
_PyTraceState_SetHome(compiler *c, int slot, _PyJitRef r)
{
    _PyJitRef u = _PyJitIR_Unboxed(c->ir, r);
    if (u != _PyJIT_NO_REF) {
        r = u;
    }
    level *l = TOP(c);
    l->home[slot] = r;
    l->ever_written[slot] = 1;
    if (c->w.nwrote < MAX_PENDING) {
        c->w.wrote[c->w.nwrote++] = (uint16_t)slot;
    }
    if ((l->mem_state[slot] == MEM_ZERO && is_const_zero_word(c, r)) ||
        (l->mem_state[slot] == MEM_VAL && same_dse_val(c, r, l->mem_val[slot])))
    {
        dirty_remove(l, slot);
        return;
    }
    if (l->dirty[slot] == HOME_UNTOUCHED) {
        l->dirty_list[l->ndirty++] = (uint16_t)slot;
    }
    l->dirty[slot] = HOME_DIRTY;
    _PyJitRef hv = l->home[slot];
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (hv < sp.n && sp.ins[hv].rep == _PyJIT_REP_WORD &&
        sp.ins[hv].own == _PyJIT_OWN_OWNED)
    {
        l->had_dirty_owner = 1;
    }
}

/* Load slot's value from level lev's frame and guard the kind of its logged
 * tag.  owned: the trace takes the slot's count (a home the trace writes). */
_PyJitRef
_PyTraceState_LoadHomeOf(compiler *c, int lev, int slot, int tag, int owned, uint32_t word)
{
    /* A virtual frame's slot that the image fills from the function (a free
     * variable) is read from the frame: it materializes */
    if (is_vframe(c->fs->lv[lev].frame) && _PyTraceVFrame_Materialize(c) < 0) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef frame = c->fs->lv[lev].frame;
    _PyJitRef r = emit_node(c, _PyJitB_frame_LoadSlot(frame, _PyJIT_NO_REF, slot),
                              _PyJIT_REP_WORD,
                              owned ? _PyJIT_OWN_OWNED : _PyJIT_OWN_BORROWED,
                              owned ? _PyJIT_NO_REF : frame, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return _PyJIT_NO_REF;
    }
    /* A side trace guards its homes too: its parent's facts at the exit
     * (the log's entry facts) do not hold at its start, since the exit
     * drains finalizers, which may rebind a home, after it writes them */
    int kind = tag_kind(tag);
    if (c->act.depth > 0 && c->w.effect) {
        /* A callee's slot read after the word's effects: a guard there
         * would resume before them */
        kind = _PyJIT_KIND_ANY;
    }
    if (_PyTraceExpand_KindGuard(c, r, kind, word) < 0) {
        return _PyJIT_NO_REF;
    }
    /* No snapshot holds the value before its guard: the guard's facts hold
     * wherever the value is used, so an inline value owns no count */
    if (kind != _PyJIT_KIND_ANY) {
        if (kind != _PyJIT_KIND_OBJECT) {
            _PyJitIR_SetInsOwn(c->ir, r, _PyJIT_OWN_UNCOUNTED, _PyJIT_NO_REF);
        }
    }
    return r;
}

_PyJitRef
_PyTraceState_LoadHome(compiler *c, int slot, int tag, int owned, uint32_t word)
{
    return _PyTraceState_LoadHomeOf(c, c->act.depth, slot, tag, owned, word);
}

/* The slots a binder (push_plan, push_init) fills: the parameters, in order
 * (positional, keyword-only, *args, **kwargs).  Every other slot of the
 * frame it pushes is NULL, as in a frame that frame.Allocate places */
static int
bound_slots(PyCodeObject *code)
{
    return code->co_argcount + code->co_kwonlyargcount +
           ((code->co_flags & CO_VARARGS) != 0) + ((code->co_flags & CO_VARKEYWORDS) != 0);
}

/* The value of home slot.  tag: the tag class its read logged, or 0.  A
 * root slot the trace has not touched is the walk's (walk_rules.root_read):
 * the entry loaded it, or the carry analysis loads it */
_PyJitRef
_PyTraceState_ReadSlot(compiler *c, int slot, int tag)
{
    level *l = TOP(c);
    if (slot >= l->nslots) {
        (void)refuse(c, "slot %d is not a slot of the frame", slot);
        return _PyJIT_NO_REF;
    }
    if (l->home[slot] == _PyJIT_NO_REF && !l->preexisting) {
        /* A callee's slot that the trace has not written or pushed: a
         * constant that frame_exec_init copied from the code's image (an
         * inline scalar or an immortal object), a free variable it copied
         * or an argument a binder placed, read from the frame and borrowed
         * from it, or NULL: the arena's slots are NULL when frame.Allocate
         * places a frame */
        const _PyCodeExec *exec = l->code->_co_exec;
        if (slot >= exec->const_first && slot < exec->const_first + exec->nconst) {
            PyValueBorrow v = exec->const_image[slot - exec->const_first];
            l->home[slot] = emit_node(c, _PyJitB_core_Const((int64_t)v.bits),
                                      _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                      _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        }
        else if ((l->bound && slot < bound_slots(l->code)) ||
                 (slot < l->code->co_nlocalsplus &&
                  (_PyLocals_GetKind(l->code->co_localspluskinds, slot) & CO_FAST_FREE))) {
            l->home[slot] = _PyTraceState_LoadHome(c, slot, tag, 0, c->w.entry->word);
        }
        else {
            l->home[slot] = konst(c, _PyJIT_REP_WORD, 0);
        }
        return word_of(c, l->home[slot]);
    }
    if (l->home[slot] == _PyJIT_NO_REF) {
        if (c->act.depth > 0) {
            /* A pre-existing inlined frame's constant slot is immutable */
            const _PyCodeExec *exec = l->code->_co_exec;
            if (slot >= exec->const_first && slot < exec->const_first + exec->nconst) {
                PyValueBorrow v = exec->const_image[slot - exec->const_first];
                l->home[slot] = emit_node(c, _PyJitB_core_Const((int64_t)v.bits),
                                          _PyJIT_REP_WORD, _PyJIT_OWN_UNCOUNTED,
                                          _PyJIT_NO_REF, _PyJIT_NO_SNAP);
                return word_of(c, l->home[slot]);
            }
        }
        _PyJitRef r = c->rules->entry_read(c, c->act.depth, slot, tag);
        if (r == _PyJIT_NO_REF) {
            return _PyJIT_NO_REF;
        }
        l->home[slot] = r;
    }
    return word_of(c, l->home[slot]);
}

/* ---- Snapshots ---- */

/* Whether a flush of kind window (_PyTraceFlushKind) stores the dirty home
 * of frame d's slot, as _PyJitIR_FlushStores() decides from its snapshot */
static int
flush_stores(compiler *c, int window, int d, int slot)
{
    switch (window) {
        case _PyTRACE_FLUSH_ALL:
            return 1;
        case _PyTRACE_FLUSH_FRAME:
            return d == c->act.depth;
    }
    return d == c->act.depth && _PyJitIR_InCallWindow(&c->act.words[c->w.entry->word], slot);
}

/* A snapshot of the frames as the trace has them: every home that the
 * trace has written, with its value (a committed one marked so), and, with
 * releases, the owners to close after them */
uint16_t
_PyTraceState_SnapshotOf(compiler *c, _PyJitSnapKind kind, uint32_t word, int releases)
{
    if (kind == _PyJIT_SNAP_AT && c->w.returned && c->w.published &&
        c->w.return_delivered) {
        /* A point after a return that delivered into a completing call's
         * discard slot: the caller's word has not completed, so the exit
         * runs the completion on the delivered result, not the word after
         * the call */
        const _PyTraceLFrame *lf = _PyTraceState_ReturnedLFrame(c);
        if (lf->complete) {
            kind = _PyJIT_SNAP_COMPLETE;
            word = lf->call_word;
        }
    }
    if (c->w.completing && kind == _PyJIT_SNAP_BEFORE) {
        /* A guard of a completion, before it moved the callee's result: the
         * interpreter runs the completion on the result, which waits in the
         * discard slot again for the exit to write.  The result is no
         * pending owner meanwhile */
        _PyJitRef v = c->w.complete_value;
        /* A constant is no owner and is always at hand */
        int held = uncounted(c, v);
        for (int i = 0; i < c->w.npending; i++) {
            held |= c->w.pending[i] == v;
        }
        if (!held) {
            (void)refuse(c, "a guard of a completion after its result moved");
            return _PyJIT_NO_SNAP;
        }
        pending_remove(c, v);
        _PyTraceState_SetHome(c, c->w.complete_slot, v);
        uint16_t snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_COMPLETE, word, releases);
        _PyTraceState_SetHome(c, c->w.complete_slot, konst(c, _PyJIT_REP_WORD, 0));
        pending_add(c, v);
        return snap;
    }
    _PyJitHome homes[256];
    _PyJitSnapFrame frames[MAX_LEVELS];
    int nhomes = 0;
    for (int d = 0; d <= c->act.depth; d++) {
        const level *l = &c->fs->lv[d];
        /* A caller waits at its callee's call word; a virtual level has no
         * pointer, and its function is a home */
        frames[d] = (_PyJitSnapFrame){
            l->virt ? _PyJIT_NO_REF : l->frame, l->lframe,
            d < c->act.depth
                ? _PyJitIR_LFrameAt(c->ir, c->fs->lv[d + 1].lframe)->call_word
                : word};
        if (nhomes + l->ndirty + 1 > (int)Py_ARRAY_LENGTH(homes)) {
            (void)refuse(c, "more than %d dirty homes", (int)Py_ARRAY_LENGTH(homes));
            return _PyJIT_NO_SNAP;
        }
        if (l->virt) {
            homes[nhomes++] = (_PyJitHome){_PyTRACE_SLOT_FUNC, (uint8_t)d,
                                             _PyJitIR_RestoreOf(c->ir, l->func), l->func};
        }
        for (int i = 0; i < l->ndirty; i++) {
            int slot = l->dirty_list[i];
            uint8_t restore = l->dirty[slot] == HOME_COMMITTED
                              ? _PyJIT_RESTORE_KEEP
                              : _PyJitIR_RestoreOf(c->ir, l->home[slot]);
            homes[nhomes++] = (_PyJitHome){(uint16_t)slot, (uint8_t)d, restore,
                                             l->home[slot]};
        }
    }
    return _PyJitIR_Snapshot(c->ir, kind, word, 0, frames, (uint32_t)(c->act.depth + 1),
                               homes, (uint32_t)nhomes, c->w.pending,
                               releases ? (uint32_t)c->w.npending : 0);
}

uint16_t
_PyTraceState_Snapshot(compiler *c, _PyJitSnapKind kind, uint32_t word)
{
    return _PyTraceState_SnapshotOf(c, kind, word, 1);
}

/* ---- Calls: materialization by re-entry class ---- */

/* What a call may do to the trace's state is its op's re-entry class
   (_PyJitOpInfo.reentry, which the generator writes from the declared
   effects; pyjit/design/externs-and-call-backend.md 5.2).  The compiler
   materializes by the class alone: _PyTraceState_BeforeCall() before the
   call, and the template walker's after_call() after it on the edge the
   trace follows.
   - NONE: nothing.  The facts its declared writes name die where the
     analyses meet the call; no home is stored and nothing is polled.
   - FRAME: it reads the call's operands through the word's address (its
     Args), so the dirty homes of that window, the callable's and the
     operands' slots of the innermost frame, are stored first by a window
     trace.Flush, and no other home.  Nothing follows.
   - DRAINS: its deallocations run C only and queue the finalizers: nothing
     before it, and the finalizer queue's test after it, through the word's
     continuation, whose exit drains.  An inlined frame's retirement
     (retire_level) declares releases(nodrain): its arm tests the queue
     after the deliver, which the trace compiles as any guard, so no
     snapshot sits inside the return.
   - PYTHON: trace.Flush stores the dirty homes of every frame and the
     innermost frame's instr_ptr, and the homes it stored are committed
     from then on.  After it, the finalizer queue is tested (the interpreter
     drains where the row returns, ROP_LEAF_DRAIN; a trace's exit drains
     after it writes the homes), and a guard per frame that the frame is
     not disturbed (a write through f_locals while it ran).  The edges such
     a row does not follow, and those guards, leave through continuation
     snapshots: the exit runs the rest of the word's template concretely
     (_PyTrace_EvalContinuation()).
   No poll follows a call: the trace polls at its backedge and at an
   inlined callee's start (trace.PollGuard). */

/* trace.Flush: the dirty homes of every frame of the stack are stored, and
 * the innermost frame's instr_ptr (a caller's is its call word, which the
 * enter stored); they are committed from then on.  A window or frame
 * flush's snapshot is the same, but it stores only the dirty homes that
 * flush_stores names, the others staying dirty, and it is not emitted when
 * none of them is dirty. */
static int
flush(compiler *c, int window)
{
    if (is_vframe(c->act.frame)) {
        /* The escape before the row materialized the levels
         * (_PyTraceVFrame_Escape) */
        return refuse(c, "a flush into a virtual frame");
    }
    int stores = 0;
    for (int d = 0; d <= c->act.depth; d++) {
        level *l = &c->fs->lv[d];
        for (int i = 0; i < l->ndirty; ) {
            int slot = l->dirty_list[i];
            /* The slot is to hold the word: the flush stores the box,
             * and the committed home is that word */
            if (l->dirty[slot] == HOME_DIRTY && flush_stores(c, window, d, slot)) {
                l->home[slot] = word_of(c, l->home[slot]);
                if (failed(c)) {
                    return -1;
                }
                if (_PyJitIR_Span(c->ir).ins[l->home[slot]].rep != _PyJIT_REP_WORD) {
                    return refuse(c, "a flush of slot %d of frame %d, whose value is not "
                                  "a word", slot, d);
                }
                _PyJitRef w = l->home[slot];
                if ((l->mem_state[slot] == MEM_ZERO && is_const_zero_word(c, w)) ||
                    (l->mem_state[slot] == MEM_VAL && same_dse_val(c, w, l->mem_val[slot])))
                {
                    dirty_remove(l, slot);
                    continue;
                }
                if (!is_const_zero_word(c, w)) {
                    l->flushed_nonzero[slot] = 1;
                }
                stores++;
            }
            i++;
        }
    }
    int need_retire_sync = (window == _PyTRACE_FLUSH_FRAME &&
                            TOP(c)->had_dirty_owner);
    if (window != _PyTRACE_FLUSH_ALL && stores == 0 && !need_retire_sync) {
        return 0;
    }
    uint16_t snap = _PyTraceState_SnapshotOf(c, _PyJIT_SNAP_BEFORE, c->w.entry->word, 1);
    if (failed(c)) {
        return -1;
    }
    emit_node(c, _PyJitB_trace_Flush(window), _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, snap);
    c->fs->nflush++;
    for (int d = 0; d <= c->act.depth; d++) {
        level *l = &c->fs->lv[d];
        if (window == _PyTRACE_FLUSH_ALL ||
            (window == _PyTRACE_FLUSH_FRAME && d == c->act.depth))
        {
            l->had_dirty_owner = 0;
        }
        for (int i = 0; i < l->ndirty; i++) {
            int slot = l->dirty_list[i];
            if (l->dirty[slot] == HOME_DIRTY && flush_stores(c, window, d, slot)) {
                if (d == c->act.depth && c->w.completing &&
                    slot == c->w.complete_slot)
                {
                    /* Handled unconditionally below (even if SetHome(slot, 0)
                     * removed complete_slot from dirty_list under MEM_ZERO). */
                    continue;
                }
                l->dirty[slot] = HOME_COMMITTED;
                _PyJitRef w = l->home[slot];
                if (is_const_zero_word(c, w)) {
                    l->mem_state[slot] = MEM_ZERO;
                    l->mem_val[slot] = _PyJIT_NO_REF;
                }
                else if (is_dse_safe_val(c, w)) {
                    l->mem_state[slot] = MEM_VAL;
                    l->mem_val[slot] = w;
                }
                else {
                    l->mem_state[slot] = MEM_UNKNOWN;
                    l->mem_val[slot] = _PyJIT_NO_REF;
                }
            }
        }
    }
    if (c->w.completing &&
        flush_stores(c, window, c->act.depth, c->w.complete_slot))
    {
        /* _PyTraceState_SnapshotOf(_PyJIT_SNAP_BEFORE) temporarily placed
         * complete_value into complete_slot for the completion snapshot, so
         * trace.Flush wrote complete_value (not 0) into frame->slots[slot]
         * even if SetHome(slot, 0) dropped complete_slot from dirty_list
         * while mem_state == MEM_ZERO.  Keep it HOME_DIRTY with its logical
         * value 0 and MEM_UNKNOWN so the next flush, frame retirement, or
         * exit clears it back to PyValue_NULL. */
        level *top = TOP(c);
        int cs = c->w.complete_slot;
        top->flushed_nonzero[cs] = 1;
        top->mem_state[cs] = MEM_UNKNOWN;
        top->mem_val[cs] = _PyJIT_NO_REF;
        if (top->dirty[cs] == HOME_UNTOUCHED) {
            top->dirty_list[top->ndirty++] = (uint16_t)cs;
        }
        top->dirty[cs] = HOME_DIRTY;
    }
    return failed(c) ? -1 : 0;
}

/* What op's class needs before the call */
int
_PyTraceState_BeforeCall(compiler *c, int op, _PyJitRef *args, int n)
{
    if (_PyTraceVFrame_Escape(c, op, args, n) < 0) {
        return -1;
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[op];
    if (c->w.returned && !_PyJitOp_IsPureNoReentry(info)) {
        /* After an inlined return the snapshots resume the caller at the
         * word after its call, which a flush before this word cannot name */
        return refuse(c, "%s after an inlined return", info->name);
    }
    if (_PyJitOp_ReadsFrameWindow(info)) {
        return flush(c, _PyTRACE_FLUSH_WINDOW);
    }
    if (_PyJitOp_EntersPythonDirectly(info)) {
        return flush(c, _PyTRACE_FLUSH_ALL);
    }
    return 0;
}

/* A write through f_locals reaches a waiting caller as the innermost frame:
 * one guard per frame of the stack.  A monitoring walk may move a caller's
 * return head. */
int
_PyTraceState_AfterPython(compiler *c, uint16_t snap)
{
    for (int lev = c->act.depth; lev >= 0; lev--) {
        level *lv = &c->fs->lv[lev];
        if (lev < c->act.depth) {
            lv->python = 1;
        }
        /* Conservatively invalidate frame-memory knowledge for locals that
         * reentrant Python could observe or modify via f_locals. */
        int nloc = lv->code->co_nlocalsplus;
        if (nloc > lv->nslots) {
            nloc = lv->nslots;
        }
        for (int s = 0; s < nloc; s++) {
            lv->mem_state[s] = MEM_UNKNOWN;
            lv->mem_val[s] = _PyJIT_NO_REF;
            lv->flushed_nonzero[s] = 1;
        }
        _PyJitRef d = emit_node(c, _PyJitB_frame_LoadHdr(c->fs->lv[lev].frame,
                                                             _PyJIT_NO_REF,
                                                             _PyJIT_FIELD_Frame_flags, 0),
                                  _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        uint8_t drep = _PyJitIR_Span(c->ir).ins[d].rep;
        _PyJitRef mask = konst(c, drep, _PyFRAME_F_DISTURBED);
        _PyJitRef bit = emit_node(c, _PyJitB_arith_And(d, mask), _PyJIT_REP_NONE, 0,
                                  _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        _PyJitRef zero = konst(c, drep, 0);
        _PyJitRef test = emit_node(c, _PyJitB_arith_Eq(bit, zero), _PyJIT_REP_NONE, 0,
                                     _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
        emit_guard(c, test, snap);
    }
    return failed(c) ? -1 : 0;
}

/* ---- Inlined calls (jit.md 6.6) ---- */

/* A call word whose callee the log entered compiles from its template: the
   push allocates the callee's frame (frame.Allocate) and fills it, or a
   binder row returns the frame it bound; then frame.EnterLinks
   (lib/thread.rop, which the generator expands before every enter) links it
   under the caller and takes its unit of the budget, whose guard is before
   the call word.  The links are eager, so every frame of the trace's stack
   is a real frame at every instruction.  frame.Enter (EXIT_ENTER) is
   bookkeeping only (_PyTraceState_EnterCallee): the caller's pc, as the
   publish rule stores it, and a level for the callee, whose homes start as
   the push left them: the arguments are dirty homes (the push's slot
   writes are home writes, which a flush or an exit stores), the others
   NULL or the constants frame_exec_init copied.  The return word
   (Return.Empty) compiles from its template too: frame.Unobserved is a
   guard before the word; frame.Depart's loads and stores are emitted as
   written, with the caller the level below; the row that retires the frame
   runs after a flush, which puts the callee's homes in its slots, and the
   level pops there; the deliver's store to the caller's return slot is a
   home write of the caller; its return head is the word after the call,
   which a guard before the return word checks if a row that ran Python may
   have moved it.  These rules name ops by their declared properties
   (dead_frame, new_frame) and fields, never a particular row. */

/* A field of a call's feedback entry (Callee.*): read when the trace
 * compiles, as feedback is (the version guard holds it to the callee) */
static int
callee_field(int field)
{
    return field == _PyJIT_FIELD_Callee_nslots || field == _PyJIT_FIELD_Callee_operands ||
           field == _PyJIT_FIELD_Callee_first ||
           field == _PyJIT_FIELD_Callee_self_present;
}

/* A slot of the frame the word's push allocated, filled with value.  Until
 * the enter makes the slot a home of the callee's level, the value's owner
 * stays pending: a snapshot between the two (the window flush that
 * own.ReleaseCallable asks for) lists it, as every snapshot lists the
 * owners the trace holds. */
void
_PyTraceState_PushArg(compiler *c, _PyJitRef frame, int64_t slot, _PyJitRef value)
{
    if (frame != c->fs->push_frame) {
        return;
    }
    if (c->fs->npush == MAX_PENDING || slot < 0 || slot > UINT16_MAX) {
        (void)refuse(c, "a push of more than %d slots", MAX_PENDING);
        return;
    }
    pending_add(c, value);
    c->fs->push_slot[c->fs->npush] = (uint16_t)slot;
    c->fs->push_value[c->fs->npush++] = value;
}

/* The frame the word's push allocated or a binder bound, or _PyJIT_NO_REF */
_PyJitRef
_PyTraceState_PushFrame(compiler *c)
{
    return c->fs->push_frame;
}

/* A word's start: no push in progress */
void
_PyTraceState_ClearPush(compiler *c)
{
    c->fs->push_frame = _PyJIT_NO_REF;
    c->fs->npush = 0;
    c->fs->push_virtual = 0;
    c->fs->push_func = _PyJIT_NO_REF;
}

/* frame.Allocate of an inlined call's push: the callee's level is virtual,
 * and the marker stands for its frame */
_PyJitRef
_PyTraceState_VirtualPush(compiler *c)
{
    struct frame_state *fs = c->fs;
    fs->push_frame = VFRAME(c->act.depth + 1);
    fs->push_bound = 0;
    fs->push_virtual = 1;
    fs->push_func = _PyJIT_NO_REF;
    fs->npush = 0;
    c->w.effect = 1;
    return fs->push_frame;
}

/* The function that the virtual push's header takes (Frame.funcobj): an
 * owner the level holds from the enter on, and pending until then, as the
 * arguments are (_PyTraceState_PushArg) */
int
_PyTraceState_PushFunction(compiler *c, _PyJitRef func)
{
    if (!c->fs->push_virtual || c->fs->push_func != _PyJIT_NO_REF) {
        return refuse(c, "a function of a frame that is not a virtual push");
    }
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (sp.ins[func].rep != _PyJIT_REP_WORD ||
        (sp.ins[func].own != _PyJIT_OWN_OWNED && !uncounted(c, func))) {
        return refuse(c, "a virtual frame's function that the trace does not own");
    }
    pending_add(c, func);
    c->fs->push_func = func;
    return 0;
}

int
_PyTraceState_Virtual(compiler *c, int d)
{
    return c->fs->lv[d].virt;
}

_PyJitRef
_PyTraceState_LevelFrame(compiler *c, int d)
{
    return c->fs->lv[d].frame;
}

/* The innermost materialized (non-virtual) frame ref; level 0 is always real.
 * Used as a borrow keeper so a virtual-frame sentinel never enters TraceIR. */
_PyJitRef
_PyTraceState_RealFrame(compiler *c)
{
    int d = c->act.depth;
    while (d > 0 && c->fs->lv[d].virt) {
        d--;
    }
    return c->fs->lv[d].frame;
}

PyCodeObject *
_PyTraceState_LevelCode(compiler *c, int d)
{
    return c->fs->lv[d].code;
}

_PyJitRef
_PyTraceState_LevelFunction(compiler *c, int d)
{
    return c->fs->lv[d].func;
}

/* Level d's frame in memory (frame.Materialize), its caller's, which is
 * real, linked to it: the caller waits at its call word, its result goes to
 * the return slot and it goes on at the word after the call, or at the
 * completion word.  The frame is not the thread's: the placement makes the
 * innermost frame current.  The function's owner goes to the frame; the
 * dirty homes stay the level's, which flushes and exits store. */
int
_PyTraceState_MaterializeLevel(compiler *c, int d)
{
    level *l = &c->fs->lv[d];
    const level *caller = &c->fs->lv[d - 1];
    assert(l->virt && !caller->virt);
    const _PyTraceLFrame *lf = _PyJitIR_LFrameAt(c->ir, l->lframe);
    _PyJitRef code = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)l->code);
    _PyJitRef f = emit_node(c, _PyJitB_frame_Materialize(c->thread, caller->frame, l->func,
                                                             code),
                              _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                              _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    const _PyInstr *call = &caller->words[lf->call_word];
    const _PyInstr *head = lf->complete ? IR_COMPLETE_HEAD
                                        : &caller->words[lf->ret_word];
    emit_node(c, _PyJitB_frame_WriteHdr(caller->frame, _PyJIT_NO_REF,
                                          konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)call),
                                          _PyJIT_FIELD_Frame_instr_ptr, 0),
              _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    emit_node(c, _PyJitB_frame_WriteHdr(caller->frame, _PyJIT_NO_REF,
                                          konst(c, _PyJIT_REP_I64, lf->return_slot),
                                          _PyJIT_FIELD_Frame_return_slot, 0),
              _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    emit_node(c, _PyJitB_frame_WriteHdr(caller->frame, _PyJIT_NO_REF,
                                          konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)head),
                                          _PyJIT_FIELD_Frame_return_pc, 0),
              _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    _PyTraceOptStats *opt = _PyJitIR_Opt(c->ir);
    if (opt != NULL) {
        opt->materialized++;
    }
    _PyJitRef marker = l->frame;
    l->frame = f;
    l->virt = 0;
    l->func = _PyJIT_NO_REF;
    if (c->fs->push_frame == marker) {
        c->fs->push_frame = f;
    }
    /* The template's values that stand for the frame */
    for (int i = 0; i < _PyJIT_TPL_MAX_VALUES; i++) {
        if (c->w.val[i] == marker) {
            c->w.val[i] = f;
        }
    }
    sync_act(c);
    return 0;
}

/* A binder's frame (push_plan): the arguments it bound are in the frame's
 * slots, which the callee's reads load */
void
_PyTraceState_Bound(compiler *c, _PyJitRef frame)
{
    c->fs->push_frame = frame;
    c->fs->push_bound = 1;
    c->fs->npush = 0;
}

/* The depth guard of the call word (_PyTraceReduce_PrepareWord) */
void
_PyTraceState_Budget(compiler *c, _PyJitRef left)
{
    c->fs->recursion_left = left;
}

/* The return of a virtual level: its owners, the homes it owns and its
 * function, close as the retiring row would close them in its frame, once
 * the deliver put the result in the caller's home (the trace has no
 * snapshot of the callee after its retirement), and the level pops.  No
 * flush, no frame, no unlink: the level never was the thread's frame. */
static int
retire_virtual(compiler *c)
{
    level *l = TOP(c);
    struct frame_state *fs = c->fs;
    fs->nretired = 0;
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    for (int s = l->nslots; s-- > 0; ) {
        if (l->dirty[s] != HOME_DIRTY) {
            continue;
        }
        _PyJitRef v = l->home[s];
        if (v == _PyJIT_NO_REF || sp.ins[v].rep != _PyJIT_REP_WORD ||
            sp.ins[v].own != _PyJIT_OWN_OWNED || uncounted(c, v)) {
            continue;
        }
        if (fs->nretired == MAX_PENDING) {
            return refuse(c, "a virtual frame of more than %d owners", MAX_PENDING);
        }
        fs->retired[fs->nretired++] = v;
        pending_add(c, v);
    }
    if (l->func != _PyJIT_NO_REF && sp.ins[l->func].rep == _PyJIT_REP_WORD &&
        sp.ins[l->func].own == _PyJIT_OWN_OWNED && !uncounted(c, l->func))
    {
        if (fs->nretired == MAX_PENDING) {
            return refuse(c, "a virtual frame of more than %d owners", MAX_PENDING);
        }
        fs->retired[fs->nretired++] = l->func;
        pending_add(c, l->func);
    }
    c->act.depth--;
    sync_act(c);
    if (_PyJitIR_LocTab(c->ir) != NULL) {
        const level *popped = &c->fs->lv[c->act.depth + 1];
        uint16_t cur_tpl = c->loc.cur.tpl;
        uint16_t cur_macro = c->loc.cur.macro;
        _PyJitLoc_Leave(&c->loc, popped->loc_scope);
        c->loc.cur.kind = (uint8_t)JIT_LOC_INLINE_RETURN;
        c->loc.cur.aux = (uint32_t)c->w.k;
        c->loc.cur.tpl = cur_tpl;
        c->loc.cur.macro = cur_macro;
        c->loc.id = JIT_LOC_NONE;
        sync_loc(c);
    }
    c->w.returned = 1;
    c->w.returned_virtual = 1;
    c->w.published = 1;
    c->w.effect = 1;
    return failed(c) ? -1 : 0;
}

static _PyJitRef
unwrap_dup(const _PyJitIR *ir, _PyJitRef r)
{
    JitInsSpan sp = _PyJitIR_Span(ir);
    while (r < sp.n && sp.ins[r].op == _PyJIT_OP_own_Dup) {
        r = _PyJitV_own_Dup_sp(sp, r).value;
    }
    return r;
}

static int
home_held_by_outer_level(compiler *c, _PyJitRef ref)
{
    ref = unwrap_dup(c->ir, ref);
    for (int d = 0; d < c->act.depth; d++) {
        const level *ol = &c->fs->lv[d];
        for (int s = 0; s < ol->nslots; s++) {
            _PyJitRef h = ol->home[s];
            if (h != _PyJIT_NO_REF && unwrap_dup(c->ir, h) == ref) {
                return 1;
            }
        }
    }
    return 0;
}

/* True if `ref` is pinned by an outer frame, constant table entry, or
 * unmodified dict/type slot across `(since, c->ir->nins)`, so closing a
 * duplicate (or an element of an immutable tuple pinned by `ref`) cannot drop
 * its object's refcount to zero. */
static int
ref_pinned_in_caller(compiler *c, _PyJitRef ref, _PyJitRef since)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (ref == _PyJIT_NO_REF || ref >= sp.n) {
        return 0;
    }
    if (home_held_by_outer_level(c, ref)) {
        return 1;
    }
    if (sp.ins[ref].op == _PyJIT_OP_core_Const &&
        (sp.ins[ref].rep == _PyJIT_REP_WORD ||
         sp.ins[ref].rep == _PyJIT_REP_PTR))
    {
        /* A constant object word (e.g. a folded class method or module global
         * function) stays pinned by its owning table/code object as long as no
         * intervening instruction since its root own.Dup was established can
         * run Python, close owners, or mutate heap state.  Start at since+1
         * rather than ref+1 so CSE-hoisted core.Const defs from a peeled
         * iteration do not falsely alias earlier iteration closes/polls. */
        int safe = 1;
        for (uint32_t j = since + 1; j < sp.n; j++) {
            const _PyJitIns *ji = &sp.ins[j];
            const _PyJitOpInfo *jinfo = &_PyJit_Ops[ji->op];
            _PyJitMemAccess jma;
            if ((ji->op != _PyJIT_OP_own_DrainFence &&
                 _PyJitOp_MayRunPython(jinfo)) ||
                (jinfo->effects & (_PyJIT_EFFECT_runs_python |
                                   _PyJIT_EFFECT_writes)) != 0 ||
                ji->op == _PyJIT_OP_own_Close ||
                (_PyJitIR_MemAccess(c->ir, (_PyJitRef)j, &jma) &&
                 jma.role >= _PyJIT_MEM_STORE))
            {
                safe = 0;
                break;
            }
        }
        if (safe) {
            return 1;
        }
    }
    _PyJitRef load_ref = ref;
    if (load_ref < sp.n &&
        (sp.ins[load_ref].op == _PyJIT_OP_val_FromObject ||
         sp.ins[load_ref].op == _PyJIT_OP_val_AsObject))
    {
        load_ref = _PyJitSpan_Operands(sp, &sp.ins[load_ref])[0];
    }
    if (load_ref < sp.n && sp.ins[load_ref].op == _PyJIT_OP_obj_LoadField) {
        uint16_t field = sp.ins[load_ref].field;
        if (field == _PyJIT_FIELD_UnicodeEntry_value ||
            field == _PyJIT_FIELD_DictKeyEntry_value ||
            field == _PyJIT_FIELD_HeapType_getitem ||
            field == _PyJIT_FIELD_HeapType_init)
        {
            _PyJitMemAccess ma;
            if (_PyJitIR_MemAccess(c->ir, load_ref, &ma) &&
                _PyTraceWrites_MemBetween(&c->em->writes, &ma, load_ref, load_ref,
                                          sp.n, UINT32_MAX, NULL) == UINT32_MAX)
            {
                return 1;
            }
        }
    }
    return 0;
}

/* True if closing owned ref v when retiring virtual level TOP(c) cannot
 * drop its object's refcount to zero because an outer frame still holds an
 * independent reference to the same object (or to an immutable tuple keeping
 * a borrowed element load alive). */
static int
owner_kept_alive_by_caller(compiler *c, _PyJitRef v)
{
    JitInsSpan sp = _PyJitIR_Span(c->ir);
    if (v >= sp.n || sp.ins[v].op != _PyJIT_OP_own_Dup) {
        return 0;
    }
    _PyJitRef root_dup = v;
    _PyJitRef src = _PyJitV_own_Dup_sp(sp, v).value;
    while (src < sp.n && sp.ins[src].op == _PyJIT_OP_own_Dup) {
        root_dup = src;
        src = _PyJitV_own_Dup_sp(sp, src).value;
    }
    if (ref_pinned_in_caller(c, src, root_dup)) {
        return 1;
    }
    if (src < sp.n && sp.ins[src].op == _PyJIT_OP_obj_LoadField &&
        sp.ins[src].field == _PyJIT_FIELD_Tuple_items)
    {
        _PyJitRef keeper = sp.ins[src].keeper;
        if (keeper != _PyJIT_NO_REF &&
            ref_pinned_in_caller(c, unwrap_dup(c->ir, keeper), root_dup))
        {
            return 1;
        }
        _PyJitRef base = _PyJitSpan_Operands(sp, &sp.ins[src])[0];
        if (base < sp.n && sp.ins[base].op == _PyJIT_OP_val_AsObject) {
            _PyJitRef tw = unwrap_dup(c->ir, _PyJitV_val_AsObject_sp(sp, base).v);
            if (ref_pinned_in_caller(c, tw, root_dup)) {
                return 1;
            }
        }
    }
    return 0;
}

static int
emit_eval_switch_guard(compiler *c, uint16_t snap)
{
    _PyJitRef brk = emit_node(
        c, _PyJitB_thread_Load(c->thread, _PyJIT_NO_REF,
                               _PyJIT_FIELD_Thread_eval_breaker, -1),
        _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    uint8_t brk_rep = _PyJitIR_Span(c->ir).ins[brk].rep;
    _PyJitRef sw_mask = konst(c, brk_rep, _PY_EVAL_LOOP_SWITCH_BIT);
    _PyJitRef sw_bit = emit_node(c, _PyJitB_arith_And(brk, sw_mask),
                                 brk_rep, _PyJIT_OWN_NONE,
                                 _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef sw_zero = konst(c, brk_rep, 0);
    _PyJitRef sw_ok = emit_node(c, _PyJitB_arith_Eq(sw_bit, sw_zero),
                                _PyJIT_REP_NONE, 0, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c)) {
        return -1;
    }
    emit_guard(c, sw_ok, snap);
    return failed(c) ? -1 : 0;
}

/* A row that retires a frame (its dead_frame operand): the innermost
 * inlined level's.  The callee's homes go to its slots, where the row
 * closes them, then it pops the frame and the level */
static int
retire_level(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, int n)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[op->op];
    if (c->act.depth == 0 || args[info->dead_frame - 1] != c->act.frame) {
        return refuse(c, "a return from a frame the trace did not push");
    }
    int drains = _PyJitOp_MayRunPython(info) && !_PyJitOp_EntersPythonDirectly(info);
    if (!_PyJitOp_IsPureNoReentry(info) && !drains) {
        return refuse(c, "a retirement that runs Python");
    }
    if (c->w.npending > 1) {
        return refuse(c, "%d owners held at an inlined frame's retirement", c->w.npending);
    }
    if (TOP(c)->virt) {
        const level *l = TOP(c);
        const _PyTraceLFrame *lf = _PyJitIR_LFrameAt(c->ir, l->lframe);
        const _PyTraceLFrame *caller_lf = _PyJitIR_LFrameAt(c->ir, lf->caller);
        int observable = lf->complete || lf->return_slot < caller_lf->nlocals;
        int has_dying_local = 0;
        if (observable) {
            JitInsSpan sp = _PyJitIR_Span(c->ir);
            for (int i = 0; i <= l->ndirty; i++) {
                _PyJitRef v = i < l->ndirty ? l->home[l->dirty_list[i]] : l->func;
                if (v != _PyJIT_NO_REF && sp.ins[v].rep == _PyJIT_REP_WORD &&
                    sp.ins[v].own == _PyJIT_OWN_OWNED && !uncounted(c, v) &&
                    !owner_kept_alive_by_caller(c, v))
                {
                    has_dying_local = 1;
                    break;
                }
            }
        }
        if (!observable || !has_dying_local) {
            return retire_virtual(c);
        }
        /* An observable caller return slot with counted callee locals must
         * close callee locals and drain finalizers before frame.Deliver writes
         * the caller's slot; materialize the virtual callee so own.RetireFixed
         * runs before Return.Empty's pre-deliver FinalizersPending check. */
        if (_PyTraceVFrame_MaterializeDeparted(c) < 0) {
            return -1;
        }
        args[info->dead_frame - 1] = c->act.frame;
    }
    if (drains) {
        if (_PyTraceVFrame_Escape(c, op->op, args, n) < 0) {
            return -1;
        }
        if (flush(c, _PyTRACE_FLUSH_ALL) < 0) {
            return -1;
        }
    }
    else {
        /* The row closes the frame's slots, which hold its homes after a frame
         * flush; the callers' homes stay dirty */
        if (flush(c, _PyTRACE_FLUSH_FRAME) < 0) {
            return -1;
        }
    }
    emit(c, op->op, _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP,
         0, 0, args, n);
    if (failed(c)) {
        return -1;
    }
    if (TOP(c)->preexisting && c->rules->level_retire != NULL) {
        c->rules->level_retire(c, c->act.depth);
    }
    c->act.depth--;
    sync_act(c);
    if (_PyJitIR_LocTab(c->ir) != NULL) {
        const level *popped = &c->fs->lv[c->act.depth + 1];
        uint16_t cur_tpl = c->loc.cur.tpl;
        uint16_t cur_macro = c->loc.cur.macro;
        _PyJitLoc_Leave(&c->loc, popped->loc_scope);
        c->loc.cur.kind = (uint8_t)JIT_LOC_INLINE_RETURN;
        c->loc.cur.aux = (uint32_t)c->w.k;
        c->loc.cur.tpl = cur_tpl;
        c->loc.cur.macro = cur_macro;
        c->loc.id = JIT_LOC_NONE;
        sync_loc(c);
    }
    /* The caller is the frame now: an exit from here on resumes it at the
     * word after the call, with the result in its home */
    c->w.returned = 1;
    c->w.published = 1;
    c->w.effect = 1;
    if (drains) {
        uint16_t snap = _PyTraceExpand_ContSnapshot(
            c, _PyTRACE_CONT_AT, c->w.cur_block, c->w.cur_op + 1,
            -1, _PyJIT_NO_REF);
        if (failed(c)) {
            return -1;
        }
        if (_PyTraceState_AfterPython(c, snap) < 0 ||
            emit_eval_switch_guard(c, snap) < 0)
        {
            return -1;
        }
    }
    return 0;
}

/* The logical frame of the callee that the word's return retired */
const _PyTraceLFrame *
_PyTraceState_ReturnedLFrame(compiler *c)
{
    return _PyJitIR_LFrameAt(c->ir, c->fs->lv[c->act.depth + 1].lframe);
}

/* The rules for the ops of an inlined call's push and return: 1 with *r
 * set when one applies, 0 when none does, -1 on a refusal */
int
_PyTraceState_FrameRule(compiler *c, const _PyJitTplOp *op, _PyJitRef *args, int n,
                        int64_t imm, _PyJitRef *r)
{
    *r = _PyJIT_NO_REF;
    int v = _PyTraceVFrame_Rule(c, op, args, n, imm, r);
    if (v != 0) {
        return v;
    }
    if (_PyJit_Ops[op->op].dead_frame) {
        return retire_level(c, op, args, n) < 0 ? -1 : 1;
    }
    if (op->op == _PyJIT_OP_frame_Allocate) {
        *r = emit(c, op->op, _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                  _PyJIT_NO_SNAP, 0, 0, args, n);
        c->fs->push_frame = *r;
        c->fs->push_bound = 0;
        c->fs->npush = 0;
        c->w.effect = 1;
        return failed(c) ? -1 : 1;
    }
    if (!_PyJitOp_IsFieldOp(op->op)) {
        return 0;
    }
    int field = op->aux;
    _PyJitRef obj = args[0];
    if (_PyJitOp_IsLoad(op->op) && n == 1 && is_const(c, obj)) {
        uintptr_t ptr = (uintptr_t)const_value(c, obj);
        if (ptr != 0) {
            const _PyJitFieldInfo *f = &_PyJit_Fields[field];
            if (callee_field(field) ||
                (f->is_init && f->shape == _PyJIT_SHAPE_SCALAR &&
                 !f->owned && f->rep != _PyJIT_REP_WORD))
            {
                const char *p = (const char *)ptr + f->offset;
                int64_t val = 0;
                switch (f->size) {
                    case 1: val = f->is_signed ? (int64_t)*(const int8_t *)p
                                               : (int64_t)*(const uint8_t *)p; break;
                    case 2: val = f->is_signed ? (int64_t)*(const int16_t *)p
                                               : (int64_t)*(const uint16_t *)p; break;
                    case 4: val = f->is_signed ? (int64_t)*(const int32_t *)p
                                               : (int64_t)*(const uint32_t *)p; break;
                    case 8: val = *(const int64_t *)p; break;
                    default:
                        return refuse(c, "a constant field of %u bytes", f->size);
                }
                *r = konst(c, op->rep, val);
                return failed(c) ? -1 : 1;
            }
            if (field == _PyJIT_FIELD_Object_type) {
                PyTypeObject *tp = Py_TYPE((PyObject *)ptr);
                if (_PyJitType_HasImmutableClass(tp)) {
                    *r = konst(c, _PyJIT_REP_PTR, (int64_t)(uintptr_t)tp);
                    return failed(c) ? -1 : 1;
                }
            }
        }
    }
    if (op->op == _PyJIT_OP_obj_LoadField && n == 1 &&
        field == _PyJIT_FIELD_Type_basicsize)
    {
        uint32_t tv = _PyJitFacts_TypeVersion(_PyTraceEmit_Facts(c->em), obj, _PyJitIR_NIns(c->ir));
        if (tv != 0) {
            PyTypeObject *known_tp = _PyType_LookupByVersion(tv);
            if (known_tp != NULL && known_tp->tp_basicsize > 0) {
                *r = konst(c, op->rep, (int64_t)known_tp->tp_basicsize);
                return failed(c) ? -1 : 1;
            }
        }
    }
    if (op->op == _PyJIT_OP_frame_LoadHdr && field == _PyJIT_FIELD_Frame_previous &&
        c->act.depth > 0 && obj == c->act.frame) {
        /* An inlined frame's caller is the level below's, which the
         * frame's push linked */
        *r = c->fs->lv[c->act.depth - 1].frame;
        return 1;
    }
    if (c->w.returned && obj == c->act.frame && op->op == _PyJIT_OP_frame_LoadHdr) {
        /* The callee's continuation: its level, above the caller's, is
         * the one the word retired */
        const _PyTraceLFrame *l = _PyJitIR_LFrameAt(c->ir, c->fs->lv[c->act.depth + 1].lframe);
        if (field == _PyJIT_FIELD_Frame_return_slot) {
            *r = konst(c, op->rep, l->return_slot);
            return failed(c) ? -1 : 1;
        }
        if (field == _PyJIT_FIELD_Frame_return_pc) {
            /* The enter stored it; the return word's guard checked it if
             * a row ran Python since.  A completing call's is the static
             * completion word */
            *r = konst(c, _PyJIT_REP_PTR, l->complete
                       ? (int64_t)(uintptr_t)IR_COMPLETE_HEAD
                       : (int64_t)(uintptr_t)&c->act.words[l->ret_word]);
            return failed(c) ? -1 : 1;
        }
    }
    if (c->w.returned && obj == c->act.frame && op->op == _PyJIT_OP_frame_WriteSlot &&
        n == 2) {
        if (c->w.return_delivered) {
            *r = c->w.return_saved_old;
            return 1;
        }
        /* The deliver: a write of the caller's home, whose old value the
         * macro closes */
        int slot = (int)imm;
        _PyJitRef old = _PyTraceState_ReadSlot(c, slot, 0);
        if (failed(c)) {
            return -1;
        }
        if (!uncounted(c, old) && _PyJitIR_Span(c->ir).ins[old].own != _PyJIT_OWN_OWNED) {
            return refuse(c, "a write of a home the trace does not own");
        }
        _PyJitRef v = args[1];
        pending_remove(c, v);
        pending_add(c, old);
        _PyTraceState_SetHome(c, slot, v);
        c->w.return_delivered = 1;
        *r = old;
        /* A virtual callee's owners, which its retirement left to close */
        for (int i = 0; i < c->fs->nretired; i++) {
            if (_PyTraceExpand_CloseOwner(c, c->fs->retired[i]) < 0) {
                return -1;
            }
        }
        c->fs->nretired = 0;
        return failed(c) ? -1 : 1;
    }
    if (_PyJitOp_IsStore(op->op) &&
        obj == c->fs->push_frame && obj != _PyJIT_NO_REF) {
        if (op->op == _PyJIT_OP_frame_WriteSlot && n == 2) {
            /* An argument: a home write of the callee, which a flush or an
             * exit stores, as the deliver is one of the caller.  Its value
             * stays known */
            _PyTraceState_PushArg(c, obj, imm, args[1]);
            return failed(c) ? -1 : 1;
        }
        _PyJitRef v = args[n - 1];
        JitInsSpan sp = _PyJitIR_Span(c->ir);
        if (_PyJit_Fields[field].owned && sp.ins[v].rep == _PyJIT_REP_WORD) {
            /* The header takes the owner (an Own<Ptr<...>> field) */
            if (sp.ins[v].own != _PyJIT_OWN_OWNED && !uncounted(c, v)) {
                return refuse(c, "a frame header field takes a value the trace does not own");
            }
            pending_remove(c, v);
        }
        emit(c, op->op, _PyJitOp_IsInit(op->op) ? _PyJIT_REP_NONE : op->rep,
             _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP, (uint16_t)field, imm, args,
             n);
        c->w.effect = 1;
        return failed(c) ? -1 : 1;
    }
    return 0;
}

static int
same_lframe(const _PyTraceLFrame *a, const _PyTraceLFrame *b)
{
    return a->code == b->code && a->caller == b->caller && a->kind == b->kind &&
           a->budget == b->budget && a->exc == b->exc && a->return_slot == b->return_slot &&
           a->call_word == b->call_word && a->ret_word == b->ret_word &&
           a->complete == b->complete &&
           a->nlocals == b->nlocals;
}

/* The logical frame of the walk's next enter: in a peeled loop, the loop's
 * enter runs the activation of the peeled iteration's enter in the same
 * place, and shares its logical frame */
static int
enter_lframe(compiler *c, const _PyTraceLFrame *lf)
{
    struct frame_state *fs = c->fs;
    uint32_t n = fs->nenters++;
    if (_PyJitIR_IsPeeled(c->ir) && !fs->peeling && n < fs->npeel_lframes &&
        same_lframe(_PyJitIR_LFrameAt(c->ir, fs->peel_lframes[n]), lf)) {
        return fs->peel_lframes[n];
    }
    int lframe = _PyJitIR_LFrame(c->ir, lf);
    if (lframe >= 0 && fs->peeling) {
        if (_PyJitZone_Reserve(c->zone, (void **)&fs->peel_lframes, &fs->peel_lframes_cap,
                                 fs->npeel_lframes, 1, sizeof(uint16_t)) < 0) {
            _PyJitIR_SetError(c->ir);
            return -1;
        }
        fs->peel_lframes[fs->npeel_lframes++] = (uint16_t)lframe;
    }
    return lframe;
}

/* A new innermost level for frame f running code, whose slots the trace
 * has not touched; bound: the slots are in memory (a binder filled them).
 * Its logical frame is a callee of the innermost one's, of kind, with its
 * continuation there (where it waits, the word that goes on after it and
 * the home its result goes to); it holds a unit of the recursion budget */
static level *
push_level(compiler *c, _PyJitRef f, PyCodeObject *code, int bound,
           _PyTraceLFrameKind kind, uint32_t call_word, uint32_t ret_word,
           uint16_t return_slot, uint16_t complete)
{
    int code_index = _PyJitIR_Code(c->ir, code);
    int lframe = code_index < 0 ? -1 : enter_lframe(c, &(_PyTraceLFrame){
        .code = (uint16_t)code_index, .caller = TOP(c)->lframe,
        .kind = (uint8_t)kind, .budget = 1, .exc = _PyTRACE_EXC_THREAD,
        .return_slot = return_slot, .call_word = call_word, .ret_word = ret_word,
        .complete = complete, .nlocals = (uint16_t)code->co_nlocalsplus});
    int nslots = _PyFrame_NumSlotsForCodeObject(code);
    if (lframe < 0) {
        (void)refuse(c, "no memory");
        return NULL;
    }
    c->act.depth++;
    level *nl = TOP(c);
    memset(nl, 0, sizeof(*nl));
    nl->frame = f;
    nl->bound = bound;
    nl->code = code;
    nl->words = code->_co_exec->words;
    nl->lframe = (uint16_t)lframe;
    if (alloc_level_slots(c->zone, nl, nslots) < 0) {
        c->act.depth--;
        (void)refuse(c, "no memory");
        return NULL;
    }
    JitLocTable *loctab = _PyJitIR_LocTab(c->ir);
    if (loctab != NULL) {
        uint16_t loc_code = _PyJitLocTable_AddCode(loctab, code);
        if (loc_code == JIT_LOC_NO_CODE) {
            c->act.depth--;
            (void)refuse(c, "no memory");
            return NULL;
        }
        if (c->loc.cur.cw != call_word ||
            c->loc.cur.kind == (uint8_t)JIT_LOC_SYNTHETIC)
        {
            _PyJitLoc_SetWord(&c->loc, call_word);
        }
        nl->loc_scope = _PyJitLoc_PushInline(&c->loc, loc_code, 0);
        sync_loc(c);
    }
    sync_act(c);
    return nl;
}

int
_PyTraceState_EnterSideFrames(compiler *c)
{
    const _PyTraceLog *log = c->log;
    if (!log->side || log->side_depth == 0) {
        return 0;
    }
    int d = log->side_depth;
    if (d > _PyTrace_MAX_DEPTH) {
        return refuse(c, "side depth %d exceeds limit %d", d, _PyTrace_MAX_DEPTH);
    }
    _PyJitRef frames[MAX_LEVELS];
    JitLocScope side_hdr = {0};
    int has_loctab = _PyJitIR_LocTab(c->ir) != NULL;
    if (has_loctab) {
        side_hdr = _PyJitLoc_Enter(&c->loc, JIT_LOC_SYNTHETIC, JIT_LOC_NO_AUX);
        sync_loc(c);
    }
    frames[d] = emit_node(c, _PyJitB_thread_Load(c->thread, _PyJIT_NO_REF,
                                                     _PyJIT_FIELD_Thread_current_frame, 0),
                          _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    for (int i = d - 1; i >= 1; i--) {
        frames[i] = emit_node(c, _PyJitB_frame_LoadHdr(frames[i + 1], _PyJIT_NO_REF,
                                                         _PyJIT_FIELD_Frame_previous, 0),
                              _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF,
                              _PyJIT_NO_SNAP);
    }
    if (has_loctab) {
        _PyJitLoc_Leave(&c->loc, side_hdr);
    }
    if (failed(c)) {
        return -1;
    }
    for (int i = 1; i <= d; i++) {
        const _PyTraceSideFrame *sf = &log->side_frames[i - 1];
        PyCodeObject *code = log->codes[sf->code].code;
        if (code->_co_exec == NULL) {
            return refuse(c, "the side frame's code has no executing copy");
        }
        /* Guard return_pc before retiring each pre-existing frame in case
         * a prior Python call redirected the waiting caller's return head */
        TOP(c)->call_entry = -1;
        TOP(c)->python = 1;
        level *nl = push_level(c, frames[i], code, 0, _PyTRACE_LFRAME_CALL,
                               sf->call_word, sf->ret_word, sf->return_slot, sf->complete);
        if (nl == NULL) {
            return -1;
        }
        nl->preexisting = 1;
        nl->call_entry = -1;
    }
    if (has_loctab) {
        _PyJitLoc_SetWord(&c->loc, c->lp.start);
        sync_loc(c);
    }
    return 0;
}

/* frame.Enter %f (EXIT_ENTER), after frame.EnterLinks linked f: the
 * caller's pc, then a level for the callee, whose first word the log
 * entered next */
int
_PyTraceState_EnterCallee(compiler *c, _PyJitRef f, int dst, int complete)
{
    const _PyTraceLog *log = c->log;
    if (f != c->fs->push_frame || f == _PyJIT_NO_REF) {
        return refuse(c, "an enter of a frame the word did not push");
    }
    if (c->w.knext >= log->nentries ||
        log->entries[c->w.knext].event != _PyTrace_EVENT_ENTER ||
        log->entries[c->w.knext].depth != c->act.depth + 1) {
        return refuse(c, "the log does not enter the callee after the call");
    }
    if (c->act.depth + 1 >= MAX_LEVELS || c->fs->recursion_left == _PyJIT_NO_REF) {
        return refuse(c, "a call deeper than %d levels", _PyTrace_MAX_DEPTH);
    }
    /* The pushed arguments' owners become the callee's homes, and a
     * virtual push's function its level's */
    for (int i = 0; i < c->fs->npush; i++) {
        pending_remove(c, c->fs->push_value[i]);
    }
    pending_remove(c, c->fs->push_func);
    if (c->w.npending) {
        return refuse(c, "%d owners left at the enter", c->w.npending);
    }
    const _PyTraceLogEntry *e = &log->entries[c->w.knext];
    PyCodeObject *code = log->codes[e->code].code;
    if (code->_co_exec == NULL) {
        return refuse(c, "the callee's code has no executing copy");
    }
    uint32_t call = c->w.entry->word, after = call + _PyTraceExpand_WordLength(c);
    int virt = c->fs->push_virtual;
    if (virt && c->fs->push_func == _PyJIT_NO_REF) {
        return refuse(c, "a virtual push without its function");
    }
    if (!virt) {
        if (is_vframe(c->act.frame) && _PyTraceVFrame_Materialize(c) < 0) {
            return -1;
        }
        /* The publish rule (HT-R1): the caller waits at the call word, as
         * the arm's publication before its enter stores it; a virtual
         * callee's materialization stores it (Frame.instr_ptr is a link) */
        emit_node(c, _PyJitB_frame_WriteHdr(c->act.frame, _PyJIT_NO_REF,
                                              konst(c, _PyJIT_REP_PTR,
                                                    (int64_t)(uintptr_t)&c->act.words[call]),
                                              _PyJIT_FIELD_Frame_instr_ptr, 0),
                  _PyJIT_REP_NONE, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
        if (failed(c)) {
            return -1;
        }
    }
    level *l = TOP(c);
    l->call_entry = c->w.k;
    l->python = 0;
    level *nl = push_level(c, f, code, c->fs->push_bound, _PyTRACE_LFRAME_CALL, call, after,
                           (uint16_t)dst, (uint16_t)complete);
    if (nl == NULL) {
        return -1;
    }
    nl->virt = virt;
    nl->func = virt ? c->fs->push_func : _PyJIT_NO_REF;
    /* Freshly allocated frames start with non-const, non-free, non-bound slots
     * zeroed in memory (frame.Allocate / frame.Materialize). */
    const _PyCodeExec *exec = code->_co_exec;
    int bslots = nl->bound ? bound_slots(code) : 0;
    for (int slot = 0; slot < nl->nslots; slot++) {
        int is_const_slot = slot >= exec->const_first &&
                            slot < exec->const_first + exec->nconst;
        int is_free = slot < code->co_nlocalsplus &&
                      (_PyLocals_GetKind(code->co_localspluskinds, slot) & CO_FAST_FREE) != 0;
        if (!is_const_slot && !is_free && slot >= bslots) {
            nl->mem_state[slot] = MEM_ZERO;
        }
    }
    /* The pushed arguments of an exact call are dirty homes */
    for (int i = 0; i < c->fs->npush; i++) {
        int slot = c->fs->push_slot[i];
        if (slot >= nl->nslots) {
            return refuse(c, "a push of slot %d of a frame of %d", slot, nl->nslots);
        }
        if (nl->dirty[slot] == HOME_UNTOUCHED) {
            nl->dirty_list[nl->ndirty++] = (uint16_t)slot;
        }
        nl->home[slot] = c->fs->push_value[i];
        nl->dirty[slot] = HOME_DIRTY;
        nl->ever_written[slot] = 1;
    }
    _PyTraceState_ClearPush(c);
    c->fs->recursion_left = _PyJIT_NO_REF;
    return 0;
}

/* Before an inlined return word whose caller waited while a row ran
 * Python: the caller's return head is still the word after its call (a
 * monitoring walk may have moved it) */
int
_PyTraceState_ReturnHeadGuard(compiler *c)
{
    if (c->act.depth == 0 || !c->fs->lv[c->act.depth - 1].python) {
        return 0;
    }
    level *l = &c->fs->lv[c->act.depth - 1];
    const _PyTraceLFrame *lf = _PyJitIR_LFrameAt(c->ir, TOP(c)->lframe);
    uint32_t ret_word = lf->ret_word;
    _PyJitRef head = emit_node(
        c, _PyJitB_frame_LoadHdr(l->frame, _PyJIT_NO_REF,
                                   _PyJIT_FIELD_Frame_return_pc, 0),
        _PyJIT_REP_PTR, _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    _PyJitRef want = konst(c, _PyJIT_REP_PTR, lf->complete
                             ? (int64_t)(uintptr_t)IR_COMPLETE_HEAD
                             : (int64_t)(uintptr_t)&l->words[ret_word]);
    _PyJitRef same = emit_node(c, _PyJitB_arith_Eq(head, want), _PyJIT_REP_BOOL,
                                 _PyJIT_OWN_NONE, _PyJIT_NO_REF, _PyJIT_NO_SNAP);
    if (failed(c) || _PyTraceExpand_GuardWith(c, same, 1, 0) < 0) {
        return -1;
    }
    l->python = 0;
    return 0;
}

#endif
