/* The trace verifier (Include/internal/pycore_trace_ir.h): the trace's
   structure against the op table, and the checks behind the optimizer's
   passes (pyjit/design/jit.md 6.8, pass 7), on the analyses of
   Include/internal/pycore_trace_pass.h, each check linear or n log n.

   Tracing is compiled out where the JIT is not supported. */

#include "Python.h"
#include "pycore_ir.h"              // _PyCode_IR()
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_trace.h"           // _PyTrace_MAX_DEPTH
#include "pycore_trace_pass.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdarg.h>
#include <string.h>

static int
fail(char *msg, size_t size, const char *format, ...)
{
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(msg, size, format, va);
    va_end(va);
    return -1;
}

/* The homes of the trace's frames, by key: each frame value that a
 * snapshot names (trace.Frame, a push's result) has a run of keys, one per
 * slot of its code (in a hand-built trace without codes, up to the highest
 * slot the trace names), so that a (frame value, slot) pair is one key.
 * The keys number the slots of the frames the trace has, which its pushes
 * fill; one walk of the snapshots and the field ops builds them. */
typedef struct {
    uint32_t *base;         // by instruction: its first key, or UINT32_MAX
    uint32_t *size;         // by instruction: its slots
    /* A kernel's snapshots have no frame, and their homes frame 0: the
     * keys from 0 to kernel_slots */
    uint32_t kernel_slots;
    uint32_t total;
} frame_keys;

/* The slots of logical frame lframe's code, or 0 if the trace lists no
 * such frame or code (a hand-built trace) */
static uint32_t
lframe_slots(const _PyTraceIR *ir, uint16_t lframe)
{
    if (lframe >= ir->nlframes || ir->lframes[lframe].code >= ir->ncodes) {
        return 0;
    }
    return _PyCode_IR((PyCodeObject *)ir->codes[ir->lframes[lframe].code])->nslots;
}

static void
grow_frame(frame_keys *fk, _PyTraceRef v, uint32_t slots)
{
    if (slots > fk->size[v]) {
        fk->size[v] = slots;
    }
}

/* Whether instruction k loads or stores a constant slot of a frame
 * (Frame.slots[at] of obj) */
static int
frame_slot_of(const _PyTraceIR *ir, uint32_t k, _PyTraceRef *obj, int64_t *at)
{
    const _PyTraceIns *ins = &ir->ins[k];
    _PyTraceRef index;
    /* The verifier refuses a field op of the wrong arity, after this walk */
    if (ins->field != _PyTRACE_FIELD_Frame_slots || ins->op >= _PyTRACE_OP_COUNT ||
        ins->nargs < _PyTrace_Ops[ins->op].nargs ||
        ins->nargs > _PyTrace_Ops[ins->op].nargs + 1) {
        return 0;
    }
    switch (ins->op) {
        case _PyTRACE_OP_obj_LoadField: {
            _PyTraceV_obj_LoadField v = _PyTraceV_obj_LoadField_of(ir, k);
            *obj = v.obj, *at = v.at, index = v.index;
            break;
        }
        case _PyTRACE_OP_obj_StoreField: {
            _PyTraceV_obj_StoreField v = _PyTraceV_obj_StoreField_of(ir, k);
            *obj = v.obj, *at = v.at, index = v.index;
            break;
        }
        case _PyTRACE_OP_obj_InitField: {
            _PyTraceV_obj_InitField v = _PyTraceV_obj_InitField_of(ir, k);
            *obj = v.obj, *at = v.at, index = v.index;
            break;
        }
        default:
            return 0;
    }
    return index == _PyTRACE_NO_REF && *obj < ir->nins && *at >= 0;
}

static int
frame_keys_build(frame_keys *fk, const _PyTraceIR *ir)
{
    uint32_t n = ir->nins;
    fk->total = 0;
    fk->kernel_slots = 0;
    fk->base = _PyTraceZone_Alloc(ir->zone, (n + 1) * sizeof(uint32_t));
    fk->size = _PyTraceZone_Alloc(ir->zone, (n + 1) * sizeof(uint32_t));
    if (fk->base == NULL || fk->size == NULL) {
        return -1;
    }
    memset(fk->base, 0xFF, (n + 1) * sizeof(uint32_t));
    /* Mark (base 0) and size the frame values the snapshots name */
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        const _PyTraceSnap *s = &ir->snaps[i];
        for (uint32_t f = 0; f < s->nframes; f++) {
            const _PyTraceSnapFrame *frame = &ir->frames[s->frames + f];
            if (frame->frame < n) {
                fk->base[frame->frame] = 0;
                grow_frame(fk, frame->frame, lframe_slots(ir, frame->lframe));
            }
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            _PyTraceRef v = home->frame < s->nframes
                            ? ir->frames[s->frames + home->frame].frame : _PyTRACE_NO_REF;
            if (v < n) {
                grow_frame(fk, v, home->slot + 1u);
            }
            else if (s->nframes == 0 && home->slot + 1u > fk->kernel_slots) {
                fk->kernel_slots = home->slot + 1u;
            }
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyTraceRef obj;
        int64_t at;
        if (frame_slot_of(ir, k, &obj, &at) && fk->base[obj] == 0 && at < 0x10000) {
            grow_frame(fk, obj, (uint32_t)at + 1);
        }
    }
    fk->total = fk->kernel_slots;
    for (uint32_t v = 0; v < n; v++) {
        if (fk->base[v] != UINT32_MAX) {
            fk->base[v] = fk->total;
            fk->total += fk->size[v];
        }
    }
    return 0;
}

/* The key of slot slot of frame value v, or -1 */
static int64_t
frame_key(const frame_keys *fk, const _PyTraceIR *ir, _PyTraceRef v, int64_t slot)
{
    if (v >= ir->nins || fk->base[v] == UINT32_MAX || slot < 0 || slot >= fk->size[v]) {
        return -1;
    }
    return (int64_t)fk->base[v] + slot;
}

/* The key of a home of snapshot s, or -1 */
static int64_t
home_key(const frame_keys *fk, const _PyTraceIR *ir, const _PyTraceSnap *s,
         const _PyTraceHome *home)
{
    if (s->nframes == 0) {
        return home->frame == 0 && home->slot < fk->kernel_slots ? home->slot : -1;
    }
    if (home->frame >= s->nframes) {
        return -1;
    }
    return frame_key(fk, ir, ir->frames[s->frames + home->frame].frame, home->slot);
}

/* The key that a load or store of instruction k reaches, if it is of a
 * constant slot of a frame the snapshots name, else -1 */
static int64_t
field_key(const frame_keys *fk, const _PyTraceIR *ir, uint32_t k)
{
    _PyTraceRef obj;
    int64_t at;
    return frame_slot_of(ir, k, &obj, &at) ? frame_key(fk, ir, obj, at) : -1;
}

/* Whether a home or release of value v in snapshot s, used at position at,
 * can be written at an exit */
static int
verify_word(const _PyTraceIR *ir, _PyTraceRef v, uint32_t at, char *msg, size_t size,
            const char *what)
{
    if (v >= at) {
        return fail(msg, size, "%%%u: %s %%%u is not defined before it", at, what, v);
    }
    const _PyTraceIns *ins = &ir->ins[v];
    switch (ins->rep) {
        case _PyTRACE_REP_WORD:
            if (ins->own == _PyTRACE_OWN_NONE) {
                return fail(msg, size, "%%%u: %s %%%u has no ownership", at, what, v);
            }
            if (ins->own == _PyTRACE_OWN_BORROWED &&
                (ins->keeper == _PyTRACE_NO_REF ? 0 : ins->keeper >= at))
            {
                return fail(msg, size, "%%%u: the keeper of %s %%%u is not live", at, what, v);
            }
            return 0;
        case _PyTRACE_REP_SCALED:
        case _PyTRACE_REP_F64:
        case _PyTRACE_REP_SIZE:
        case _PyTRACE_REP_BOOL:
            return 0;
        default:
            return fail(msg, size, "%%%u: %s %%%u is not a word or a number", at, what, v);
    }
}

/* A call that runs Python (its re-entry class, pycore_trace_ir.h): every
 * frame's dirty homes are stored before it */
static int
runs_python(const _PyTraceIns *ins)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    return info->lowering == _PyTRACE_LOWER_CALL &&
           info->reentry == _PyTRACE_REENTRY_PYTHON;
}

/* The call word of snapshot s, which names its innermost frame's code, or
 * NULL (a kernel's snapshot) */
static const _PyIRWord *
snap_call_word(const _PyTraceIR *ir, const _PyTraceSnap *s)
{
    if (s->nframes == 0) {
        return NULL;
    }
    const _PyTraceSnapFrame *f = &ir->frames[s->frames + s->nframes - 1];
    if (f->lframe >= ir->nlframes || ir->lframes[f->lframe].code >= ir->ncodes) {
        return NULL;
    }
    PyCodeObject *code = (PyCodeObject *)ir->codes[ir->lframes[f->lframe].code];
    return &code->_co_exec->words[f->word];
}

/* Whether trace.Flush k, whose snapshot is s, stores home */
static int
flush_stores(const _PyTraceIR *ir, uint32_t k, const _PyTraceSnap *s, const _PyTraceHome *home)
{
    return _PyTraceIR_FlushStores(ir, (int)_PyTraceV_trace_Flush_of(ir, k).window, s, home);
}

/* A call of class FRAME reads the homes of its call's window through the
 * frame: in its snapshot, if it has one, each of them is committed (a
 * window flush or a flush of every frame stored it).  A window flush names
 * a frame, whose call word gives its window; a flush's window is a
 * _PyTraceFlushKind. */
