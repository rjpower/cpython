/*
 * Shared SSA IR structural verification, frame-slot key indexing
 * (_PyJitFrameKeys_Build), and call-word lookup implementing ir/api/jit_ir.h.
 *
 * Validates block-structured and linear IR invariants against _PyJit_Ops
 * (op/field bounds, SSA operand dominance, rep compatibility, snapshot
 * validity, frame retirement, trace.Flush windows, and committed homes) in
 * linear time and fails closed with a diagnostic message on violation.
 *
 * Value-fact verification lives in ir/facts.c; trace-pass ownership,
 * borrow, and elided-guard checks live in trace/passes/verify.c.
 */

#include "Python.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_code.h"            // _PyCode_GetExec()
#include "pycore_finalizer_queue.h" // _PY_FINALIZERS_PENDING_BIT
#include "pycore_ir.h"              // _PyCode_IR(), IR_HANDLER()
#include "pycore_lock.h"            // PyMutex
#include "jit_facts.h"              // _PyJitFacts_Build(), _PyJitFacts_CheckOperands()
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_template.h"           // template_of()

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

int
_PyJitIR_IsCallWord(PyCodeObject *code, uint32_t word)
{
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL || word >= exec->nwords) {
        PyErr_Clear();
        return 0;
    }
    const _PyJitTpl *tpl = template_of(IR_HANDLER(exec->words[word]));
    return tpl != NULL && tpl->enters;
}

/* ---- Frame-slot key indexing ---- */

/* The slots of logical frame lframe's code, or 0 if the trace lists no
 * such frame or code (a hand-built trace). */
static uint32_t
lframe_slots(const _PyJitIR *ir, uint16_t lframe)
{
    if (lframe >= ir->nlframes || ir->lframes[lframe].code >= ir->ncodes) {
        return 0;
    }
    return _PyCode_IR((PyCodeObject *)ir->codes[ir->lframes[lframe].code])->nslots;
}

static void
grow_frame(_PyJitFrameKeys *fk, _PyJitRef v, uint32_t slots)
{
    if (slots > fk->size[v]) {
        fk->size[v] = slots;
    }
}

/* Whether instruction k loads or stores a constant slot of a frame
 * (frame.LoadSlot / frame.WriteSlot of frame). */
static int
frame_slot_of(const _PyJitIR *ir, uint32_t k, _PyJitRef *obj, int64_t *at)
{
    const _PyJitIns *ins = &ir->ins[k];
    _PyJitRef index;
    /* The verifier refuses a field op of the wrong arity, after this walk. */
    if (ins->op >= _PyJIT_OP_COUNT ||
        ins->nargs < _PyJit_Ops[ins->op].nargs ||
        ins->nargs > _PyJit_Ops[ins->op].nargs + 1) {
        return 0;
    }
    if (ins->op == _PyJIT_OP_frame_LoadSlot &&
        ins->field == _PyJIT_FIELD_Frame_slots) {
        _PyJitV_frame_LoadSlot v = _PyJitV_frame_LoadSlot_of(ir, k);
        *obj = v.frame, *at = v.slot, index = v.index;
    }
    else if (ins->op == _PyJIT_OP_frame_WriteSlot &&
             ins->field == _PyJIT_FIELD_Frame_slots) {
        _PyJitV_frame_WriteSlot v = _PyJitV_frame_WriteSlot_of(ir, k);
        *obj = v.frame, *at = v.slot, index = v.index;
    }
    else {
        return 0;
    }
    return index == _PyJIT_NO_REF && *obj < ir->nins && *at >= 0;
}

int
_PyJitFrameKeys_Build(_PyJitFrameKeys *fk, const _PyJitIR *ir)
{
    uint32_t n = ir->nins;
    fk->total = 0;
    fk->kernel_slots = 0;
    fk->base = _PyJitZone_Alloc(ir->zone, (n + 1) * sizeof(uint32_t));
    fk->size = _PyJitZone_Alloc(ir->zone, (n + 1) * sizeof(uint32_t));
    if (fk->base == NULL || fk->size == NULL) {
        return -1;
    }
    memset(fk->base, 0xFF, (n + 1) * sizeof(uint32_t));
    /* Mark (base 0) and size the frame values the snapshots name. */
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        const _PyJitSnap *s = &ir->snaps[i];
        for (uint32_t f = 0; f < s->nframes; f++) {
            const _PyJitSnapFrame *frame = &ir->frames[s->frames + f];
            if (frame->frame < n) {
                fk->base[frame->frame] = 0;
                grow_frame(fk, frame->frame, lframe_slots(ir, frame->lframe));
            }
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            _PyJitRef v = home->frame < s->nframes
                            ? ir->frames[s->frames + home->frame].frame : _PyJIT_NO_REF;
            if (v < n) {
                grow_frame(fk, v, home->slot + 1u);
            }
            else if (s->nframes == 0 && home->slot + 1u > fk->kernel_slots) {
                fk->kernel_slots = home->slot + 1u;
            }
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        _PyJitRef obj;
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

int64_t
_PyJitFrameKeys_Key(const _PyJitFrameKeys *fk, const _PyJitIR *ir,
                    _PyJitRef v, int64_t slot)
{
    if (v >= ir->nins || fk->base[v] == UINT32_MAX || slot < 0 || slot >= fk->size[v]) {
        return -1;
    }
    return (int64_t)fk->base[v] + slot;
}

int64_t
_PyJitFrameKeys_HomeKey(const _PyJitFrameKeys *fk, const _PyJitIR *ir,
                        const _PyJitSnap *s, const _PyJitHome *home)
{
    if (s->nframes == 0) {
        return home->frame == 0 && home->slot < fk->kernel_slots ? home->slot : -1;
    }
    if (home->frame >= s->nframes) {
        return -1;
    }
    return _PyJitFrameKeys_Key(fk, ir, ir->frames[s->frames + home->frame].frame, home->slot);
}

int64_t
_PyJitFrameKeys_FieldKey(const _PyJitFrameKeys *fk, const _PyJitIR *ir,
                         uint32_t k)
{
    _PyJitRef obj;
    int64_t at;
    return frame_slot_of(ir, k, &obj, &at) ? _PyJitFrameKeys_Key(fk, ir, obj, at) : -1;
}

/* ---- Snapshot, frame, and flush verification helpers ---- */

/* Whether a home or release of value v in snapshot s, used at position at,
 * can be written at an exit. */
static int
verify_word(const _PyJitIR *ir, _PyJitRef v, uint32_t at, char *msg, size_t size,
            const char *what)
{
    if (v >= at) {
        return fail(msg, size, "%%%u: %s %%%u is not defined before it", at, what, v);
    }
    const _PyJitIns *ins = &ir->ins[v];
    switch (ins->rep) {
        case _PyJIT_REP_WORD:
            if (ins->own == _PyJIT_OWN_NONE) {
                return fail(msg, size, "%%%u: %s %%%u has no ownership", at, what, v);
            }
            if (ins->own == _PyJIT_OWN_BORROWED &&
                (ins->keeper == _PyJIT_NO_REF ? 0 : ins->keeper >= at))
            {
                return fail(msg, size, "%%%u: the keeper of %s %%%u is not live", at, what, v);
            }
            return 0;
        case _PyJIT_REP_SCALED:
        case _PyJIT_REP_F64:
        case _PyJIT_REP_SIZE:
        case _PyJIT_REP_BOOL:
            return 0;
        default:
            return fail(msg, size, "%%%u: %s %%%u is not a word or a number", at, what, v);
    }
}

/* A call that runs Python: every frame's dirty homes are stored before it. */
static int
runs_python(const _PyJitIns *ins)
{
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    return info->lowering == _PyJIT_LOWER_CALL &&
           _PyJitOp_EntersPythonDirectly(info);
}

/* The call word of snapshot s, which names its innermost frame's code, or
 * NULL (a kernel's snapshot). */
static const _PyIRWord *
snap_call_word(const _PyJitIR *ir, const _PyJitSnap *s)
{
    if (s->nframes == 0) {
        return NULL;
    }
    const _PyJitSnapFrame *f = &ir->frames[s->frames + s->nframes - 1];
    if (f->lframe >= ir->nlframes || ir->lframes[f->lframe].code >= ir->ncodes) {
        return NULL;
    }
    PyCodeObject *code = (PyCodeObject *)ir->codes[ir->lframes[f->lframe].code];
    return &code->_co_exec->words[f->word];
}

/* A call of class FRAME reads the homes of its call's window through the
 * frame: in its snapshot, if it has one, each of them is committed (a
 * window flush or a flush of every frame stored it).  A window flush names
 * a frame, whose call word gives its window; a flush's window is a
 * _PyTraceFlushKind. */
static int
check_window(const _PyJitIR *ir, uint32_t k, char *msg, size_t size)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op == _PyJIT_OP_trace_Flush) {
        int64_t window = _PyJitV_trace_Flush_of(ir, k).window;
        if (window < _PyTRACE_FLUSH_ALL || window > _PyTRACE_FLUSH_FRAME) {
            return fail(msg, size, "%%%u: a trace.Flush of window %lld", k, (long long)window);
        }
        if (window != _PyTRACE_FLUSH_ALL &&
            (ins->snap >= ir->nsnaps || snap_call_word(ir, &ir->snaps[ins->snap]) == NULL)) {
            return fail(msg, size, "%%%u: a window flush outside a frame", k);
        }
        return 0;
    }
    if (!_PyJitOp_ReadsFrameWindow(&_PyJit_Ops[ins->op]) || ins->snap == _PyJIT_NO_SNAP) {
        return 0;
    }
    const _PyJitSnap *s = &ir->snaps[ins->snap];
    const _PyIRWord *head = snap_call_word(ir, s);
    if (head == NULL) {
        return 0;
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyJitHome *home = &ir->homes[s->homes + h];
        if (home->restore != _PyJIT_RESTORE_KEEP && home->frame + 1u == s->nframes &&
            _PyJitIR_InCallWindow(head, home->slot)) {
            return fail(msg, size, "%%%u: %s reads home s%u of its window, which no "
                        "trace.Flush stored", k, _PyJit_Ops[ins->op].name,
                        (unsigned)home->slot);
        }
    }
    return 0;
}