static int
check_window(const _PyTraceIR *ir, uint32_t k, char *msg, size_t size)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (ins->op == _PyTRACE_OP_trace_Flush) {
        int64_t window = _PyTraceV_trace_Flush_of(ir, k).window;
        if (window < _PyTRACE_FLUSH_ALL || window > _PyTRACE_FLUSH_FRAME) {
            return fail(msg, size, "%%%u: a trace.Flush of window %lld", k, (long long)window);
        }
        if (window != _PyTRACE_FLUSH_ALL &&
            (ins->snap >= ir->nsnaps || snap_call_word(ir, &ir->snaps[ins->snap]) == NULL)) {
            return fail(msg, size, "%%%u: a window flush outside a frame", k);
        }
        return 0;
    }
    if (_PyTrace_Ops[ins->op].reentry != _PyTRACE_REENTRY_FRAME || ins->snap == _PyTRACE_NO_SNAP) {
        return 0;
    }
    const _PyTraceSnap *s = &ir->snaps[ins->snap];
    const _PyIRWord *head = snap_call_word(ir, s);
    if (head == NULL) {
        return 0;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        if (home->restore != _PyTRACE_RESTORE_KEEP && home->frame + 1u == s->nframes &&
            _PyTraceIR_InCallWindow(head, home->slot)) {
            return fail(msg, size, "%%%u: %s reads home s%u of its window, which no "
                        "trace.Flush stored", k, _PyTrace_Ops[ins->op].name,
                        (unsigned)home->slot);
        }
    }
    return 0;
}

static int
is_call_ins(const _PyTraceIns *ins)
{
    return _PyTrace_Ops[ins->op].lowering == _PyTRACE_LOWER_CALL;
}

/* What a forward walk knows of the homes: whether a row that runs Python
 * at k follows a trace.Flush with nothing between that writes or has a
 * snapshot, other than rows that run Python (the drain after a call); and,
 * by home key, the value the last trace.Flush stored there or a store of
 * that frame slot (a push's) put there since, each counting only while its
 * epoch is the current one (a flush or a trace.Loop starts the next) */
typedef struct {
    int flushed;
    uint32_t epoch;
    frame_keys fk;
    uint32_t *key_epoch;
    _PyTraceRef *key_value;
    uint32_t *key_stamp;    // a snapshot's check of homes listed once
    /* By frame value: the position after the op that retired it (an op
     * with a dead_frame operand), or 0 while it lives; and the last
     * snapshot that names it, or _PyTRACE_NO_SNAP */
    uint32_t *retired;
    uint16_t *last_snap;
    /* The previous snapshot's frames (I2): logical frame and pointer */
    uint32_t prev_nframes;
    uint16_t prev_lframe[_PyTrace_MAX_DEPTH + 1];
    _PyTraceRef prev_frame[_PyTrace_MAX_DEPTH + 1];
    /* The trace has loaded the arena top and the recursion limit, which
     * the guards before a virtual level read (I4) */
    int loaded_top, loaded_limit;
} flush_state;

static void
flush_step(flush_state *fs, const _PyTraceIR *ir, uint32_t k)
{
    const _PyTraceIns *ins = &ir->ins[k];
    if (ins->op == _PyTRACE_OP_trace_Loop) {
        /* A phi makes the homes dirty again */
        fs->epoch++;
    }
    if (ins->op == _PyTRACE_OP_trace_Flush) {
        /* A window or frame flush stores only part: a call that runs
         * Python needs a flush of every frame */
        fs->flushed |= _PyTraceV_trace_Flush_of(ir, k).window == _PyTRACE_FLUSH_ALL;
        fs->epoch++;
        if (ins->snap < ir->nsnaps) {
            const _PyTraceSnap *s = &ir->snaps[ins->snap];
            for (uint32_t h = 0; h < s->nhomes; h++) {
                const _PyTraceHome *home = &ir->homes[s->homes + h];
                /* A window or frame flush leaves the dirty homes it does
                 * not store */
                if (home->restore != _PyTRACE_RESTORE_KEEP && !flush_stores(ir, k, s, home)) {
                    continue;
                }
                int64_t key = home_key(&fs->fk, ir, s, home);
                if (key >= 0) {
                    fs->key_epoch[key] = fs->epoch;
                    fs->key_value[key] = home->value;
                }
            }
        }
        return;
    }
    if (ins->op == _PyTRACE_OP_obj_StoreField || ins->op == _PyTRACE_OP_obj_InitField) {
        int64_t key = field_key(&fs->fk, ir, k);
        if (key >= 0) {
            fs->key_epoch[key] = fs->epoch;
            fs->key_value[key] = ins->op == _PyTRACE_OP_obj_StoreField
                                 ? _PyTraceV_obj_StoreField_of(ir, k).value
                                 : _PyTraceV_obj_InitField_of(ir, k).value;
        }
    }
    if (!runs_python(ins) &&
        (ins->snap != _PyTRACE_NO_SNAP ||
         (_PyTrace_Ops[ins->op].effects & (_PyTRACE_EFFECT_writes | _PyTRACE_EFFECT_releases)))) {
        fs->flushed = 0;
    }
}

/* A committed home of snapshot s (pycore_trace_ir.h) is a value that the
 * last store of its (frame value, slot) put there: the last trace.Flush
 * before it, whose snapshot lists the home with the same value, or a store
 * of that frame slot since (a push fills a new frame's slots), with no
 * trace.Loop between */
static int
check_committed(const flush_state *fs, const _PyTraceIR *ir, const _PyTraceSnap *s)
{
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        if (home->restore != _PyTRACE_RESTORE_KEEP) {
            continue;
        }
        int64_t key = home_key(&fs->fk, ir, s, home);
        if (key < 0 || fs->key_epoch[key] != fs->epoch || fs->key_value[key] != home->value) {
            return -1;
        }
    }
    return 0;
}

/* The push that defines frame value v: v, the result of a push (an op
 * whose declared result is a NewFrame); _PyTRACE_NO_REF for another value */
static _PyTraceRef
push_of(const _PyTraceIR *ir, _PyTraceRef v)
{
    return _PyTrace_Ops[ir->ins[v].op].new_frame ? v : _PyTRACE_NO_REF;
}

/* Whether v is a pre-existing callee frame loaded at entry of a side trace
 * (Thread.current_frame or a Frame.previous chain from it) */
static int
is_entry_frame(const _PyTraceIR *ir, _PyTraceRef v)
{
    for (int depth = 0; depth < _PyTrace_MAX_DEPTH; depth++) {
        if (v >= ir->nins || ir->ins[v].op != _PyTRACE_OP_obj_LoadField ||
            ir->ins[v].rep != _PyTRACE_REP_PTR) {
            return 0;
        }
        _PyTraceV_obj_LoadField ld = _PyTraceV_obj_LoadField_of(ir, v);
        if (ld.index != _PyTRACE_NO_REF || ld.at != 0) {
            return 0;
        }
        if (ld.field == _PyTRACE_FIELD_Thread_current_frame) {
            return ld.obj < ir->nins && ir->ins[ld.obj].op == _PyTRACE_OP_trace_Thread;
        }
        if (ld.field != _PyTRACE_FIELD_Frame_previous) {
            return 0;
        }
        v = ld.obj;
    }
    return 0;
}

/* Snapshot s's frame stack, at instruction at: a kernel's has no frame,
 * a frame trace's has the root's first, at most _PyTrace_MAX_DEPTH callers
 * above the innermost.  Each frame names a logical frame, the root's for
 * frame 0 and for a frame i > 0 a callee of frame i - 1's.  Frame 0's
 * pointer is the trace's trace.Frame, a frame i > 0's is defined before it
 * by a push after its caller's (push_of(): a push's result).  Each logical
 * frame is of a code of the trace, and a caller waits at its callee's call
 * word, a call word of its code (an arm that calls a row that runs Python or
 * switches frames).  Each home names a frame of the
 * snapshot and a slot of that frame's code, once, and its restore action
 * is its value's (a committed home's, KEEP, check_committed proves).
 * A virtual frame (no pointer; Python/trace_vframe.c) is a callee's whose
 * callees are all virtual (the real frames are a prefix, I3); it has its
 * function as one home of slot _PyTRACE_SLOT_FUNC, and no committed home:
 * a flush stores into a frame, which a virtual level does not have.  No
 * flush and no row of class PYTHON, FRAME or DRAINS but own.Close (the
 * release, whose deallocations run C only) has a snapshot with a virtual
 * frame (I1); a logical frame that the previous snapshot named by pointer
 * keeps that pointer (I2); and a virtual frame follows loads of the arena
 * top and the recursion limit, which its push's guards test (I4). */
static int
verify_frames(flush_state *fs, const _PyTraceIR *ir, const _PyTraceSnap *s, uint32_t at,
              int has_loop, char *msg, size_t size)
{
    if (ir->kernel ? s->nframes != 0
                   : s->nframes == 0 || s->nframes > _PyTrace_MAX_DEPTH + 1) {
        return fail(msg, size, "%%%u: a snapshot of %u frames", at, s->nframes);
    }
    uint32_t funcs = 0, nvirtual = 0;
    for (uint32_t i = 0; i < s->nframes; i++) {
        if (ir->frames[s->frames + i].frame == _PyTRACE_NO_REF && i > 0) {
            const _PyTraceIns *ins = &ir->ins[at];
            int r = _PyTrace_Ops[ins->op].reentry;
            if (ins->op == _PyTRACE_OP_trace_Flush || r == _PyTRACE_REENTRY_PYTHON ||
                r == _PyTRACE_REENTRY_FRAME ||
                (r == _PyTRACE_REENTRY_DRAINS && ins->op != _PyTRACE_OP_own_Close)) {
                return fail(msg, size, "%%%u: %s escapes with a virtual frame", at,
                            _PyTrace_Ops[ins->op].name);
            }
            if (!fs->loaded_top || !fs->loaded_limit) {
                return fail(msg, size, "%%%u: a virtual frame before the guards of the "
                            "arena's room and the recursion limit", at);
            }
            break;
        }
    }
    for (uint32_t i = 0; i < s->nframes; i++) {
        const _PyTraceSnapFrame *f = &ir->frames[s->frames + i];
        const _PyTraceLFrame *lf = f->lframe < ir->nlframes ? &ir->lframes[f->lframe] : NULL;
        if (f->frame == _PyTRACE_NO_REF && i > 0) {
            nvirtual++;
        }
        else if (nvirtual) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is real, inside a virtual "
                        "frame", at, i);
        }
        if (lf == NULL ||
            (i == 0 ? lf->kind != _PyTRACE_LFRAME_ROOT
                    : lf->kind == _PyTRACE_LFRAME_ROOT || lf->caller != f[-1].lframe)) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is not %s", at, i,
                        i == 0 ? "the root's activation" : "a callee of the frame before it");
        }
        if (nvirtual) {
            /* No pointer, nothing retired */
        }
        else if (f->frame >= at || ir->ins[f->frame].rep != _PyTRACE_REP_PTR) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is not %s defined before "
                        "it", at, i, i == 0 ? "the trace's frame" : "a pushed frame");
        }
        else if (i == 0 ? ir->ins[f->frame].op != _PyTRACE_OP_trace_Frame
                        : (push_of(ir, f->frame) == _PyTRACE_NO_REF &&
                           (has_loop || !is_entry_frame(ir, f->frame)))) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is not %s defined before "
                        "it", at, i, i == 0 ? "the trace's frame" : "a pushed frame");
        }
        else if (i > 1) {
            int cur_entry = !has_loop && is_entry_frame(ir, f->frame);
            int prev_entry = !has_loop && is_entry_frame(ir, f[-1].frame);
            int bad_order = f->frame == f[-1].frame ||
                            (cur_entry
                             ? (!prev_entry ||
                                _PyTraceV_obj_LoadField_of(ir, f[-1].frame).obj != f->frame)
                             : (prev_entry
                                ? f->frame < f[-1].frame
                                : push_of(ir, f->frame) < push_of(ir, f[-1].frame)));
            if (bad_order) {
                return fail(msg, size, "%%%u: frame %u of its snapshot is not a pushed frame "
                            "defined before it", at, i);
            }
        }
        if (!nvirtual && fs->retired[f->frame]) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is %%%u, which %%%u "
                        "retired", at, i, f->frame, fs->retired[f->frame] - 1);
        }
        if (ir->ncodes ? lf->code >= ir->ncodes : lf->code != 0) {
            return fail(msg, size, "%%%u: frame %u of its snapshot has no code", at, i);
        }
        if (i > 0 && i < fs->prev_nframes && fs->prev_lframe[i] == f->lframe &&
            fs->prev_frame[i] != _PyTRACE_NO_REF && fs->prev_frame[i] != f->frame) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is not %%%u, which the "
                        "snapshot before named", at, i, fs->prev_frame[i]);
        }
        if (i == s->nframes - 1 && f->word != s->word) {
            return fail(msg, size, "%%%u: the innermost frame of its snapshot does not "
                        "resume at the snapshot's word", at);
        }
        if (i == s->nframes - 1) {
            continue;
        }
        uint32_t call = ir->lframes[f[1].lframe].call_word;
        if (f->word != call) {
            return fail(msg, size, "%%%u: frame %u of its snapshot waits at w%u, not its "
                        "callee's call word w%u", at, i, (unsigned)f->word, (unsigned)call);
        }
        if (ir->ncodes &&
            !_PyTrace_IsCallWord((PyCodeObject *)ir->codes[lf->code], f->word)) {
            return fail(msg, size, "%%%u: frame %u of its snapshot waits at w%u, not a "
                        "call word", at, i, (unsigned)f->word);
        }
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        /* A kernel's homes are of frame 0, which it does not have */
        if (home->frame >= (s->nframes ? s->nframes : 1)) {
            return fail(msg, size, "%%%u: home s%u names no frame of its snapshot", at,
                        (unsigned)home->slot);
        }
        int virt = s->nframes && home->frame > 0 &&
                   ir->frames[s->frames + home->frame].frame == _PyTRACE_NO_REF;
        if (virt && home->restore == _PyTRACE_RESTORE_KEEP) {
            return fail(msg, size, "%%%u: home f%u.s%u of a virtual frame is committed", at,
                        (unsigned)home->frame, (unsigned)home->slot);
        }
        if (home->slot == _PyTRACE_SLOT_FUNC) {
            if (!virt) {
                return fail(msg, size, "%%%u: frame %u of its snapshot is real and has a "
                            "function home", at, (unsigned)home->frame);
            }
            if (home->restore != _PyTRACE_RESTORE_STORE &&
                home->restore != _PyTRACE_RESTORE_DUP) {
                return fail(msg, size, "%%%u: the function of frame %u is not a word", at,
                            (unsigned)home->frame);
            }
            funcs++;
        }
        else if (s->nframes && ir->ncodes &&
            home->slot >= lframe_slots(ir, ir->frames[s->frames + home->frame].lframe)) {
            return fail(msg, size, "%%%u: home f%u.s%u is past its frame's slots", at,
                        (unsigned)home->frame, (unsigned)home->slot);
        }
        int64_t key = home_key(&fs->fk, ir, s, home);
        if (key >= 0) {
            if (fs->key_stamp[key] == at + 1) {
                return fail(msg, size, "%%%u: home f%u.s%u is listed twice", at,
                            (unsigned)home->frame, (unsigned)home->slot);
            }
            fs->key_stamp[key] = at + 1;
        }
        /* An owner may also be stored counted (DUP): the home of a
         * cancelled pair's duplicate, whose count its source keeps */
        if (home->restore > _PyTRACE_RESTORE_DOUBLE ||
            (home->value < at && home->restore != _PyTRACE_RESTORE_KEEP &&
             home->restore != _PyTraceIR_RestoreOf(ir, home->value) &&
             !(home->restore == _PyTRACE_RESTORE_DUP &&
               ir->ins[home->value].rep == _PyTRACE_REP_WORD &&
               ir->ins[home->value].own == _PyTRACE_OWN_OWNED))) {
            return fail(msg, size, "%%%u: home f%u.s%u is not restored as its value %%%u is",
                        at, (unsigned)home->frame, (unsigned)home->slot,
                        (unsigned)home->value);
        }
    }
    if (funcs != nvirtual) {
        return fail(msg, size, "%%%u: %u virtual frames of its snapshot with %u functions",
                    at, nvirtual, funcs);
    }
    fs->prev_nframes = s->nframes;
    for (uint32_t i = 0; i < s->nframes; i++) {
        fs->prev_lframe[i] = ir->frames[s->frames + i].lframe;
        fs->prev_frame[i] = ir->frames[s->frames + i].frame;
    }
    return 0;
}

/* The op at k retires the frame value its dead_frame operand names,
 * closing every owner in its slots: a pushed frame, pushed in the loop if
 * the op is (each iteration retires the frame it pushes).  Its committed
 * homes are spent there, as a Close spends; a dirty owner home of it, in
 * the last snapshot that names it, would leak, as the trace still holds
 * it.  No instruction or snapshot names the frame after it. */
static int
retire(flush_state *fs, const _PyTraceIR *ir, uint32_t k, uint32_t loop, int has_loop,
       char *msg, size_t size)
{
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    _PyTraceRef f = _PyTraceIR_Operands(ir, ins)[info->dead_frame - 1];
    int entry = !has_loop && is_entry_frame(ir, f);
    if (push_of(ir, f) == _PyTRACE_NO_REF && !entry) {
        return fail(msg, size, "%%%u: %s retires %%%u, not a pushed frame", k, info->name, f);
    }
    if (fs->retired[f]) {
        return fail(msg, size, "%%%u: %s retires %%%u twice", k, info->name, f);
    }
    if (loop != UINT32_MAX && f < loop) {
        return fail(msg, size, "%%%u: %s retires %%%u, pushed before the loop, in it", k,
                    info->name, f);
    }
    uint16_t snap = fs->last_snap[f];
    if (snap != _PyTRACE_NO_SNAP) {
        const _PyTraceSnap *s = &ir->snaps[snap];
        uint32_t at = 0;
        while (ir->frames[s->frames + at].frame != f) {
            at++;
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            const _PyTraceIns *v = &ir->ins[home->value];
            if (home->frame != at || home->restore == _PyTRACE_RESTORE_KEEP ||
                v->rep != _PyTRACE_REP_WORD || v->own != _PyTRACE_OWN_OWNED) {
                continue;
            }
            int64_t key = home_key(&fs->fk, ir, s, home);
            if (key < 0 || fs->key_epoch[key] != fs->epoch ||
                fs->key_value[key] != home->value) {
                return fail(msg, size, "%%%u: %s retires %%%u with the dirty owner home "
                            "f%u.s%u %%%u", k, info->name, f, at, (unsigned)home->slot,
                            home->value);
            }
        }
    }
    for (uint32_t i = 0; i < fs->fk.size[f]; i++) {
        fs->key_epoch[fs->fk.base[f] + i] = 0;
    }
    fs->retired[f] = k + 1;
    return 0;
}

static int verify(const _PyTraceIR *ir, flush_state *fs, char *msg, size_t size);

int
_PyTraceIR_Verify(const _PyTraceIR *ir, char *msg, size_t size)
{
    flush_state fs = {.epoch = 1};
    if (frame_keys_build(&fs.fk, ir) < 0 ||
        (fs.key_epoch = _PyTraceZone_Alloc(ir->zone, (fs.fk.total + 1) * sizeof(uint32_t)))
            == NULL ||
        (fs.key_value = _PyTraceZone_Alloc(ir->zone, (fs.fk.total + 1) * sizeof(_PyTraceRef)))
            == NULL ||
        (fs.key_stamp = _PyTraceZone_Alloc(ir->zone, (fs.fk.total + 1) * sizeof(uint32_t)))
            == NULL ||
        (fs.retired = _PyTraceZone_Alloc(ir->zone, (ir->nins + 1) * sizeof(uint32_t)))
            == NULL ||
        (fs.last_snap = _PyTraceZone_Alloc(ir->zone, (ir->nins + 1) * sizeof(uint16_t)))
            == NULL) {
        return fail(msg, size, "out of memory");
    }
    memset(fs.last_snap, 0xFF, (ir->nins + 1) * sizeof(uint16_t));
    return verify(ir, &fs, msg, size);
}