static int
is_call_ins(const _PyJitIns *ins)
{
    return _PyJit_Ops[ins->op].lowering == _PyJIT_LOWER_CALL;
}

/* Forward-walk home flush and frame-retirement state. */
typedef struct {
    int flushed;
    uint32_t epoch;
    _PyJitFrameKeys fk;
    uint32_t *key_epoch;
    _PyJitRef *key_value;
    uint32_t *key_stamp;    // a snapshot's check of homes listed once
    uint32_t *retired;      // position + 1 of retiring op, or 0 while live
    uint16_t *last_snap;    // last snapshot naming the frame, or _PyJIT_NO_SNAP
    uint32_t *rel_seen;     // O(1) duplicate-release epoch per value
    uint32_t rel_epoch;
    uint32_t prev_nframes;
    uint16_t prev_lframe[_PyJIT_MAX_FRAME_DEPTH + 1];
    _PyJitRef prev_frame[_PyJIT_MAX_FRAME_DEPTH + 1];
    int loaded_top, loaded_limit;
    int drain_pending;      // 1 after a nodrain close until drained or guarded empty
    uint32_t drain_set_at;  // instruction index that most recently set drain_pending
} flush_state;

static void
flush_step(flush_state *fs, const _PyJitIR *ir, uint32_t k)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ins->op == _PyJIT_OP_trace_Loop) {
        /* A phi makes the homes dirty again. */
        fs->epoch++;
    }
    if (ins->op == _PyJIT_OP_trace_Flush) {
        /* A window or frame flush stores only part: a call that runs
         * Python needs a flush of every frame. */
        fs->flushed |= _PyJitV_trace_Flush_of(ir, k).window == _PyTRACE_FLUSH_ALL;
        fs->epoch++;
        if (ins->snap < ir->nsnaps) {
            const _PyJitSnap *s = &ir->snaps[ins->snap];
            for (uint32_t h = 0; h < s->nhomes; h++) {
                const _PyJitHome *home = &ir->homes[s->homes + h];
                /* A window or frame flush leaves the dirty homes it does
                 * not store. */
                if (home->restore != _PyJIT_RESTORE_KEEP &&
                    !_PyJitIR_InsFlushStores(ir, k, s, home))
                {
                    continue;
                }
                int64_t key = _PyJitFrameKeys_HomeKey(&fs->fk, ir, s, home);
                if (key >= 0) {
                    fs->key_epoch[key] = fs->epoch;
                    fs->key_value[key] = home->value;
                }
            }
        }
        return;
    }
    if (ins->op == _PyJIT_OP_frame_WriteSlot) {
        int64_t key = _PyJitFrameKeys_FieldKey(&fs->fk, ir, k);
        if (key >= 0) {
            fs->key_epoch[key] = fs->epoch;
            fs->key_value[key] = _PyJitV_frame_WriteSlot_of(ir, k).value;
        }
    }
    if (!runs_python(ins) &&
        (ins->snap != _PyJIT_NO_SNAP ||
         (_PyJit_Ops[ins->op].effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_releases)))) {
        fs->flushed = 0;
    }
}

/* A committed home of snapshot s is a value that the last store of its
 * (frame value, slot) put there: the last trace.Flush before it, whose
 * snapshot lists the home with the same value, or a store of that frame
 * slot since (a push fills a new frame's slots), with no trace.Loop between. */
static int
check_committed(const flush_state *fs, const _PyJitIR *ir, const _PyJitSnap *s)
{
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyJitHome *home = &ir->homes[s->homes + h];
        if (home->restore != _PyJIT_RESTORE_KEEP) {
            continue;
        }
        int64_t key = _PyJitFrameKeys_HomeKey(&fs->fk, ir, s, home);
        if (key < 0 || fs->key_epoch[key] != fs->epoch || fs->key_value[key] != home->value) {
            return -1;
        }
    }
    return 0;
}

/* The push that defines frame value v: v, the result of a push (an op
 * whose declared result is a NewFrame); _PyJIT_NO_REF for another value. */
static _PyJitRef
push_of(const _PyJitIR *ir, _PyJitRef v)
{
    return _PyJit_Ops[ir->ins[v].op].new_frame ? v : _PyJIT_NO_REF;
}

/* Whether v is a pre-existing callee frame loaded at entry of a side trace
 * (Thread.current_frame or a Frame.previous chain from it). */
static int
is_entry_frame(const _PyJitIR *ir, _PyJitRef v)
{
    for (int depth = 0; depth < _PyJIT_MAX_FRAME_DEPTH; depth++) {
        if (v >= ir->nins || ir->ins[v].rep != _PyJIT_REP_PTR) {
            return 0;
        }
        uint16_t op = ir->ins[v].op;
        if (op == _PyJIT_OP_thread_Load) {
            _PyJitV_thread_Load ld = _PyJitV_thread_Load_of(ir, v);
            return ld.index == _PyJIT_NO_REF && ld.at == 0 &&
                   ld.field == _PyJIT_FIELD_Thread_current_frame &&
                   ld.obj < ir->nins && ir->ins[ld.obj].op == _PyJIT_OP_core_Thread;
        }
        if (op == _PyJIT_OP_frame_LoadHdr) {
            _PyJitV_frame_LoadHdr ld = _PyJitV_frame_LoadHdr_of(ir, v);
            if (ld.index != _PyJIT_NO_REF || ld.at != 0 ||
                ld.field != _PyJIT_FIELD_Frame_previous) {
                return 0;
            }
            v = ld.obj;
            continue;
        }
        return 0;
    }
    return 0;
}