int
_PyTraceIR_VerifyBlockStruct(const _PyTraceIR *ir, unsigned flags,
                             char *msg, size_t size)
{
    if (ir->error) {
        return fail(msg, size, "the trace could not be built");
    }
    int is_linear = (flags & _PyTRACE_VERIFY_LINEAR) != 0;
    int is_method = (flags & _PyTRACE_VERIFY_METHOD) != 0;
    int is_kernel = (flags & _PyTRACE_VERIFY_KERNEL) != 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        const _PyTraceIns *ins = &ir->ins[k];
        if (ins->op >= _PyTRACE_OP_COUNT) {
            return fail(msg, size, "%%%u: no op %u", k, ins->op);
        }
        if ((uint32_t)ins->args + (uint32_t)ins->nargs > ir->noperands) {
            return fail(msg, size, "%%%u: operand range out of bounds", k);
        }
        const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
        /* The structure check reads every op alike, by operand position:
         * a view of an op whose operand count is wrong would assert */
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
        if (info->test_only && !is_kernel) {
            return fail(msg, size, "%%%u: %s is test-only, an op of the kernel form",
                        k, info->name);
        }
        if (is_kernel && _PyTraceOp_IsKernelForbidden(ins->op)) {
            return fail(msg, size, "%%%u: %s needs a frame, which a kernel has not", k,
                        info->name);
        }
        if (is_method) {
            if (_PyTraceOp_IsMethodForbidden(ins->op)) {
                return fail(msg, size, "%%%u: %s is not allowed in a method-JIT block",
                            k, info->name);
            }
            if (info->lowering == _PyTRACE_LOWER_NONE) {
                return fail(msg, size, "%%%u: %s has no machine/call lowering", k, info->name);
            }
        }
        if (!is_method && _PyTraceOp_IsMethodOnly(ins->op)) {
            return fail(msg, size, "%%%u: %s is only allowed in a method-JIT block",
                        k, info->name);
        }
        if (_PyTraceOp_IsTplSlot(ins->op) && ins->imm < 0) {
            return fail(msg, size, "%%%u: %s has negative slot %lld",
                        k, info->name, (long long)ins->imm);
        }
        if (_PyTraceOp_IsRawMem(ins->op)) {
            if (ins->imm < INT32_MIN || ins->imm > INT32_MAX) {
                return fail(msg, size, "%%%u: %s offset %lld out of 32-bit range",
                            k, info->name, (long long)ins->imm);
            }
            if (_PyTraceOp_IsStore(ins->op)) {
                if (ins->op == _PyTRACE_OP_mem_Store64) {
                    if (ins->own != _PyTRACE_OWN_NONE && ins->own != _PyTRACE_OWN_OWNED) {
                        return fail(msg, size, "%%%u: mem.Store64 has invalid ownership %u",
                                    k, ins->own);
                    }
                }
                else if (ins->own != _PyTRACE_OWN_NONE) {
                    return fail(msg, size, "%%%u: %s cannot carry ownership %u",
                                k, info->name, ins->own);
                }
            }
        }
        int field_op = _PyTraceOp_IsFieldOp(ins->op);
        if (field_op && ins->field >= _PyTRACE_FIELD_COUNT) {
            return fail(msg, size, "%%%u: no field %u", k, ins->field);
        }
        /* An element of an array field takes its index after the object,
         * unless the index is the constant `at` */
        int indexed = field_op && ins->nargs == info->nargs + 1;
        if (indexed && _PyTrace_Fields[ins->field].shape == _PyTRACE_SHAPE_SCALAR) {
            return fail(msg, size, "%%%u: %s is not an array", k,
                        _PyTrace_Fields[ins->field].name);
        }
        if (ins->nargs != info->nargs && !indexed) {
            return fail(msg, size, "%%%u: %s takes %u operands", k, info->name, info->nargs);
        }
        for (int i = 0; i < ins->nargs; i++) {
            /* A phi's backedge value is defined later in the loop */
            int backedge = is_linear && ins->op == _PyTRACE_OP_trace_Phi && i == 1;
            if (backedge ? args[i] >= ir->nins : args[i] >= k) {
                return fail(msg, size, "%%%u: operand %d is not defined before it", k, i);
            }
            uint8_t want = !indexed || i == 0 ? info->args[i]
                           : i == 1 ? _PyTRACE_REP_SIZE : info->args[i - 1];
            uint8_t have = ir->ins[args[i]].rep;
            if (ins->op == _PyTRACE_OP_trace_Phi) {
                want = ins->rep;
            }
            if (!_PyTraceRep_Accepts(want, have)) {
                return fail(msg, size, "%%%u: operand %d of %s has rep %u, not %u",
                            k, i, info->name, have, want);
            }
        }
        if (ins->op == _PyTRACE_OP_mem_Store64 && ins->own == _PyTRACE_OWN_OWNED &&
            ir->ins[args[1]].rep != _PyTRACE_REP_WORD) {
            return fail(msg, size, "%%%u: owned mem.Store64 value is not a word", k);
        }
        if (ins->keeper != _PyTRACE_NO_REF && ins->keeper >= k) {
            return fail(msg, size, "%%%u: keeper %%%u is not defined before it",
                        k, (unsigned)ins->keeper);
        }
        if (info->ncases > 1 && (_PyTraceIR_Case(ins) < 0 ||
                                 _PyTraceIR_Case(ins) >= info->ncases)) {
            return fail(msg, size, "%%%u: %s has no case %lld", k, info->name,
                        (long long)_PyTraceIR_Case(ins));
        }
        /* Its rep is the one its op declares (a constant, a kernel's
         * argument, a template spill load, and a raw 64-bit load state their
         * own concrete rep; a phi's is checked against its operands above). */
        if (_PyTraceOp_HasConcreteRep(ins->op)) {
            if (ins->rep == _PyTRACE_REP_NONE || ins->rep == _PyTRACE_REP_ANY) {
                return fail(msg, size, "%%%u: %s needs a concrete rep", k, info->name);
            }
        }
        else if (ins->op != _PyTRACE_OP_trace_Const && ins->op != _PyTRACE_OP_trace_Arg &&
                 ins->op != _PyTRACE_OP_trace_Phi &&
                 !_PyTraceRep_Accepts(_PyTraceIR_DeclaredRep(ir, ins, args), ins->rep)) {
            return fail(msg, size, "%%%u: %s has rep %u, not its declared %u", k, info->name,
                        ins->rep, _PyTraceIR_DeclaredRep(ir, ins, args));
        }
        if (ins->op == _PyTRACE_OP_trace_Phi && ins->rep != _PyTRACE_REP_WORD &&
            ins->own != _PyTRACE_OWN_NONE) {
            return fail(msg, size, "%%%u: an unboxed phi claims an ownership", k);
        }
        if (_PyTraceOp_NeedsSnap(ins->op) && ins->snap == _PyTRACE_NO_SNAP) {
            return fail(msg, size, "%%%u: %s needs a snapshot", k, info->name);
        }
        if (!is_method && ins->snap != _PyTRACE_NO_SNAP && ins->snap >= ir->nsnaps) {
            return fail(msg, size, "%%%u: no snapshot %u", k, ins->snap);
        }
    }
    return 0;
}

static int
verify(const _PyTraceIR *ir, flush_state *fs, char *msg, size_t size)
{
    unsigned vflags = _PyTRACE_VERIFY_LINEAR | (ir->kernel ? _PyTRACE_VERIFY_KERNEL : 0);
    if (_PyTraceIR_VerifyBlockStruct(ir, vflags, msg, size) < 0) {
        return -1;
    }
    int has_loop = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op == _PyTRACE_OP_trace_Loop) {
            has_loop = 1;
            break;
        }
    }
    uint32_t loop = UINT32_MAX;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyTraceIns *ins = &ir->ins[k];
        const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (fs->retired[args[i]]) {
                return fail(msg, size, "%%%u: operand %d of %s is the frame %%%u, which %%%u "
                            "retired", k, i, info->name, args[i], fs->retired[args[i]] - 1);
            }
        }
        if (ins->keeper != _PyTRACE_NO_REF && fs->retired[ins->keeper]) {
            return fail(msg, size, "%%%u: keeper of %s is the frame %%%u, which %%%u "
                        "retired", k, info->name, ins->keeper,
                        fs->retired[ins->keeper] - 1);
        }
        if (ins->op == _PyTRACE_OP_obj_LoadField) {
            int field = _PyTraceV_obj_LoadField_of(ir, k).field;
            fs->loaded_top |= field == _PyTRACE_FIELD_Thread_datastack_top;
            fs->loaded_limit |= field == _PyTRACE_FIELD_Thread_recursion_limit;
        }
        if (ins->op == _PyTRACE_OP_own_Close) {
            const _PyTraceIns *v = &ir->ins[_PyTraceV_own_Close_in(ir, ins).value];
            if (v->own == _PyTRACE_OWN_BORROWED) {
                return fail(msg, size, "%%%u: own.Close of a borrow", k);
            }
            if (v->own != _PyTRACE_OWN_UNCOUNTED && ins->snap == _PyTRACE_NO_SNAP) {
                return fail(msg, size, "%%%u: own.Close of a counted value needs a snapshot", k);
            }
        }
        if (runs_python(ins) && !fs->flushed) {
            return fail(msg, size, "%%%u: %s reads the frame with no trace.Flush before it",
                        k, info->name);
        }
        if (check_window(ir, k, msg, size) < 0) {
            return -1;
        }
        if (ins->op == _PyTRACE_OP_trace_Loop) {
            if (loop != UINT32_MAX) {
                return fail(msg, size, "%%%u: a second trace.Loop", k);
            }
            loop = k;
        }
        if (ins->op == _PyTRACE_OP_trace_Phi) {
            if (loop == UINT32_MAX || !(k == loop + 1 ||
                                        ir->ins[k - 1].op == _PyTRACE_OP_trace_Phi)) {
                return fail(msg, size, "%%%u: a phi not right after trace.Loop", k);
            }
            if (_PyTraceV_trace_Phi_in(ir, ins).entry >= loop) {
                return fail(msg, size, "%%%u: a phi's entry value is defined in the loop", k);
            }
        }
        if (ins->snap != _PyTRACE_NO_SNAP) {
            if (ins->snap >= ir->nsnaps) {
                return fail(msg, size, "%%%u: no snapshot %u", k, ins->snap);
            }
            const _PyTraceSnap *s = &ir->snaps[ins->snap];
            /* A flush stores words: the compiler boxes an unboxed home
             * before it (its rep's box), so the backend has no restore
             * action to run there */
            for (uint32_t h = 0; ins->op == _PyTRACE_OP_trace_Flush && h < s->nhomes; h++) {
                uint8_t restore = ir->homes[s->homes + h].restore;
                if (flush_stores(ir, k, s, &ir->homes[s->homes + h]) &&
                    restore != _PyTRACE_RESTORE_STORE && restore != _PyTRACE_RESTORE_DUP) {
                    return fail(msg, size, "%%%u: trace.Flush stores home s%u, which is "
                                "not a word", k, (unsigned)ir->homes[s->homes + h].slot);
                }
            }
            if (s->kind == _PyTRACE_SNAP_CONT &&
                (s->cont >= ir->nconts || s->nreleases != 0)) {
                return fail(msg, size, "%%%u: a continuation with no entry or with "
                            "releases", k);
            }
            /* A call's own result is defined at the call, which its
             * continuation follows */
            uint32_t at = is_call_ins(ins) ? k + 1 : k;
            _PyTraceUses it;
            _PyTraceUse r;
            _PyTraceUses_Snap(&it, ir, ins->snap);
            if (verify_frames(fs, ir, s, k, has_loop, msg, size) < 0) {
                return -1;
            }
            for (uint32_t i = 0; i < s->nframes; i++) {
                _PyTraceRef f = ir->frames[s->frames + i].frame;
                if (f != _PyTRACE_NO_REF) {
                    fs->last_snap[f] = ins->snap;
                }
            }
            while (_PyTraceUses_Next(&it, &r)) {
                switch (r.role) {
                    case _PyTRACE_USE_FRAME:
                        /* verify_frames */
                        break;
                    case _PyTRACE_USE_HOME:
                    case _PyTRACE_USE_COMMITTED:
                        if (verify_word(ir, r.value, k, msg, size, "home") < 0) {
                            return -1;
                        }
                        break;
                    case _PyTRACE_USE_RELEASE:
                        if (verify_word(ir, r.value, k, msg, size, "release") < 0) {
                            return -1;
                        }
                        if (ir->ins[r.value].own != _PyTRACE_OWN_OWNED) {
                            return fail(msg, size, "%%%u: release %%%u is not owned", k,
                                        r.value);
                        }
                        break;
                    default:
                        if (r.value >= at) {
                            return fail(msg, size, "%%%u: continuation value %%%u is not "
                                        "defined before it", k, r.value);
                        }
                }
            }
            if (check_committed(fs, ir, s) < 0) {
                return fail(msg, size, "%%%u: a committed home is not what the last "
                            "trace.Flush stored", k);
            }
        }
        if (info->dead_frame && retire(fs, ir, k, loop, has_loop, msg, size) < 0) {
            return -1;
        }
        flush_step(fs, ir, k);
    }
    if (loop == UINT32_MAX && ir->nins > 0) {
        uint16_t last = ir->ins[ir->nins - 1].op;
        if (last != _PyTRACE_OP_trace_Exit && last != _PyTRACE_OP_trace_Link &&
            last != _PyTRACE_OP_trace_Return) {
            return fail(msg, size, "a trace without a loop ends with an exit");
        }
    }
    if (ir->nins == 0) {
        return fail(msg, size, "an empty trace");
    }
    return _PyTraceIR_VerifyPassesDebug(ir, msg, size);
}


/* ---- The checks behind the passes (pass 7) ----------------------------- */

typedef struct {
    const _PyTraceIR *ir;
    uint32_t n;
    uint32_t loop;          // trace.Loop, or UINT32_MAX
    _PyTraceRoots roots;
    _PyTraceFacts facts;
    /* The writes, without those of Frame.slots that leave the homes a trace
     * reads by borrow: a home the trace reads by borrow is not one it
     * writes, and trace.Flush stores only those; Python that a call runs
     * writes a home only through f_locals, which parks the old value until
     * the frame's next poll (trace.PollGuard exits for it) and disturbs the
     * frame, which the guard after the call tests */
    _PyTraceWrites writes;
    uint8_t *live;          // an owner the trace holds
    uint8_t *counted;       // a live owner that is a counted word here
    uint8_t *guarded;       // bit 0: a guard proved it true; bit 1: false
    uint16_t *count;        // in a snapshot's check: how often it lists each owner
    /* The live counted owners, those among them that are owned loads of a
     * slot of a snapshot's frame (the counts that stay in their homes), and
     * the load that holds each home, by key; ambiguous: two live loads of
     * one home, so each snapshot enumerates its owners */
    uint32_t ncounted, nhomes;
    frame_keys fk;
    _PyTraceRef *slot_owner;
    int ambiguous;
    /* By key, what the frame's slot holds as far as the walk knows (the
     * value a trace.Flush or a store put there, or an owned load of it);
     * by instruction, the position after the retirement that spent the
     * owner, or 0 */
    _PyTraceRef *slot_value;
    uint32_t *spent_by;
    /* The owners that stop being counted words at each position (FACTS'
     * UncountedFrom), by position */
    uint32_t *uncount_at, *uncount;
    /* check_elided's summaries, by instruction: the first write after any
     * load its condition reads, for the loads before the loop and those in
     * it; summarized: 1 while its operands are summarized, 2 when done */
    uint32_t *dirty_pre, *dirty_post;
    uint8_t *summarized;
    /* elided_reads' walks: seen[v] == stamp once v is reached */
    uint32_t *seen;
    uint32_t stamp;
    _PyTraceRef *work;
    uint32_t work_cap;
    char *msg;
    size_t size;
} pass_check;

static int
push_work(pass_check *pc, uint32_t *n, _PyTraceRef v)
{
    if (*n == pc->work_cap) {
        uint32_t cap = pc->work_cap ? pc->work_cap * 2 : 64;
        _PyTraceRef *more = _PyTraceZone_Grow(pc->ir->zone, pc->work,
                                              (size_t)pc->work_cap * sizeof(_PyTraceRef),
                                              (size_t)cap * sizeof(_PyTraceRef));
        if (more == NULL) {
            return fail(pc->msg, pc->size, "out of memory");
        }
        pc->work = more;
        pc->work_cap = cap;
    }
    pc->work[(*n)++] = v;
    return 0;
}

/* The write that may reach access a after instruction from and before to,
 * or UINT32_MAX.  A value defined before the loop and used in it sees every
 * write of the loop's body, which runs again before the next use. */
static uint32_t
write_between(pass_check *pc, const _PyTraceAccess *a, uint32_t from, uint32_t to)
{
    return _PyTraceWrites_Between(&pc->writes, a, from, to, pc->loop, NULL);
}

/* The write that may reach heap load x (described by ma) after instruction
 * from and before to, or UINT32_MAX. */
static uint32_t
mem_write_between(pass_check *pc, const _PyTraceMemAccess *ma, uint32_t x,
                  uint32_t from, uint32_t to, uint32_t loop)
{
    if (ma->kind == _PyTRACE_MEMKIND_FIELD) {
        _PyTraceAccess a = _PyTraceIR_Access(pc->ir, x);
        return _PyTraceWrites_Between(&pc->writes, &a, from, to, loop, NULL);
    }
    if (ma->base < pc->ir->nins &&
        pc->ir->ins[ma->base].op == _PyTRACE_OP_trace_Slot) {
        return UINT32_MAX;
    }
    static const uint16_t item_fields[3] = {
        _PyTRACE_FIELD_List_items,
        _PyTRACE_FIELD_Tuple_items,
        _PyTRACE_FIELD_InlineValues_values,
    };
    uint32_t best = UINT32_MAX;
    for (int fi = 0; fi < 3; fi++) {
        _PyTraceAccess a = {item_fields[fi], ma->base, ma->base, -1};
        uint32_t w = _PyTraceWrites_Between(&pc->writes, &a, from, to, loop, NULL);
        if (w < best) {
            best = w;
        }
    }
    return best;
}

/* A use of v at instruction k: an interior borrow must not have been
 * overwritten */
static int
check_borrow(pass_check *pc, _PyTraceRef v, uint32_t k)
{
    v = _PyTraceRoots_Source(&pc->roots, v);
    const _PyTraceIns *ins = &pc->ir->ins[v];
    _PyTraceMemAccess ma;
    if (!_PyTraceIR_MemAccess(pc->ir, v, &ma) || ma.role != _PyTRACE_MEM_LOAD ||
        ins->rep != _PyTRACE_REP_WORD || ins->own != _PyTRACE_OWN_BORROWED) {
        return 0;
    }
    uint32_t w = mem_write_between(pc, &ma, v, v, k, pc->loop);
    if (w != UINT32_MAX) {
        /* A borrowed load proven uncounted (None, bool, inline int/float,
         * immortal) before the overwriting write cannot become dangling. */
        uint32_t u = _PyTraceFacts_UncountedFrom(&pc->facts, v);
        if (u <= w &&
            (pc->loop == UINT32_MAX || v >= pc->loop || k < pc->loop || u <= pc->loop)) {
            return 0;
        }
        const char *name = ma.kind == _PyTRACE_MEMKIND_FIELD
            ? _PyTrace_Fields[ma.field].name : _PyTrace_Ops[ins->op].name;
        return fail(pc->msg, pc->size,
                    "%%%u: the borrow %%%u of %s is used after %%%u writes it",
                    k, v, name, w);
    }
    return 0;
}

static int
owner(const _PyTraceIR *ir, _PyTraceRef v)
{
    return ir->ins[v].rep == _PyTRACE_REP_WORD && ir->ins[v].own == _PyTRACE_OWN_OWNED;
}

/* The home whose count owner v is, by key, if v is an owned load of a
 * slot of a snapshot's frame (any frame of the stack), which stays in the
 * frame until the trace writes the home (the dirty homes,
 * pycore_trace_ir.h); else -1 */
static int64_t
home_slot(const pass_check *pc, _PyTraceRef v)
{
    if (pc->ir->ins[v].op != _PyTRACE_OP_obj_LoadField) {
        return -1;
    }
    return field_key(&pc->fk, pc->ir, v);
}

/* Whether owner v is the count of a home that snapshot s leaves alone */
static int
home_keeps(const pass_check *pc, const _PyTraceSnap *s, _PyTraceRef v)
{
    int64_t key = home_slot(pc, v);
    if (key < 0) {
        return 0;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        if (home_key(&pc->fk, pc->ir, s, &pc->ir->homes[s->homes + h]) == key) {
            return 0;
        }
    }
    return 1;
}

/* Owner v stops counting among the counted owners: spent, or no longer a
 * counted word */