/* Snapshot s's frame stack, at instruction at: a kernel's has no frame,
 * a frame trace's has the root's first, at most _PyJIT_MAX_FRAME_DEPTH
 * callers above the innermost.  Each frame names a logical frame, the root's
 * for frame 0 and for a frame i > 0 a callee of frame i - 1's.  Real frames
 * form a prefix; virtual frames follow arena-top and recursion-limit loads
 * and never appear on escaping flushes or reentry calls. */
static int
verify_frames(flush_state *fs, const _PyJitIR *ir, const _PyJitSnap *s, uint32_t at,
              int has_loop, char *msg, size_t size)
{
    if (ir->kernel ? s->nframes != 0
                   : s->nframes == 0 || s->nframes > _PyJIT_MAX_FRAME_DEPTH + 1) {
        return fail(msg, size, "%%%u: a snapshot of %u frames", at, s->nframes);
    }
    uint32_t funcs = 0, nvirtual = 0;
    for (uint32_t i = 0; i < s->nframes; i++) {
        if (ir->frames[s->frames + i].frame == _PyJIT_NO_REF && i > 0) {
            const _PyJitIns *ins = &ir->ins[at];
            const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
            if (ins->op == _PyJIT_OP_trace_Flush ||
                (_PyJitOp_MayTouchFrame(info) &&
                 ins->op != _PyJIT_OP_own_Close &&
                 ins->op != _PyJIT_OP_own_DrainFence)) {
                return fail(msg, size, "%%%u: %s escapes with a virtual frame", at,
                            info->name);
            }
            if (!fs->loaded_top || !fs->loaded_limit) {
                return fail(msg, size, "%%%u: a virtual frame before the guards of the "
                            "arena's room and the recursion limit", at);
            }
            break;
        }
    }
    for (uint32_t i = 0; i < s->nframes; i++) {
        const _PyJitSnapFrame *f = &ir->frames[s->frames + i];
        const _PyTraceLFrame *lf = f->lframe < ir->nlframes ? &ir->lframes[f->lframe] : NULL;
        if (f->frame == _PyJIT_NO_REF && i > 0) {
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
            /* No pointer, nothing retired. */
        }
        else if (f->frame >= at || ir->ins[f->frame].rep != _PyJIT_REP_PTR) {
            return fail(msg, size, "%%%u: frame %u of its snapshot is not %s defined before "
                        "it", at, i, i == 0 ? "the trace's frame" : "a pushed frame");
        }
        else if (i == 0 ? ir->ins[f->frame].op != _PyJIT_OP_core_Frame
                        : (push_of(ir, f->frame) == _PyJIT_NO_REF &&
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
                                ir->ins[f[-1].frame].op != _PyJIT_OP_frame_LoadHdr ||
                                _PyJitV_frame_LoadHdr_of(ir, f[-1].frame).obj != f->frame)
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
            fs->prev_frame[i] != _PyJIT_NO_REF && fs->prev_frame[i] != f->frame) {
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
            !_PyJitIR_IsCallWord((PyCodeObject *)ir->codes[lf->code], f->word)) {
            return fail(msg, size, "%%%u: frame %u of its snapshot waits at w%u, not a "
                        "call word", at, i, (unsigned)f->word);
        }
    }
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyJitHome *home = &ir->homes[s->homes + h];
        /* A kernel's homes are of frame 0, which it does not have. */
        if (home->frame >= (s->nframes ? s->nframes : 1)) {
            return fail(msg, size, "%%%u: home s%u names no frame of its snapshot", at,
                        (unsigned)home->slot);
        }
        int virt = s->nframes && home->frame > 0 &&
                   ir->frames[s->frames + home->frame].frame == _PyJIT_NO_REF;
        if (virt && home->restore == _PyJIT_RESTORE_KEEP) {
            return fail(msg, size, "%%%u: home f%u.s%u of a virtual frame is committed", at,
                        (unsigned)home->frame, (unsigned)home->slot);
        }
        if (home->slot == _PyTRACE_SLOT_FUNC) {
            if (!virt) {
                return fail(msg, size, "%%%u: frame %u of its snapshot is real and has a "
                            "function home", at, (unsigned)home->frame);
            }
            if (home->restore != _PyJIT_RESTORE_STORE &&
                home->restore != _PyJIT_RESTORE_DUP) {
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
        int64_t key = _PyJitFrameKeys_HomeKey(&fs->fk, ir, s, home);
        if (key >= 0) {
            if (fs->key_stamp[key] == at + 1) {
                return fail(msg, size, "%%%u: home f%u.s%u is listed twice", at,
                            (unsigned)home->frame, (unsigned)home->slot);
            }
            fs->key_stamp[key] = at + 1;
        }
        /* An owner may also be stored counted (DUP): the home of a
         * cancelled pair's duplicate, whose count its source keeps. */
        if (home->restore > _PyJIT_RESTORE_DOUBLE ||
            (home->value < at && home->restore != _PyJIT_RESTORE_KEEP &&
             home->restore != _PyJitIR_RestoreOf(ir, home->value) &&
             !(home->restore == _PyJIT_RESTORE_DUP &&
               ir->ins[home->value].rep == _PyJIT_REP_WORD &&
               ir->ins[home->value].own == _PyJIT_OWN_OWNED))) {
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

/* The op at k retires the frame value its dead_frame operand names, closing
 * every owner in its slots.  No dirty owner home of the frame may remain. */
static int
retire(flush_state *fs, const _PyJitIR *ir, uint32_t k, uint32_t loop, int has_loop,
       char *msg, size_t size)
{
    const _PyJitIns *ins = &ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    _PyJitRef f = _PyJitIR_Operands(ir, ins)[info->dead_frame - 1];
    int entry = !has_loop && is_entry_frame(ir, f);
    if (push_of(ir, f) == _PyJIT_NO_REF && !entry) {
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
    if (snap != _PyJIT_NO_SNAP) {
        const _PyJitSnap *s = &ir->snaps[snap];
        uint32_t at = 0;
        while (ir->frames[s->frames + at].frame != f) {
            at++;
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyJitHome *home = &ir->homes[s->homes + h];
            const _PyJitIns *v = &ir->ins[home->value];
            if (home->frame != at || home->restore == _PyJIT_RESTORE_KEEP ||
                v->rep != _PyJIT_REP_WORD || v->own != _PyJIT_OWN_OWNED) {
                continue;
            }
            int64_t key = _PyJitFrameKeys_HomeKey(&fs->fk, ir, s, home);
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

/* ---- Compact (_PyJIT_OP_WORDS x uint64_t) debug op-legality bitsets ---- */

#if !defined(NDEBUG) || defined(Py_DEBUG)
#define JIT_OP_BITSET_WORDS ((unsigned)_PyJIT_OP_WORDS)
#define JIT_OP_BITSET_MODES 3u
#define JIT_OP_BITSET_STAGES 3u

typedef struct {
    uint64_t words[JIT_OP_BITSET_WORDS];
} JitOpBitset;

static_assert(sizeof(JitOpBitset) == JIT_OP_BITSET_WORDS * sizeof(uint64_t),
              "JitOpBitset must be _PyJIT_OP_WORDS x uint64_t");
static_assert(_PyJIT_OP_COUNT <= JIT_OP_BITSET_WORDS * 64u,
              "JitOpBitset capacity exceeded");

static inline void
jit_op_bitset_set(JitOpBitset *bs, uint16_t op)
{
    bs->words[op >> 6] |= UINT64_C(1) << (op & 63u);
}

static inline int
jit_op_bitset_test(const JitOpBitset *bs, uint16_t op)
{
    return (bs->words[op >> 6] & (UINT64_C(1) << (op & 63u))) != 0;
}

static inline int
jit_op_bitset_is_subset(const JitOpBitset *sub, const JitOpBitset *sup)
{
    for (size_t w = 0; w < JIT_OP_BITSET_WORDS; w++) {
        if ((sub->words[w] & ~sup->words[w]) != 0) {
            return 0;
        }
    }
    return 1;
}

/* Precomputed 3 modes x 3 stages x 56 bytes = 504 bytes in static BSS:
 * zero heap allocation, O(1) bit-test in debug verifier walks, and zero
 * footprint in release builds. */
static JitOpBitset jit_legal_op_sets[JIT_OP_BITSET_MODES][JIT_OP_BITSET_STAGES];
static PyMutex jit_legal_op_sets_lock = {0};
static int jit_legal_op_sets_ready = 0;

static inline unsigned
jit_mode_index(uint8_t mode)
{
    switch (mode) {
        case _PyJIT_MODE_TRACE:  return 0u;
        case _PyJIT_MODE_METHOD: return 1u;
        case _PyJIT_MODE_KERNEL: return 2u;
        default:
            assert(0 && "unknown _PyJitOpMode");
            return 0u;
    }
}

static inline unsigned
jit_stage_index(uint8_t stage)
{
    switch (stage) {
        case _PyJIT_STAGE_EXPANDED:  return 0u;
        case _PyJIT_STAGE_OPTIMIZED: return 1u;
        case _PyJIT_STAGE_CODEGEN:   return 2u;
        default:
            assert(0 && "unknown _PyJitOpStage");
            return 0u;
    }
}

static const JitOpBitset *
jit_op_legality_bitset(uint8_t mode, uint8_t stage)
{
    if (!_Py_atomic_load_int_acquire(&jit_legal_op_sets_ready)) {
        PyMutex_Lock(&jit_legal_op_sets_lock);
        if (!_Py_atomic_load_int_relaxed(&jit_legal_op_sets_ready)) {
            static const uint8_t modes[JIT_OP_BITSET_MODES] = {
                _PyJIT_MODE_TRACE, _PyJIT_MODE_METHOD, _PyJIT_MODE_KERNEL,
            };
            static const uint8_t stages[JIT_OP_BITSET_STAGES] = {
                _PyJIT_STAGE_EXPANDED, _PyJIT_STAGE_OPTIMIZED, _PyJIT_STAGE_CODEGEN,
            };
            memset(jit_legal_op_sets, 0, sizeof(jit_legal_op_sets));
            for (uint16_t op = 0; op < _PyJIT_OP_COUNT; op++) {
                const _PyJitOpLegality *leg = _PyJitOp_Legality(op);
                int legal_somewhere = 0;
                for (unsigned mi = 0; mi < JIT_OP_BITSET_MODES; mi++) {
                    if ((leg->allowed_modes & modes[mi]) == 0) {
                        continue;
                    }
                    for (unsigned si = 0; si < JIT_OP_BITSET_STAGES; si++) {
                        if ((leg->allowed_stages & stages[si]) != 0) {
                            jit_op_bitset_set(&jit_legal_op_sets[mi][si], op);
                            legal_somewhere = 1;
                        }
                    }
                }
                assert(legal_somewhere);
                if ((leg->verifier_flags & _PyJIT_VFLAG_NO_LOWERING) != 0) {
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[1][0], op));
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[0][2], op));
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[2][2], op));
                }
                if ((leg->verifier_flags & _PyJIT_VFLAG_METHOD_ONLY) != 0) {
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[0][0], op));
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[2][0], op));
                }
                if ((leg->verifier_flags & _PyJIT_VFLAG_TEST_ONLY) != 0) {
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[0][0], op));
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[1][0], op));
                }
                if ((leg->verifier_flags & _PyJIT_VFLAG_REQUIRES_FRAME) != 0) {
                    assert(!jit_op_bitset_test(&jit_legal_op_sets[2][0], op));
                }
            }
            /* Stage monotonicity: CODEGEN <= OPTIMIZED <= EXPANDED per mode. */
            for (unsigned mi = 0; mi < JIT_OP_BITSET_MODES; mi++) {
                assert(jit_op_bitset_is_subset(&jit_legal_op_sets[mi][2],
                                               &jit_legal_op_sets[mi][1]));
                assert(jit_op_bitset_is_subset(&jit_legal_op_sets[mi][1],
                                               &jit_legal_op_sets[mi][0]));
            }
            _Py_atomic_store_int_release(&jit_legal_op_sets_ready, 1);
        }
        PyMutex_Unlock(&jit_legal_op_sets_lock);
    }
    return &jit_legal_op_sets[jit_mode_index(mode)][jit_stage_index(stage)];
}
#endif