static void
uncount(pass_check *pc, _PyTraceRef v)
{
    if (!pc->counted[v]) {
        return;
    }
    pc->counted[v] = 0;
    pc->ncounted--;
    if (home_slot(pc, v) >= 0) {
        pc->nhomes--;
    }
}

/* Instruction k's owner, which the trace holds from k on */
static void
hold(pass_check *pc, uint32_t k)
{
    pc->live[k] = 1;
    /* It is checked from position k + 1 on */
    if (_PyTraceFacts_UncountedFrom(&pc->facts, k) <= k + 1) {
        return;
    }
    pc->counted[k] = 1;
    pc->ncounted++;
    int64_t slot = home_slot(pc, k);
    if (slot >= 0) {
        _PyTraceRef old = pc->slot_owner[slot];
        if (old != _PyTRACE_NO_REF && pc->counted[old]) {
            pc->ambiguous = 1;
        }
        pc->slot_owner[slot] = (_PyTraceRef)k;
        pc->nhomes++;
    }
}

/* The snapshot check's enumeration of every owner held, for the error it
 * names (or for every snapshot when two loads hold one slot) */
static int
check_held(pass_check *pc, uint32_t k, const _PyTraceSnap *s)
{
    const _PyTraceIR *ir = pc->ir;
    for (uint32_t v = 0; v < k; v++) {
        _PyTrace_Work.steps++;
        if (pc->counted[v] && pc->count[v] != 1 && !(pc->count[v] == 0 && home_keeps(pc, s, v))) {
            return fail(pc->msg, pc->size, pc->count[v] ? "%%%u: snapshot %u writes the owner "
                        "%%%u twice" : "%%%u: snapshot %u loses the owner %%%u",
                        k, ir->ins[k].snap, v);
        }
    }
    return 0;
}

/* The snapshot of instruction k, after its operands are spent and before
 * its result: every owner the trace holds is written once, as a home or a
 * release, or stays in its home; nothing else that owns is written.  The
 * check costs the snapshot's references: the owners it does not list are
 * counted, not enumerated. */
static int
check_snapshot(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    uint16_t snap = ir->ins[k].snap;
    const _PyTraceSnap *s = &ir->snaps[snap];
    _PyTraceUses it;
    _PyTraceUse r;
    int rc = 0;
    uint32_t listed = 0, listed_homes = 0;
    int twice = 0;
    /* A home holds its owner whether the exit stores it (dirty) or the
     * frame's slot already holds it (committed by a trace.Flush); a release
     * is closed by the exit */
    _PyTraceUses_Snap(&it, ir, snap);
    while (rc == 0 && _PyTraceUses_Next(&it, &r)) {
        int home = r.role == _PyTRACE_USE_HOME || r.role == _PyTRACE_USE_COMMITTED;
        if (!home && r.role != _PyTRACE_USE_RELEASE) {
            continue;
        }
        if (home && check_borrow(pc, r.value, k) < 0) {
            return -1;
        }
        if (!owner(ir, r.value) || _PyTraceFacts_Uncounted(&pc->facts, r.value, k)) {
            continue;
        }
        /* A home stored counted takes no owner: the owner is held there */
        if (r.role == _PyTRACE_USE_HOME &&
            ir->homes[s->homes + r.index].restore == _PyTRACE_RESTORE_DUP) {
            if (!pc->live[r.value]) {
                rc = fail(pc->msg, pc->size, "%%%u: snapshot %u counts %%%u, an owner the "
                          "trace no longer holds", k, snap, r.value);
            }
            continue;
        }
        if (!pc->live[r.value]) {
            rc = fail(pc->msg, pc->size, "%%%u: snapshot %u writes %%%u, an owner the trace "
                      "no longer holds", k, snap, r.value);
        }
        if (++pc->count[r.value] == 1) {
            listed += pc->counted[r.value];
            listed_homes += pc->counted[r.value] && home_slot(pc, r.value) >= 0;
        }
        else {
            twice = 1;
        }
    }
    /* A continuation's template disposes of the owners it captures (and of
     * its payload) that no home holds */
    _PyTraceUses_Snap(&it, ir, snap);
    while (rc == 0 && _PyTraceUses_Next(&it, &r)) {
        if ((r.role == _PyTRACE_USE_PAYLOAD || r.role == _PyTRACE_USE_CAPTURE) &&
            r.value < k && owner(ir, r.value) &&
            pc->live[r.value] && pc->count[r.value] == 0) {
            pc->count[r.value] = 1;
            listed += pc->counted[r.value];
            listed_homes += pc->counted[r.value] && home_slot(pc, r.value) >= 0;
        }
    }
    if (rc == 0) {
        /* Every counted owner it does not list is a home's count, and no
         * home it writes is one of them */
        int ok = !twice && !pc->ambiguous && pc->ncounted - listed == pc->nhomes - listed_homes;
        for (uint32_t h = 0; ok && h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            int64_t key = home_key(&pc->fk, ir, s, home);
            _PyTraceRef o = key >= 0 ? pc->slot_owner[key] : _PyTRACE_NO_REF;
            ok = o == _PyTRACE_NO_REF || !pc->counted[o] || pc->count[o] != 0;
        }
        if (!ok) {
            rc = check_held(pc, k, s);
        }
    }
    _PyTraceUses_Snap(&it, ir, snap);
    while (_PyTraceUses_Next(&it, &r)) {
        pc->count[r.value] = 0;
    }
    return rc;
}

/* The summaries of the loads that cond reads, through operands but not
 * through phis: for those before the loop and those in it, the first write
 * after the load that may reach it.  Each instruction is summarized once
 * for the whole trace. */
static int
summarize(pass_check *pc, _PyTraceRef cond)
{
    const _PyTraceIR *ir = pc->ir;
    if (pc->summarized[cond] == 2) {
        return 0;
    }
    uint32_t n = 0;
    if (push_work(pc, &n, cond) < 0) {
        return -1;
    }
    while (n > 0) {
        _PyTraceRef x = pc->work[n - 1];
        const _PyTraceIns *ins = &ir->ins[x];
        int stop = _PyTraceIR_ElidedWalkStop(ins);
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
        _PyTrace_Work.steps++;
        if (pc->summarized[x] == 0) {
            pc->summarized[x] = 1;
            for (int i = 0; !stop && i < ins->nargs; i++) {
                if (pc->summarized[args[i]] == 0 && push_work(pc, &n, args[i]) < 0) {
                    return -1;
                }
            }
            continue;
        }
        n--;
        if (pc->summarized[x] == 2) {
            continue;
        }
        uint32_t pre = UINT32_MAX, post = UINT32_MAX;
        _PyTraceMemAccess ma;
        if (_PyTraceIR_MemAccess(ir, x, &ma) && ma.role == _PyTRACE_MEM_LOAD) {
            uint32_t w = mem_write_between(pc, &ma, x, x, UINT32_MAX, UINT32_MAX);
            if (x < pc->loop) {
                pre = w;
            }
            else {
                post = w;
            }
        }
        for (int i = 0; !stop && i < ins->nargs; i++) {
            pre = pc->dirty_pre[args[i]] < pre ? pc->dirty_pre[args[i]] : pre;
            post = pc->dirty_post[args[i]] < post ? pc->dirty_post[args[i]] : post;
        }
        pc->dirty_pre[x] = pre;
        pc->dirty_post[x] = post;
        pc->summarized[x] = 2;
    }
    return 0;
}

/* The loads that the elided guard before instruction k re-reads, none of
 * which a write may reach before k.  The summaries are of every load behind
 * cond; this walk, which runs only where they find a write, stops at k's
 * operands: the guard is the check of k's template on them, which the
 * emitter found computed before, and a value k takes is its input, whose
 * loads the template does not repeat (a loop's index read from a range
 * iterator that the loop then advances) */
static int
elided_reads(pass_check *pc, _PyTraceRef cond, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    uint32_t n = 0;
    if (++pc->stamp == 0) {
        memset(pc->seen, 0, (ir->nins + 1) * sizeof(uint32_t));
        pc->stamp = 1;
    }
    if (k < ir->nins) {
        const _PyTraceIns *at = &ir->ins[k];
        const _PyTraceRef *operands = _PyTraceIR_Operands(ir, at);
        for (int i = 0; i < at->nargs; i++) {
            pc->seen[operands[i]] = pc->stamp;
        }
    }
    if (pc->seen[cond] == pc->stamp) {
        return 0;
    }
    pc->seen[cond] = pc->stamp;
    if (push_work(pc, &n, cond) < 0) {
        return -1;
    }
    while (n > 0) {
        _PyTraceRef x = pc->work[--n];
        const _PyTraceIns *ins = &ir->ins[x];
        _PyTraceMemAccess ma;
        if (_PyTraceIR_MemAccess(ir, x, &ma) && ma.role == _PyTRACE_MEM_LOAD) {
            uint32_t w = mem_write_between(pc, &ma, x, x, k, pc->loop);
            if (w != UINT32_MAX) {
                const char *name = ma.kind == _PyTRACE_MEMKIND_FIELD
                    ? _PyTrace_Fields[ma.field].name : _PyTrace_Ops[ins->op].name;
                return fail(pc->msg, pc->size, "%%%u: the elided guard on %%%u reads %%%u "
                            "of %s, which %%%u writes before it", k, cond, x, name, w);
            }
        }
        if (_PyTraceIR_ElidedWalkStop(ins)) {
            continue;
        }
        const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            _PyTrace_Work.steps++;
            if (pc->seen[args[i]] != pc->stamp) {
                pc->seen[args[i]] = pc->stamp;
                if (push_work(pc, &n, args[i]) < 0) {
                    return -1;
                }
            }
        }
    }
    return 0;
}

/* The guard on cond that the optimizer removed before instruction k: an
 * earlier guard, a test whose facts FACTS proves, or a constant proves
 * it, and none of the loads it reads has been overwritten since */