/* Verifier rule P1 helper: whether op requires val.Present on operand 0. */
static inline int
op_requires_present_arg0(const _PyJitOpInfo *info)
{
    for (int i = 0; i < info->nrequires; i++) {
        if (!info->requires[i].home && info->requires[i].arg == 0 &&
            (info->requires[i].fact == _PyJIT_FACT_PRESENT ||
             info->requires[i].fact == _PyJIT_FACT_OBJECT)) {
            return 1;
        }
    }
    return 0;
}

/* Verifier rule P1 helper: if guard `k` proves val.Present(v) or arith.Ne(v, 0)
 * on a WORD value `v`, return `v`; otherwise _PyJIT_NO_REF. */
static _PyJitRef
guard_proves_present_word(const _PyJitIR *ir, const _PyJitIns *ins, uint32_t k)
{
    if (ins->op != _PyJIT_OP_core_Guard || ins->nargs != 1) {
        return _PyJIT_NO_REF;
    }
    _PyJitRef cond = _PyJitV_core_Guard_in(ir, ins).cond;
    if (cond >= k) {
        return _PyJIT_NO_REF;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    if (ci->op == _PyJIT_OP_val_Present && ci->nargs == 1) {
        return _PyJitV_val_Present_in(ir, ci).m;
    }
    if (ci->op == _PyJIT_OP_arith_Ne && ci->nargs == 2) {
        _PyJitV_arith_Ne ne = _PyJitV_arith_Ne_in(ir, ci);
        if (ne.a < cond && ne.b < cond) {
            if (ir->ins[ne.a].rep == _PyJIT_REP_WORD &&
                ir->ins[ne.b].op == _PyJIT_OP_core_Const &&
                _PyJitV_core_Const_of(ir, ne.b).value == 0) {
                return ne.a;
            }
            if (ir->ins[ne.b].rep == _PyJIT_REP_WORD &&
                ir->ins[ne.a].op == _PyJIT_OP_core_Const &&
                _PyJitV_core_Const_of(ir, ne.a).value == 0) {
                return ne.b;
            }
        }
    }
    return _PyJIT_NO_REF;
}

/* ---- Finalizer drain_pending verification helpers ---- */

/* True when ins is a non-draining own.Close (part of an atomic teardown batch). */
static inline int
ins_is_nodrain_close(const _PyJitIns *ins)
{
    return ins->op == _PyJIT_OP_own_Close &&
           !_PyJitClose_ModeDrains(_PyJitClose_Mode(ins));
}

/* True when ins can queue finalizers without draining on the followed path. */
static int
ins_sets_drain_pending(const _PyJitIR *ir, const _PyJitIns *ins)
{
    if (ins->op == _PyJIT_OP_own_Close) {
        if (_PyJitClose_Mode(ins) != JIT_CLOSE_NODRAIN) {
            return 0;
        }
        _PyJitRef val = _PyJitV_own_Close_in(ir, ins).value;
        return ir->ins[val].own != _PyJIT_OWN_UNCOUNTED;
    }
    switch (ins->op) {
        case _PyJIT_OP_obj_JoinText:
        case _PyJIT_OP_own_RetireFailedArgs:
        case _PyJIT_OP_own_RetireFailedHeldEx:
        case _PyJIT_OP_own_RetireFailedOperand:
        case _PyJIT_OP_own_RetireFailedCall:
            return 1;
        default:
            return 0;
    }
}

/* True when guard `ins` at `k` proves (Thread.eval_breaker & mask) == 0 for a
 * mask testing _PY_FINALIZERS_PENDING_BIT, loaded strictly after `since`. */
static int
guard_proves_finalizers_empty(const _PyJitIR *ir, const _PyJitIns *ins,
                              uint32_t k, uint32_t since)
{
    if (ins->op != _PyJIT_OP_core_Guard || ins->nargs != 1) {
        return 0;
    }
    _PyJitRef cond = _PyJitV_core_Guard_in(ir, ins).cond;
    if (cond >= k) {
        return 0;
    }
    const _PyJitIns *ci = &ir->ins[cond];
    if (ci->op != _PyJIT_OP_arith_Eq || ci->nargs != 2) {
        return 0;
    }
    _PyJitV_arith_Eq eq = _PyJitV_arith_Eq_in(ir, ci);
    _PyJitRef and_ref = _PyJIT_NO_REF;
    if (eq.a < cond && eq.b < cond) {
        if (ir->ins[eq.b].op == _PyJIT_OP_core_Const &&
            _PyJitV_core_Const_of(ir, eq.b).value == 0)
        {
            and_ref = eq.a;
        }
        else if (ir->ins[eq.a].op == _PyJIT_OP_core_Const &&
                 _PyJitV_core_Const_of(ir, eq.a).value == 0)
        {
            and_ref = eq.b;
        }
    }
    if (and_ref == _PyJIT_NO_REF) {
        return 0;
    }
    const _PyJitIns *ai = &ir->ins[and_ref];
    if (ai->op != _PyJIT_OP_arith_And || ai->nargs != 2) {
        return 0;
    }
    _PyJitV_arith_And ba = _PyJitV_arith_And_in(ir, ai);
    _PyJitRef ld_ref = _PyJIT_NO_REF;
    if (ba.a < and_ref && ba.b < and_ref) {
        if (ir->ins[ba.b].op == _PyJIT_OP_core_Const &&
            ((uint64_t)_PyJitV_core_Const_of(ir, ba.b).value &
             _PY_FINALIZERS_PENDING_BIT) != 0)
        {
            ld_ref = ba.a;
        }
        else if (ir->ins[ba.a].op == _PyJIT_OP_core_Const &&
                 ((uint64_t)_PyJitV_core_Const_of(ir, ba.a).value &
                  _PY_FINALIZERS_PENDING_BIT) != 0)
        {
            ld_ref = ba.b;
        }
    }
    if (ld_ref == _PyJIT_NO_REF || ld_ref <= since) {
        return 0;
    }
    const _PyJitIns *li = &ir->ins[ld_ref];
    return li->op == _PyJIT_OP_thread_Load &&
           li->field == _PyJIT_FIELD_Thread_eval_breaker;
}

/* Validate own.Close operand ownership (V47) and flag invariants (V58). */
static int
check_own_close_ins(const _PyJitIR *ir, const _PyJitIns *ins,
                    const _PyJitRef *args, uint32_t k, char *msg, size_t size)
{
    if (ir->ins[args[0]].own == _PyJIT_OWN_BORROWED) {
        return fail(msg, size, "%%%u: own.Close of a borrow", k);
    }
    int64_t valid_mask = (int64_t)_PyJIT_CLOSE_NODRAIN |
                         ((int64_t)_PyJIT_CLOSE_TYPE_MASK << _PyJIT_CLOSE_TYPE_SHIFT) |
                         (int64_t)_PyJIT_CLOSE_SAFE_DEALLOC;
    uint8_t ctype = _PyJitClose_TypeHint(ins->imm);
    if (ins->imm < 0 || (ins->imm & ~valid_mask) != 0 ||
        ctype > _PyJIT_CLOSE_TYPE_UNICODE)
    {
        return fail(msg, size, "%%%u: own.Close has invalid flags %lld",
                    k, (long long)ins->imm);
    }
    if ((ins->imm & _PyJIT_CLOSE_SAFE_DEALLOC) != 0 &&
        (ins->imm & _PyJIT_CLOSE_NODRAIN) == 0)
    {
        return fail(msg, size,
                    "%%%u: own.Close SAFE_DEALLOC requires NODRAIN (imm=%lld)",
                    k, (long long)ins->imm);
    }
    return 0;
}

/* ---- Structural verification entry points ---- */

int
_PyJitIR_VerifyBlockStruct(const _PyJitIR *ir, unsigned flags,
                           char *msg, size_t size)
{
    if (ir->error) {
        return fail(msg, size, "the trace could not be built");
    }
    int is_linear = (flags & _PyJIT_VERIFY_LINEAR) != 0;
    int is_method = (flags & _PyJIT_VERIFY_METHOD) != 0;
    int is_kernel = (flags & _PyJIT_VERIFY_KERNEL) != 0;
    uint8_t mode = is_method ? _PyJIT_MODE_METHOD
                   : (is_kernel ? _PyJIT_MODE_KERNEL : _PyJIT_MODE_TRACE);
    uint8_t stage = _PyJIT_STAGE_EXPANDED;
    if ((flags & _PyJIT_VERIFY_STAGE_CODEGEN) != 0) {
        stage = _PyJIT_STAGE_CODEGEN;
    }
    else if ((flags & _PyJIT_VERIFY_STAGE_OPTIMIZED) != 0) {
        stage = _PyJIT_STAGE_OPTIMIZED;
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    const JitOpBitset *legal_bs = jit_op_legality_bitset(mode, stage);
#endif
    for (uint32_t k = 0; k < ir->nins; k++) {
        _PyTrace_Work.steps++;
        const _PyJitIns *ins = &ir->ins[k];
        if (ins->op >= _PyJIT_OP_COUNT) {
            return fail(msg, size, "%%%u: no op %u", k, ins->op);
        }
        if ((uint32_t)ins->args + (uint32_t)ins->nargs > ir->noperands) {
            return fail(msg, size, "%%%u: operand range out of bounds", k);
        }
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        const _PyJitOpLegality *leg = _PyJitOp_Legality(ins->op);
        /* The structure check reads every op alike, by operand position:
         * a view of an op whose operand count is wrong would assert. */
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
#if !defined(NDEBUG) || defined(Py_DEBUG)
        int bs_legal = jit_op_bitset_test(legal_bs, ins->op);
        int tab_legal = ((leg->allowed_modes & mode) != 0) &&
                        ((leg->allowed_stages & stage) != 0);
        assert(bs_legal == tab_legal);
        if (!bs_legal)
#else
        if ((leg->allowed_modes & mode) == 0 || (leg->allowed_stages & stage) == 0)
#endif
        {
            if ((leg->allowed_modes & mode) == 0) {
                if ((leg->verifier_flags & _PyJIT_VFLAG_TEST_ONLY) != 0 && !is_kernel) {
                    return fail(msg, size, "%%%u: %s is test-only, an op of the kernel form",
                                k, info->name);
                }
                if (is_kernel && (leg->verifier_flags & _PyJIT_VFLAG_REQUIRES_FRAME) != 0) {
                    return fail(msg, size, "%%%u: %s needs a frame, which a kernel has not", k,
                                info->name);
                }
                if (!is_method && (leg->verifier_flags & _PyJIT_VFLAG_METHOD_ONLY) != 0) {
                    return fail(msg, size, "%%%u: %s is only allowed in a method-JIT block",
                                k, info->name);
                }
                if (is_method && (leg->verifier_flags & _PyJIT_VFLAG_NO_LOWERING) != 0) {
                    return fail(msg, size, "%%%u: %s has no machine/call lowering", k, info->name);
                }
                if (is_method) {
                    return fail(msg, size, "%%%u: %s is not allowed in a method-JIT block",
                                k, info->name);
                }
                return fail(msg, size, "%%%u: %s is not legal in mode 0x%x", k, info->name, mode);
            }
            return fail(msg, size, "%%%u: %s is not legal at stage 0x%x", k, info->name, stage);
        }
        if (_PyJitOp_IsTplSlot(ins->op) && ins->imm < 0) {
            return fail(msg, size, "%%%u: %s has negative slot %lld",
                        k, info->name, (long long)ins->imm);
        }
        if ((leg->verifier_flags & _PyJIT_VFLAG_RAW_MEM) != 0) {
            if (ins->imm < INT32_MIN || ins->imm > INT32_MAX) {
                return fail(msg, size, "%%%u: %s offset %lld out of 32-bit range",
                            k, info->name, (long long)ins->imm);
            }
            if (_PyJitOp_IsStore(ins->op)) {
                if (ins->op == _PyJIT_OP_mem_Store64) {
                    if (ins->own != _PyJIT_OWN_NONE && ins->own != _PyJIT_OWN_OWNED) {
                        return fail(msg, size, "%%%u: mem.Store64 has invalid ownership %u",
                                    k, ins->own);
                    }
                }
                else if (ins->own != _PyJIT_OWN_NONE) {
                    return fail(msg, size, "%%%u: %s cannot carry ownership %u",
                                k, info->name, ins->own);
                }
            }
        }
        int field_op = (leg->verifier_flags & _PyJIT_VFLAG_FIELD_OP) != 0;
        if (field_op) {
            if (ins->field >= _PyJIT_FIELD_COUNT) {
                return fail(msg, size, "%%%u: no field %u", k, ins->field);
            }
            if (_PyJit_Fields[ins->field].domain != info->mem_domain) {
                return fail(msg, size, "%%%u: %s cannot access %s (domain mismatch)",
                            k, info->name, _PyJit_Fields[ins->field].name);
            }
        }
        /* An element of an array field takes its index after the object,
         * unless the index is the constant `at`. */
        int indexed = field_op && ins->nargs == info->nargs + 1;
        if (ins->op == _PyJIT_OP_frame_LoadSlot && !indexed && ins->imm < 0) {
            return fail(msg, size, "%%%u: frame.LoadSlot requires non-negative slot "
                        "(use frame.SlotAddr for slot-array address)", k);
        }
        if (ins->op == _PyJIT_OP_frame_WriteSlot && !indexed && ins->imm < 0) {
            return fail(msg, size, "%%%u: frame.WriteSlot requires non-negative slot", k);
        }
        if (indexed && _PyJit_Fields[ins->field].shape == _PyJIT_SHAPE_SCALAR) {
            return fail(msg, size, "%%%u: %s is not an array", k,
                        _PyJit_Fields[ins->field].name);
        }
        if (ins->nargs != info->nargs && !indexed) {
            return fail(msg, size, "%%%u: %s takes %u operands", k, info->name, info->nargs);
        }
        for (int i = 0; i < ins->nargs; i++) {
            /* A phi's backedge value is defined later in the loop. */
            int backedge = is_linear && ins->op == _PyJIT_OP_core_Phi && i == 1;
            if (backedge ? args[i] >= ir->nins : args[i] >= k) {
                return fail(msg, size, "%%%u: operand %d is not defined before it", k, i);
            }
            uint8_t want = !indexed || i == 0 ? info->args[i]
                           : i == 1 ? _PyJIT_REP_SIZE : info->args[i - 1];
            uint8_t have = ir->ins[args[i]].rep;
            if (ins->op == _PyJIT_OP_core_Phi) {
                want = ins->rep;
            }
            if (!_PyJitRep_Accepts(want, have)) {
                return fail(msg, size, "%%%u: operand %d of %s has rep %u, not %u",
                            k, i, info->name, have, want);
            }
            /* Rule P1 (non-null domain via generated maybe_args): any WORD
             * operand whose static .rop type is non-optional B/O (bit decl
             * clear in info->maybe_args) must never receive PyValue_NULL
             * (Const #0 or val.NullBorrow). */
            int decl = indexed && i >= 2 ? i - 1 : i;
            if (want == _PyJIT_REP_WORD && decl < 8 &&
                (info->maybe_args & (1u << decl)) == 0)
            {
                const _PyJitIns *src = &ir->ins[args[i]];
                if ((src->op == _PyJIT_OP_core_Const && src->imm == 0) ||
                    src->op == _PyJIT_OP_val_NullBorrow)
                {
                    return fail(msg, size,
                                "%%%u: P1: %s operand %d requires non-NULL word (got %s)",
                                k, info->name, i, _PyJit_Ops[src->op].name);
                }
            }
        }
        if (ins->op == _PyJIT_OP_mem_Store64 && ins->own == _PyJIT_OWN_OWNED &&
            ir->ins[args[1]].rep != _PyJIT_REP_WORD &&
            ir->ins[args[1]].rep != _PyJIT_REP_PTR) {
            return fail(msg, size, "%%%u: owned mem.Store64 value is not a word or ptr", k);
        }
        if (ins->op == _PyJIT_OP_own_Close &&
            check_own_close_ins(ir, ins, args, k, msg, size) < 0)
        {
            return -1;
        }
        if (ins->op == _PyJIT_OP_own_DrainFence &&
            (ins->imm & ~(int64_t)_PyJIT_DRAIN_FENCE_SWITCH) != 0)
        {
            return fail(msg, size, "%%%u: own.DrainFence has invalid flags %lld",
                        k, (long long)ins->imm);
        }
        /* Rule P1 (linear-IR Present-before-use ordering): a val.Present guard
         * at k cannot retroactively validate an earlier unguarded val.IsObject
         * / val.AsObject / val.IsUncounted on the same SSA ref.  Scoped to
         * linear IR (traces/kernels) because a single Method-JIT block may
         * legitimately reuse a slot proven Present in a dominating block before
         * fwd_slots merges a redundant defensive val.Present from a later word. */
        if (is_linear) {
            _PyJitRef pword = guard_proves_present_word(ir, ins, k);
            if (pword != _PyJIT_NO_REF) {
                int earlier_guard = 0;
                for (uint32_t j = pword + 1; j < k; j++) {
                    const _PyJitIns *ji = &ir->ins[j];
                    if (guard_proves_present_word(ir, ji, j) == pword) {
                        earlier_guard = 1;
                        break;
                    }
                    const _PyJitOpInfo *jinfo = &_PyJit_Ops[ji->op];
                    if (ji->nargs >= 1 && op_requires_present_arg0(jinfo) &&
                        _PyJitIR_Operands(ir, ji)[0] == pword && !earlier_guard)
                    {
                        return fail(msg, size,
                                    "%%%u: P1: %s uses %%%u before dominating val.Present "
                                    "guard at %%%u", j, jinfo->name, (unsigned)pword, k);
                    }
                }
            }
        }
        if (ins->keeper != _PyJIT_NO_REF && ins->keeper >= k) {
            return fail(msg, size, "%%%u: keeper %%%u is not defined before it",
                        k, (unsigned)ins->keeper);
        }
        if (info->ncases > 1 && (_PyJitIR_Case(ins) < 0 ||
                                 _PyJitIR_Case(ins) >= info->ncases)) {
            return fail(msg, size, "%%%u: %s has no case %lld", k, info->name,
                        (long long)_PyJitIR_Case(ins));
        }
        /* Its rep is the one its op declares (a constant, a kernel's
         * argument, a template spill load, and a raw 64-bit load state their
         * own concrete rep; a phi's is checked against its operands above). */
        if ((leg->verifier_flags & _PyJIT_VFLAG_CONCRETE_REP) != 0) {
            if (ins->rep == _PyJIT_REP_NONE || ins->rep == _PyJIT_REP_ANY) {
                return fail(msg, size, "%%%u: %s needs a concrete rep", k, info->name);
            }
        }
        else if (ins->op != _PyJIT_OP_core_Const && ins->op != _PyJIT_OP_trace_Arg &&
                 ins->op != _PyJIT_OP_core_Phi) {
            uint8_t want_rep = _PyJitIR_DeclaredRep(ir, ins, args);
            int rep_ok = _PyJitRep_Accepts(want_rep, ins->rep);
            /* frame.WriteSlot is normally void (NONE), or WORD when returning
             * a displaced owner; obj.StoreField on an owned field is normally
             * f->rep, or NONE when a known-absent/uncounted old value is discarded. */
            if (!rep_ok && ins->op == _PyJIT_OP_frame_WriteSlot &&
                ins->rep == _PyJIT_REP_WORD) {
                rep_ok = 1;
            }
            if (!rep_ok && ins->op == _PyJIT_OP_obj_StoreField &&
                ins->rep == _PyJIT_REP_NONE &&
                _PyJit_Fields[ins->field].owned) {
                rep_ok = 1;
            }
            if (!rep_ok) {
                return fail(msg, size, "%%%u: %s has rep %u, not its declared %u", k, info->name,
                            ins->rep, want_rep);
            }
        }
        if (ins->op == _PyJIT_OP_core_Phi && ins->rep != _PyJIT_REP_WORD &&
            ins->own != _PyJIT_OWN_NONE) {
            return fail(msg, size, "%%%u: an unboxed phi claims an ownership", k);
        }
        if ((leg->verifier_flags & _PyJIT_VFLAG_REQUIRES_SNAP) != 0 &&
            ins->snap == _PyJIT_NO_SNAP)
        {
            return fail(msg, size, "%%%u: %s needs a snapshot", k, info->name);
        }
        if (!is_method && ins->snap != _PyJIT_NO_SNAP && ins->snap >= ir->nsnaps) {
            return fail(msg, size, "%%%u: no snapshot %u", k, ins->snap);
        }
    }
    return 0;
}

/* Validate snapshot bounds, release ownership/uniqueness/pre-drain prefix,
 * frame consistency, continuation values, and committed homes for ins at k. */
static int
verify_snapshot(flush_state *fs, const _PyJitIR *ir, const _PyJitIns *ins,
                uint32_t k, int has_loop, char *msg, size_t size)
{
    if (ins->snap >= ir->nsnaps) {
        return fail(msg, size, "%%%u: no snapshot %u", k, ins->snap);
    }
    const _PyJitSnap *s = &ir->snaps[ins->snap];
    /* A flush stores words: the compiler boxes an unboxed home before it
     * (its rep's box), so the backend has no restore action to run there. */
    for (uint32_t h = 0; ins->op == _PyJIT_OP_trace_Flush && h < s->nhomes; h++) {
        uint8_t restore = ir->homes[s->homes + h].restore;
        if (_PyJitIR_InsFlushStores(ir, k, s, &ir->homes[s->homes + h]) &&
            restore != _PyJIT_RESTORE_STORE && restore != _PyJIT_RESTORE_DUP)
        {
            return fail(msg, size, "%%%u: trace.Flush stores home s%u, which is "
                        "not a word", k, (unsigned)ir->homes[s->homes + h].slot);
        }
    }
    if (s->frames > ir->nframes || s->nframes > ir->nframes - s->frames ||
        s->homes > ir->nhomes || s->nhomes > ir->nhomes - s->homes ||
        s->releases > ir->nreleases || s->nreleases > ir->nreleases - s->releases)
    {
        return fail(msg, size, "%%%u: snapshot %u table range out of bounds",
                    k, (unsigned)ins->snap);
    }
    if (s->npre_releases > s->nreleases) {
        return fail(msg, size, "%%%u: snapshot npre_releases (%u) exceeds nreleases (%u)",
                    k, (unsigned)s->npre_releases, (unsigned)s->nreleases);
    }
    if (s->kind == _PyJIT_SNAP_CONT &&
        (s->cont >= ir->nconts || s->nreleases != 0 || s->npre_releases != 0))
    {
        return fail(msg, size, "%%%u: a continuation with no entry or with "
                    "releases", k);
    }
    /* A call's own result is defined at the call, which its continuation follows. */
    uint32_t at = is_call_ins(ins) ? k + 1 : k;
    if (verify_frames(fs, ir, s, k, has_loop, msg, size) < 0) {
        return -1;
    }
    for (uint32_t i = 0; i < s->nframes; i++) {
        _PyJitRef f = ir->frames[s->frames + i].frame;
        if (f != _PyJIT_NO_REF) {
            fs->last_snap[f] = ins->snap;
        }
    }
    uint32_t rel_epoch = ++fs->rel_epoch;
    _PyJitRef closed_val = (ins->op == _PyJIT_OP_own_Close)
        ? _PyJitV_own_Close_in(ir, ins).value : _PyJIT_NO_REF;
    _PyTraceUses it;
    _PyTraceUse r;
    _PyTraceUses_Snap(&it, ir, ins->snap);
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
                if (ir->ins[r.value].own != _PyJIT_OWN_OWNED) {
                    return fail(msg, size, "%%%u: release %%%u is not owned", k,
                                r.value);
                }
                if (fs->rel_seen[r.value] == rel_epoch) {
                    return fail(msg, size,
                                "%%%u: snapshot %u lists duplicate release %%%u",
                                k, (unsigned)ins->snap, (unsigned)r.value);
                }
                fs->rel_seen[r.value] = rel_epoch;
                if (r.value == closed_val) {
                    return fail(msg, size,
                                "%%%u: own.Close snapshot %u also releases closed %%%u, "
                                "which the trace no longer holds",
                                k, (unsigned)ins->snap, (unsigned)r.value);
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
    return 0;
}

static int
verify_linear(const _PyJitIR *ir, flush_state *fs, char *msg, size_t size)
{
    unsigned vflags = _PyJIT_VERIFY_LINEAR | _PyJIT_VERIFY_STAGE_EXPANDED |
                      (ir->kernel ? _PyJIT_VERIFY_KERNEL : 0);
    if (_PyJitIR_VerifyBlockStruct(ir, vflags, msg, size) < 0) {
        return -1;
    }
#if !defined(NDEBUG) || defined(Py_DEBUG)
    /* Rule P1 (linear IR Present dominance): every val.IsObject / val.AsObject /
     * val.IsUncounted in non-kernel linear IR must be dominated by a proven
     * _PyJIT_FACT_PRESENT fact (via non-Maybe producer or val.Present guard). */
    if (!ir->kernel) {
        const _PyJitFacts *facts = _PyJitFacts_BuildNew(ir);
        if (facts != NULL) {
            for (uint32_t k = 0; k < ir->nins; k++) {
                const _PyJitIns *ins = &ir->ins[k];
                if (ins->op == _PyJIT_OP_val_IsObject ||
                    ins->op == _PyJIT_OP_val_IsUncounted ||
                    ins->op == _PyJIT_OP_val_AsObject)
                {
                    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
                    const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
                    if (!_PyJitFacts_Has(facts, args[0],
                                         _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT), k))
                    {
                        return fail(msg, size,
                                    "%%%u: P1: %s needs val.Present(%%%u), which nothing "
                                    "before it proves", k, info->name, (unsigned)args[0]);
                    }
                }
            }
        }
    }
#endif
    int has_loop = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (ir->ins[k].op == _PyJIT_OP_trace_Loop) {
            has_loop = 1;
            break;
        }
    }
    uint32_t loop = UINT32_MAX;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            if (fs->retired[args[i]]) {
                return fail(msg, size, "%%%u: operand %d of %s is the frame %%%u, which %%%u "
                            "retired", k, i, info->name, args[i], fs->retired[args[i]] - 1);
            }
        }
        if (ins->keeper != _PyJIT_NO_REF && fs->retired[ins->keeper]) {
            return fail(msg, size, "%%%u: keeper of %s is the frame %%%u, which %%%u "
                        "retired", k, info->name, ins->keeper,
                        fs->retired[ins->keeper] - 1);
        }
        if (ins->op == _PyJIT_OP_thread_Load) {
            int field = _PyJitV_thread_Load_of(ir, k).field;
            fs->loaded_top |= field == _PyJIT_FIELD_Thread_datastack_top;
            fs->loaded_limit |= field == _PyJIT_FIELD_Thread_recursion_limit;
        }
        if (ins->op == _PyJIT_OP_own_Close) {
            const _PyJitIns *v = &ir->ins[_PyJitV_own_Close_in(ir, ins).value];
            if (v->own != _PyJIT_OWN_UNCOUNTED && ins->snap == _PyJIT_NO_SNAP) {
                return fail(msg, size, "%%%u: own.Close of a counted value needs a snapshot", k);
            }
        }
        int clears_drain = ins->op == _PyJIT_OP_frame_DrainFinalizers ||
                           ins->op == _PyJIT_OP_own_DrainFence ||
                           (fs->drain_pending &&
                            guard_proves_finalizers_empty(ir, ins, k, fs->drain_set_at));
        if (fs->drain_pending && !clears_drain && !ins_is_nodrain_close(ins)) {
            if (ins->op == _PyJIT_OP_trace_Loop ||
                ins->op == _PyJIT_OP_trace_Exit ||
                ins->op == _PyJIT_OP_trace_Link ||
                ins->op == _PyJIT_OP_trace_Return ||
                _PyJitOp_MayRunPython(info))
            {
                return fail(msg, size,
                            "%%%u: %s reached with undrained finalizers from %%%u",
                            k, info->name, fs->drain_set_at);
            }
        }
        if (runs_python(ins) && !fs->flushed) {
            return fail(msg, size, "%%%u: %s reads the frame with no trace.Flush before it",
                        k, info->name);
        }
        if (check_window(ir, k, msg, size) < 0) {
            return -1;
        }
        if (ins->op == _PyJIT_OP_trace_Loop) {
            if (loop != UINT32_MAX) {
                return fail(msg, size, "%%%u: a second trace.Loop", k);
            }
            loop = k;
        }
        if (ins->op == _PyJIT_OP_core_Phi) {
            if (loop == UINT32_MAX || !(k == loop + 1 ||
                                        ir->ins[k - 1].op == _PyJIT_OP_core_Phi)) {
                return fail(msg, size, "%%%u: a phi not right after trace.Loop", k);
            }
            if (_PyJitV_core_Phi_in(ir, ins).entry >= loop) {
                return fail(msg, size, "%%%u: a phi's entry value is defined in the loop", k);
            }
        }
        if (ins->snap != _PyJIT_NO_SNAP &&
            verify_snapshot(fs, ir, ins, k, has_loop, msg, size) < 0)
        {
            return -1;
        }
        if (info->dead_frame && retire(fs, ir, k, loop, has_loop, msg, size) < 0) {
            return -1;
        }
        if (clears_drain) {
            fs->drain_pending = 0;
        }
        else if (ins_sets_drain_pending(ir, ins)) {
            fs->drain_pending = 1;
            fs->drain_set_at = k;
        }
        flush_step(fs, ir, k);
    }
    if (fs->drain_pending) {
        return fail(msg, size, "%s reached with undrained finalizers from %%%u",
                    loop != UINT32_MAX ? "backedge" : "trace end",
                    fs->drain_set_at);
    }
    if (loop == UINT32_MAX && ir->nins > 0) {
        uint16_t last = ir->ins[ir->nins - 1].op;
        if (last != _PyJIT_OP_trace_Exit && last != _PyJIT_OP_trace_Link &&
            last != _PyJIT_OP_trace_Return) {
            return fail(msg, size, "a trace without a loop ends with an exit");
        }
    }
    if (ir->nins == 0) {
        return fail(msg, size, "an empty trace");
    }
    if (ir->loctab != NULL && !ir->kernel && !ir->unchecked) {
        const JitLocTable *lt = ir->loctab;
        uint32_t loc_n = _PyJitLocTable_Count(lt);
        uint32_t ncodes = _PyJitLocTable_CodeCount(lt);
        if (_PyJitLocTable_HasError(lt) || loc_n == 0) {
            return fail(msg, size, "invalid JitLocTable state");
        }
        for (uint32_t i = 1; i < loc_n; i++) {
            const JitLocEntry *e = _PyJitLocTable_Get(lt, i);
            if (e == NULL || e->parent >= i) {
                return fail(msg, size, "JitLocEntry %u has non-acyclic parent %u",
                            (unsigned)i, (unsigned)(e != NULL ? e->parent : 0));
            }
            if (ncodes > 0 && e->code >= ncodes) {
                return fail(msg, size, "JitLocEntry %u has out-of-range code %u",
                            (unsigned)i, (unsigned)e->code);
            }
        }
        for (uint32_t k = 0; k < ir->nins; k++) {
            JitLocId loc = ir->locs != NULL ? ir->locs[k] : JIT_LOC_NONE;
            if (loc == JIT_LOC_NONE || loc >= loc_n) {
                return fail(msg, size, "%%%u: missing or out-of-range JitLocId %u",
                            (unsigned)k, (unsigned)loc);
            }
        }
    }
    return _PyJitIR_VerifyPassesDebug(ir, msg, size);
}