static int
check_elided(pass_check *pc, const _PyTraceElided *e, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    _PyTraceRef cond = e->cond;
    if (cond >= k) {
        return fail(pc->msg, pc->size, "%%%u: the elided guard's %%%u is defined after it",
                    k, cond);
    }
    const _PyTraceIns *c = &ir->ins[cond];
    if (c->op == _PyTRACE_OP_trace_Const) {
        if ((_PyTraceV_trace_Const_in(ir, c).value != 0) != e->want) {
            return fail(pc->msg, pc->size, "%%%u: an elided guard fails: %%%u is constant",
                        k, cond);
        }
        return 0;
    }
    int proved = (pc->guarded[cond] >> (e->want ? 0 : 1)) & 1;
    if (!proved && !(e->want && _PyTraceFacts_Test(&pc->facts, cond, k) == 1)) {
        return fail(pc->msg, pc->size, "%%%u: nothing proves the elided guard on %%%u",
                    k, cond);
    }
    if (summarize(pc, cond) < 0) {
        return -1;
    }
    /* A load before the loop that the guard reads in it sees every write of
     * the body */
    int wraps = pc->loop != UINT32_MAX && k >= pc->loop;
    int holds = wraps ? pc->dirty_pre[cond] == UINT32_MAX && pc->dirty_post[cond] >= k
                      : pc->dirty_pre[cond] >= k && pc->dirty_post[cond] >= k;
    return holds ? 0 : elided_reads(pc, cond, k);
}

/* The witnesses of row k (_PyTraceDep, from deps[*d] on): one for each of
 * its witnessed requirements, each a check before it that still holds
 * there, which check_elided proves.  Advances *d past them. */
static int
check_witnesses(pass_check *pc, uint32_t k, uint32_t *d)
{
    const _PyTraceIR *ir = pc->ir;
    int have = 0;
    for (; *d < ir->ndeps && ir->deps[*d].at == k; (*d)++) {
        const _PyTraceDep *dep = &ir->deps[*d];
        if (dep->by == _PyTRACE_NO_REF) {
            return fail(pc->msg, pc->size, "%%%u: %s lost the check that witnesses its "
                        "requirement", k, _PyTrace_Ops[ir->ins[k].op].name);
        }
        _PyTraceElided e = {k, dep->by, dep->want};
        if (check_elided(pc, &e, k) < 0) {
            return -1;
        }
        have++;
    }
    int want = ir->kernel ? 0 : _PyTrace_Ops[ir->ins[k].op].nwitness;
    if (have < want) {
        return fail(pc->msg, pc->size, "%%%u: %s has %d witnesses of its %d witnessed "
                    "requirements", k, _PyTrace_Ops[ir->ins[k].op].name, have, want);
    }
    return 0;
}

/* A required fact of a home that row k takes by address (push_plan's
 * callable): the fact holds of what the slot holds there.  The address is
 * obj.AddressAt of the frame's Frame.slots and a constant offset. */
static int
check_home_requires(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
    for (int i = 0; i < info->nrequires; i++) {
        if (!info->requires[i].home || ir->kernel) {
            continue;
        }
        _PyTraceRef a = args[info->requires[i].arg];
        _PyTraceRef v = _PyTRACE_NO_REF;
        if (a < k && ir->ins[a].op == _PyTRACE_OP_obj_AddressAt) {
            _PyTraceV_obj_AddressAt at = _PyTraceV_obj_AddressAt_of(ir, a);
            const _PyTraceIns *base = &ir->ins[at.obj];
            const _PyTraceIns *off = &ir->ins[at.offset];
            if (base->op == _PyTRACE_OP_obj_LoadField && base->field == _PyTRACE_FIELD_Frame_slots &&
                off->op == _PyTRACE_OP_trace_Const) {
                int64_t key = frame_key(&pc->fk, ir, _PyTraceV_obj_LoadField_of(ir, at.obj).obj,
                                        _PyTraceV_trace_Const_in(ir, off).value /
                                        (int64_t)sizeof(PyValue));
                v = key < 0 ? _PyTRACE_NO_REF : pc->slot_value[key];
            }
        }
        int fact = info->requires[i].fact;
        int proved = v != _PyTRACE_NO_REF &&
                     (fact == _PyTRACE_FACT_EXACT
                      ? _PyTraceFacts_Type(&pc->facts, v, k) == info->requires[i].type
                      : _PyTraceFacts_Has(&pc->facts, v, _PyTRACE_FACT_BIT(fact), k));
        if (!proved) {
            return fail(pc->msg, pc->size, "%%%u: %s needs %s of the home it takes by "
                        "address, which nothing before it proves", k, info->name,
                        _PyTrace_Facts[fact].name);
        }
    }
    return 0;
}

/* What instruction k puts in the slots of the frames: a trace.Flush the
 * dirty homes it stores, a store of a frame slot its value, an owned load
 * of one its own count, which stays there */
static void
track_slots(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    if (ins->op == _PyTRACE_OP_trace_Flush) {
        const _PyTraceSnap *s = &ir->snaps[ins->snap];
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            int64_t key = home_key(&pc->fk, ir, s, home);
            if (key >= 0 && flush_stores(ir, k, s, home)) {
                pc->slot_value[key] = home->value;
            }
        }
        return;
    }
    int64_t key = field_key(&pc->fk, ir, k);
    if (key < 0) {
        return;
    }
    if (ins->op == _PyTRACE_OP_obj_StoreField) {
        pc->slot_value[key] = _PyTraceV_obj_StoreField_of(ir, k).value;
    }
    else if (ins->op == _PyTRACE_OP_obj_InitField) {
        pc->slot_value[key] = _PyTraceV_obj_InitField_of(ir, k).value;
    }
    else if (owner(ir, k)) {
        pc->slot_value[key] = (_PyTraceRef)k;
    }
}

/* The retirement at k closes every owner in its frame's slots: each one
 * the trace holds there is spent, as a Close spends (the verifier proves
 * that no dirty owner home of the frame is left, and that nothing names
 * the frame after it) */
static void
retire_owners(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    _PyTraceRef f = _PyTraceIR_Operands(ir, ins)[_PyTrace_Ops[ins->op].dead_frame - 1];
    if (pc->fk.base[f] == UINT32_MAX) {
        return;
    }
    for (uint32_t i = 0; i < pc->fk.size[f]; i++) {
        _PyTraceRef v = pc->slot_value[pc->fk.base[f] + i];
        if (v != _PyTRACE_NO_REF && owner(ir, v) && pc->live[v]) {
            pc->live[v] = 0;
            uncount(pc, v);
            pc->spent_by[v] = k + 1;
        }
    }
}

/* A binder at k (push_plan: a row whose first case is the frame it bound a
 * call's operands into, which it read through the caller's frame) moves the
 * call's temporaries, the callable's home and the operands that are not
 * locals, into the frame it pushed: the owners the trace holds in those
 * slots are spent.  The caller and its call word are the innermost frame of
 * the binder's snapshot. */
static void
binder_owners(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    if (ins->snap == _PyTRACE_NO_SNAP) {
        return;
    }
    const _PyTraceSnap *s = &ir->snaps[ins->snap];
    if (s->nframes == 0) {
        return;
    }
    const _PyTraceSnapFrame *f = &ir->frames[s->frames + s->nframes - 1];
    uint16_t code = ir->lframes[f->lframe].code;
    if (code >= ir->ncodes) {
        return;
    }
    const _PyIRWord *head = &((PyCodeObject *)ir->codes[code])->_co_exec->words[f->word];
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = -1; i < n; i++) {
        if (i < 0 ? (head[0] & IR_F_LOCAL_B) != 0 : _PyIR_CallOperandIsLocal(head, i)) {
            continue;
        }
        int64_t key = frame_key(&pc->fk, ir, f->frame,
                                i < 0 ? (int64_t)IR_B(head[0]) : _PyIR_CallOperand(head, i));
        _PyTraceRef v = key < 0 ? _PyTRACE_NO_REF : pc->slot_value[key];
        if (v != _PyTRACE_NO_REF && owner(ir, v) && pc->live[v]) {
            pc->live[v] = 0;
            uncount(pc, v);
        }
    }
}

/* own.ReleaseCallable at k closes the owner that the trace holds in the
 * call's callable home, a slot of the frame at the address operand
 * (obj.AddressAt of the frame's slots at the slot's offset): it is spent as
 * a Close spends it */
static void
release_callable_owner(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    _PyTraceV_own_ReleaseCallable r = _PyTraceV_own_ReleaseCallable_of(ir, k);
    const _PyTraceIns *home = &ir->ins[r.fn];
    if (home->op != _PyTRACE_OP_obj_AddressAt) {
        return;
    }
    _PyTraceV_obj_AddressAt at = _PyTraceV_obj_AddressAt_in(ir, home);
    if (ir->ins[at.offset].op != _PyTRACE_OP_trace_Const) {
        return;
    }
    int64_t key = frame_key(&pc->fk, ir, r.f,
                            _PyTraceV_trace_Const_of(ir, at.offset).value / (int64_t)sizeof(PyValue));
    _PyTraceRef v = key < 0 ? _PyTRACE_NO_REF : pc->slot_value[key];
    if (v != _PyTRACE_NO_REF && owner(ir, v) && pc->live[v]) {
        pc->live[v] = 0;
        uncount(pc, v);
        pc->spent_by[v] = k + 1;
    }
}

/* A store whose keeper names the load its old owner is (trace_mem.c):
 * the keeper is a load of the same access that takes no count, and no
 * write between it and the store may reach the access, so the field still
 * holds the load's word */
static int
check_old_value(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    if (ins->op != _PyTRACE_OP_obj_StoreField || ins->keeper == _PyTRACE_NO_REF ||
        ins->own != _PyTRACE_OWN_OWNED) {
        return 0;
    }
    _PyTraceRef v = ins->keeper;
    const _PyTraceIns *load = &ir->ins[v];
    if (v < k && load->op == _PyTRACE_OP_obj_LoadField && load->rep == _PyTRACE_REP_WORD &&
        load->own != _PyTRACE_OWN_OWNED && ins->rep == _PyTRACE_REP_WORD) {
        _PyTraceAccess a = _PyTraceIR_Access(ir, v), b = _PyTraceIR_Access(ir, k);
        if (a.field == b.field && a.obj == b.obj && a.index == b.index && a.at == b.at &&
            write_between(pc, &a, v, k) == UINT32_MAX) {
            return 0;
        }
    }
    return fail(pc->msg, pc->size, "%%%u: the store's old owner claims the word of %%%u, "
                "which is no load of its access", k, v);
}

static int
check_pass_ins(pass_check *pc, uint32_t k)
{
    const _PyTraceIR *ir = pc->ir;
    const _PyTraceIns *ins = &ir->ins[k];
    int phi = ins->op == _PyTRACE_OP_trace_Phi;
    if (check_old_value(pc, k) < 0) {
        return -1;
    }
    /* The owners that stop being counted words here */
    for (uint32_t i = pc->uncount_at[k]; i < pc->uncount_at[k + 1]; i++) {
        uncount(pc, pc->uncount[i]);
    }
    _PyTraceUses it;
    _PyTraceUse u;
    _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_OPERANDS);
    while (_PyTraceUses_Next(&it, &u)) {
        /* A phi's backedge value is checked at the backedge */
        if (phi && u.index == 1) {
            continue;
        }
        if (u.role == _PyTRACE_USE_KEEPER && u.value >= k) {
            return fail(pc->msg, pc->size, "%%%u: keeper %%%u is not defined before it",
                        k, (unsigned)u.value);
        }
        if (check_borrow(pc, u.value, k) < 0) {
            return -1;
        }
        if (pc->spent_by[u.value]) {
            return fail(pc->msg, pc->size, "%%%u: %s uses %%%u, which the retirement at "
                        "%%%u closed", k, _PyTrace_Ops[ins->op].name, u.value,
                        pc->spent_by[u.value] - 1);
        }
    }
    /* A phi takes its entry value's owner at the header */
    _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_OPERANDS);
    while (_PyTraceUses_Next(&it, &u)) {
        _PyTraceRef v = u.value;
        if (u.role != _PyTRACE_USE_ARG || (phi && u.index == 1) || !u.takes || !owner(ir, v)) {
            continue;
        }
        int uncounted = _PyTraceFacts_Uncounted(&pc->facts, v, k);
        if (!phi && pc->loop != UINT32_MAX && v < pc->loop && k > pc->loop && !uncounted) {
            return fail(pc->msg, pc->size, "%%%u: %s takes the owner %%%u, defined before "
                        "the loop, on every iteration", k, _PyTrace_Ops[ins->op].name, v);
        }
        if (pc->live[v]) {
            pc->live[v] = 0;
            uncount(pc, v);
        }
        else if (!uncounted) {
            return fail(pc->msg, pc->size, "%%%u: %s takes the owner %%%u, which the trace "
                        "no longer holds", k, _PyTrace_Ops[ins->op].name, v);
        }
    }
    if (_PyTrace_Ops[ins->op].dead_frame) {
        retire_owners(pc, k);
    }
    if (ins->op == _PyTRACE_OP_own_ReleaseCallable) {
        release_callable_owner(pc, k);
    }
    /* A binder's snapshot is its failure's, where it has closed the
     * temporaries it took (a continuation, which keeps the committed homes) */
    if (ins->snap != _PyTRACE_NO_SNAP && check_snapshot(pc, k) < 0) {
        return -1;
    }
    if (_PyTrace_Ops[ins->op].new_frame && _PyTrace_Ops[ins->op].frame_args) {
        binder_owners(pc, k);
    }
    if (owner(ir, k)) {
        hold(pc, k);
    }
    track_slots(pc, k);
    if (ins->op == _PyTRACE_OP_trace_Guard) {
        _PyTraceRef cond = _PyTraceV_trace_Guard_in(ir, ins).cond;
        const _PyTraceIns *c = &ir->ins[cond];
        pc->guarded[cond] |= 1;
        /* A guard that b is false tests arith.Eq(b, 0) */
        if (c->op == _PyTRACE_OP_arith_Eq) {
            _PyTraceV_arith_Eq eq = _PyTraceV_arith_Eq_in(ir, c);
            if (ir->ins[eq.b].op == _PyTRACE_OP_trace_Const &&
                _PyTraceV_trace_Const_of(ir, eq.b).value == 0 &&
                ir->ins[eq.a].rep == _PyTRACE_REP_BOOL) {
                pc->guarded[eq.a] |= 2;
            }
        }
    }
    return 0;
}

/* At the backedge the owners the body made and still holds are its phis'
 * back values; an owner from before the loop that it still holds is held
 * round the loop */
static int
check_backedge(pass_check *pc)
{
    const _PyTraceIR *ir = pc->ir;
    uint32_t end = ir->nins;
    for (uint32_t p = pc->loop + 1; p < end && ir->ins[p].op == _PyTRACE_OP_trace_Phi; p++) {
        _PyTraceRef back = _PyTraceV_trace_Phi_of(ir, p).back;
        if (check_borrow(pc, back, end) < 0) {
            return -1;
        }
        if (!owner(ir, back) || _PyTraceFacts_Uncounted(&pc->facts, back, end)) {
            continue;
        }
        if (!pc->live[back] || back < pc->loop) {
            return fail(pc->msg, pc->size, "the phi %%%u carries %%%u, an owner the body "
                        "does not hold", p, back);
        }
        pc->live[back] = 0;
    }
    for (uint32_t v = pc->loop + 1; v < end; v++) {
        if (pc->live[v] && !_PyTraceFacts_Uncounted(&pc->facts, v, end)) {
            return fail(pc->msg, pc->size, "the owner %%%u is neither spent nor carried "
                        "round the loop", v);
        }
    }
    return 0;
}

/* The owners by the position at which they stop being counted words */
static int
bucket_uncounted(pass_check *pc)
{
    const _PyTraceIR *ir = pc->ir;
    uint32_t n = pc->n;
    pc->uncount_at = _PyTraceZone_Alloc(ir->zone, (n + 2) * sizeof(uint32_t));
    if (pc->uncount_at == NULL) {
        return -1;
    }
    for (uint32_t v = 0; v < n; v++) {
        if (owner(ir, v)) {
            uint32_t from = _PyTraceFacts_UncountedFrom(&pc->facts, v);
            if (from < n) {
                pc->uncount_at[from + 1]++;
            }
        }
    }
    for (uint32_t p = 0; p <= n; p++) {
        pc->uncount_at[p + 1] += pc->uncount_at[p];
    }
    pc->uncount = _PyTraceZone_Alloc(ir->zone, (pc->uncount_at[n + 1] + 1) * sizeof(uint32_t));
    if (pc->uncount == NULL) {
        return -1;
    }
    for (uint32_t v = 0; v < n; v++) {
        if (owner(ir, v)) {
            uint32_t from = _PyTraceFacts_UncountedFrom(&pc->facts, v);
            if (from < n) {
                pc->uncount[pc->uncount_at[from]++] = v;
            }
        }
    }
    for (uint32_t p = n + 1; p > 0; p--) {
        pc->uncount_at[p] = pc->uncount_at[p - 1];
    }
    pc->uncount_at[0] = 0;
    return 0;
}

int
_PyTraceIR_VerifyPasses(const _PyTraceIR *ir, char *msg, size_t size)
{
    pass_check pc = {.ir = ir, .n = ir->nins, .loop = UINT32_MAX, .msg = msg, .size = size};
    uint32_t n = ir->nins;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        if (ir->ins[k].op == _PyTRACE_OP_trace_Loop) {
            pc.loop = k;
        }
    }
    _PyTraceRoots_Begin(&pc.roots, ir);
    _PyTraceWrites_Begin(&pc.writes, ir, &pc.roots, 1);
    _PyTraceZone *zone = ir->zone;
    pc.live = _PyTraceZone_Alloc(zone, n + 1);
    pc.counted = _PyTraceZone_Alloc(zone, n + 1);
    pc.guarded = _PyTraceZone_Alloc(zone, n + 1);
    pc.summarized = _PyTraceZone_Alloc(zone, n + 1);
    pc.seen = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    pc.count = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint16_t));
    pc.dirty_pre = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    pc.dirty_post = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    if (frame_keys_build(&pc.fk, ir) == 0) {
        pc.slot_owner = _PyTraceZone_Alloc(zone, (pc.fk.total + 1) * sizeof(_PyTraceRef));
        pc.slot_value = _PyTraceZone_Alloc(zone, (pc.fk.total + 1) * sizeof(_PyTraceRef));
    }
    pc.spent_by = _PyTraceZone_Alloc(zone, (n + 1) * sizeof(uint32_t));
    if (pc.live == NULL || pc.counted == NULL || pc.guarded == NULL || pc.summarized == NULL ||
        pc.seen == NULL ||
        pc.count == NULL || pc.dirty_pre == NULL || pc.dirty_post == NULL ||
        pc.slot_owner == NULL || pc.slot_value == NULL || pc.spent_by == NULL ||
        _PyTraceRoots_Build(&pc.roots, ir) < 0 ||
        _PyTraceFacts_Build(&pc.facts, ir) < 0 ||
        _PyTraceWrites_Build(&pc.writes, ir, &pc.roots, 1) < 0 ||
        bucket_uncounted(&pc) < 0) {
        return fail(msg, size, "out of memory");
    }
    /* The facts the trace relies on are proven from the trace alone */
    if (_PyTraceFacts_Verify(&pc.facts, msg, size) < 0) {
        return -1;
    }
    memset(pc.slot_owner, 0xFF, (pc.fk.total + 1) * sizeof(_PyTraceRef));
    memset(pc.slot_value, 0xFF, (pc.fk.total + 1) * sizeof(_PyTraceRef));
    uint32_t e = 0, d = 0;
    for (uint32_t k = 0; k < n; k++) {
        _PyTrace_Work.steps++;
        for (; e < ir->nelided && ir->elided[e].at <= k; e++) {
            if (check_elided(&pc, &ir->elided[e], k) < 0) {
                return -1;
            }
        }
        if (d < ir->ndeps && ir->deps[d].at < k) {
            return fail(msg, size, "%%%u: a witness out of order", ir->deps[d].at);
        }
        if (check_witnesses(&pc, k, &d) < 0 || check_home_requires(&pc, k) < 0) {
            return -1;
        }
        if (check_pass_ins(&pc, k) < 0) {
            return -1;
        }
    }
    for (; e < ir->nelided; e++) {
        if (check_elided(&pc, &ir->elided[e], n) < 0) {
            return -1;
        }
    }
    if (pc.loop != UINT32_MAX && check_backedge(&pc) < 0) {
        return -1;
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