int
_PyJitIR_Verify(const _PyJitIR *ir, char *msg, size_t size)
{
    flush_state fs = {.epoch = 1};
    if (_PyJitFrameKeys_Build(&fs.fk, ir) < 0 ||
        (fs.key_epoch = _PyJitZone_Alloc(ir->zone, (fs.fk.total + 1) * sizeof(uint32_t)))
            == NULL ||
        (fs.key_value = _PyJitZone_Alloc(ir->zone, (fs.fk.total + 1) * sizeof(_PyJitRef)))
            == NULL ||
        (fs.key_stamp = _PyJitZone_Alloc(ir->zone, (fs.fk.total + 1) * sizeof(uint32_t)))
            == NULL ||
        (fs.retired = _PyJitZone_Alloc(ir->zone, (ir->nins + 1) * sizeof(uint32_t)))
            == NULL ||
        (fs.last_snap = _PyJitZone_Alloc(ir->zone, (ir->nins + 1) * sizeof(uint16_t)))
            == NULL ||
        (fs.rel_seen = _PyJitZone_Alloc(ir->zone, (ir->nins + 1) * sizeof(uint32_t)))
            == NULL) {
        return fail(msg, size, "out of memory");
    }
    memset(fs.last_snap, 0xFF, (ir->nins + 1) * sizeof(uint16_t));
    return verify_linear(ir, &fs, msg, size);
}

#endif  /* _PY_JIT_SUPPORTED */
