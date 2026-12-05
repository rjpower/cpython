/* Generic .rop template expander for the M8 method JIT (Python/method_expand.c).
 *
 * Expands each lowerable IR word of a _PyCodeExec directly from its _PyTraceTpl
 * (Python/generated_trace_templates.h) into block-local _PyTraceIR blocks
 * connected by flat CFG edges (M8Block).
 *
 * Canonical memory invariant:
 *   Every Python frame slot lives in frame->slots[s] at every block boundary,
 *   branch, C call, guard, and exit.  Writes (HOME_WRITE, HOME_CLEAR, TAKE,
 *   EVICT) update frame->slots[s] immediately, so guard misses and exceptions
 *   require zero snapshot reconstruction.  Template-internal cross-block SSA
 *   values travel in dedicated stack slots ([rsp + tpl_off + 8 * idx]) via
 *   trace.Slot(0). */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_finalizer_queue.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_ir.h"
#include "pycore_object.h"
#include "pycore_rop_metadata.h"
#include "pycore_trace.h"
#include "pycore_trace_ir.h"
#include "pycore_value.h"

#ifdef _PY_JIT_SUPPORTED

#include "method_jit_internal.h"
#include "trace_template.h"

#define M8_MAX_TPL_BLOCKS 128
#define M8_REF_RECIPE 0xF000u

/* ---- Block-local IR emission helpers ----------------------------------- */

typedef struct {
    M8Method *m;
    int32_t bid;
    _PyTraceRef thread;
    _PyTraceRef frame;
    _PyTraceRef tpl_base;
    uint8_t ip_published;
    uint8_t frame_retired;
    uint32_t py_word;
} BlockEmit;

static inline M8Block *
be_block(BlockEmit *be)
{
    return &be->m->blocks[be->bid];
}

static void
be_init(BlockEmit *be, M8Method *m, int32_t bid, uint32_t py_word, uint8_t frame_retired)
{
    be->m = m;
    be->bid = bid;
    be->thread = _PyTRACE_NO_REF;
    be->frame = _PyTRACE_NO_REF;
    be->tpl_base = _PyTRACE_NO_REF;
    be->ip_published = 0;
    be->frame_retired = frame_retired;
    be->py_word = py_word;
}

static _PyTraceRef
be_emit(BlockEmit *be, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (be->m->failed) {
        return _PyTRACE_NO_REF;
    }
    _PyTraceRef dummy = 0;
    _PyTraceIR *ir = be_block(be)->ir;
    _PyTraceRef r = _PyTraceIR_Emit(ir, proto, args != NULL ? args : &dummy);
    if (r == _PyTRACE_NO_REF || ir->error) {
        be->m->failed = 1;
        return _PyTRACE_NO_REF;
    }
    return r;
}

static _PyTraceRef
be_const(BlockEmit *be, uint8_t rep, int64_t val)
{
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_trace_Const,
        .rep = rep,
        .nargs = 0,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .imm = val,
    };
    return be_emit(be, &ins, NULL);
}

static _PyTraceRef
be_thread(BlockEmit *be)
{
    if (be->thread == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_trace_Thread,
            .rep = _PyTRACE_REP_PTR,
            .nargs = 0,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        be->thread = be_emit(be, &ins, NULL);
    }
    return be->thread;
}

static _PyTraceRef
be_frame(BlockEmit *be)
{
    if (be->frame == _PyTRACE_NO_REF) {
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_trace_Frame,
            .rep = _PyTRACE_REP_PTR,
            .nargs = 0,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        be->frame = be_emit(be, &ins, NULL);
    }
    return be->frame;
}

static _PyTraceRef
be_tpl_base(BlockEmit *be)
{
    if (be->tpl_base == _PyTRACE_NO_REF) {
        /* trace.Slot(0) in method_jit mode returns
         * rsp + tpl_off - offsetof(PyDictValues, values) */
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_trace_Slot,
            .rep = _PyTRACE_REP_PTR,
            .nargs = 0,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
            .imm = 0,
        };
        be->tpl_base = be_emit(be, &ins, NULL);
    }
    return be->tpl_base;
}

static _PyTraceRef
be_load_tpl(BlockEmit *be, uint16_t slot, uint8_t rep)
{
    _PyTraceRef base = be_tpl_base(be);
    _PyTraceRef args[1] = {base};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField,
        .rep = rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_WORD : rep,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values,
        .imm = (int64_t)slot,
    };
    return be_emit(be, &ins, args);
}

static void
be_store_tpl(BlockEmit *be, uint16_t slot, _PyTraceRef val)
{
    if (val == _PyTRACE_NO_REF) {
        val = be_const(be, _PyTRACE_REP_WORD, 0);
    }
    _PyTraceRef base = be_tpl_base(be);
    _PyTraceRef args[2] = {base, val};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_InitField,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 2,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values,
        .imm = (int64_t)slot,
    };
    (void)be_emit(be, &ins, args);
}

static _PyTraceRef
be_load_home(BlockEmit *be, int slot)
{
    _PyTraceRef frame = be_frame(be);
    _PyTraceRef args[1] = {frame};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField,
        .rep = _PyTRACE_REP_WORD,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_slots,
        .imm = (int64_t)slot,
    };
    return be_emit(be, &ins, args);
}

static void
be_store_home(BlockEmit *be, int slot, _PyTraceRef val)
{
    _PyTraceRef frame = be_frame(be);
    _PyTraceRef args[2] = {frame, val};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_InitField,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 2,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_slots,
        .imm = (int64_t)slot,
    };
    (void)be_emit(be, &ins, args);
}

static void
be_publish_ip(BlockEmit *be)
{
    if (be->ip_published || be->frame_retired) {
        return;
    }
    _PyTraceRef frame = be_frame(be);
    _PyTraceRef ip = be_const(be, _PyTRACE_REP_PTR,
                              (int64_t)(uintptr_t)&be->m->words[be->py_word]);
    _PyTraceRef args[2] = {frame, ip};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_StoreField,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 2,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_instr_ptr,
        .imm = -1,
    };
    (void)be_emit(be, &ins, args);
    be->ip_published = 1;
}

static _PyTraceRef
be_dup(BlockEmit *be, _PyTraceRef v)
{
    _PyTraceRef args[1] = {v};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_own_Dup,
        .rep = _PyTRACE_REP_WORD,
        .nargs = 1,
        .own = _PyTRACE_OWN_OWNED,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
    };
    return be_emit(be, &ins, args);
}

static void
be_close(BlockEmit *be, _PyTraceRef v)
{
    be_publish_ip(be);
    be->m->has_close = 1;
    _PyTraceRef args[1] = {v};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_own_Close,
        .rep = _PyTRACE_REP_NONE,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
    };
    (void)be_emit(be, &ins, args);
}

/* ---- Word-level template expansion state ------------------------------- */

typedef struct {
    uint16_t field[MAX_RECIPE_FIELDS];
    int16_t tpl_slot[MAX_RECIPE_FIELDS];  // cross-block storage slot
    uint8_t rep[MAX_RECIPE_FIELDS];
    int n;
} M8Recipe;

typedef struct {
    M8Method *m;
    uint32_t w;
    uint32_t wlen;
    const _PyTraceTpl *tpl;
    int64_t consts[_PyTRACE_TPL_NCONSTS];
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t opd_local[_PyTRACE_TPL_MAX_OPERANDS];
    uint8_t is_return_arm;
    uint8_t had_effect;
    uint8_t force_cold;
    int32_t entry_bid;
    int32_t raw_miss_bid;  /* >= 0 when expanding a cold generic miss fallback */

    /* Per-template-block state */
    int32_t tb_block[M8_MAX_TPL_BLOCKS];
    uint8_t tb_reach[M8_MAX_TPL_BLOCKS];
    uint8_t tb_cold[M8_MAX_TPL_BLOCKS];
    uint8_t tb_pure_miss[M8_MAX_TPL_BLOCKS];
    uint8_t tb_retired[M8_MAX_TPL_BLOCKS];
    uint8_t tb_inline[M8_MAX_TPL_BLOCKS];
    int16_t tb_inline_next[M8_MAX_TPL_BLOCKS];
    int16_t tb_root[M8_MAX_TPL_BLOCKS];

    /* Cross-block template value slots: -1 if local to one block, else 0.. */
    int16_t val_slot[_PyTRACE_TPL_MAX_VALUES];
    uint8_t val_rep[_PyTRACE_TPL_MAX_VALUES];
    /* Block-local SSA ref for each template value (reset per template block) */
    _PyTraceRef cur_val[_PyTRACE_TPL_MAX_VALUES];
    /* Which template value is a compile-time recipe (-1 or 0..nrecipes-1) */
    int8_t val_recipe[_PyTRACE_TPL_MAX_VALUES];

    M8Recipe recipes[MAX_RECIPES];
    int nrecipes;

    /* Pending old owners from PUBLISH_ITEMS / TAKE_HOMES for CLOSE_ITEMS */
    int16_t items_old_slot[MAX_PENDING];
    int nitems_old;

    uint16_t next_slot;

    /* Defer fb.RecordCallTarget past fb.Tick so a due tick that exits to
     * _PyEval_JitInterpret / _PyEval_JitMiss does not double-count the call. */
    uint8_t defer_record_call;
    uint8_t pending_record_call;
    int16_t record_fn_slot;
    int16_t record_fb_slot;
} WordCtx;

static int16_t
alloc_tpl_slot(WordCtx *wc)
{
    int16_t s = (int16_t)wc->next_slot++;
    if (wc->next_slot > wc->m->max_tpl_slots) {
        wc->m->max_tpl_slots = wc->next_slot;
    }
    return s;
}

static int
span_first(const WordCtx *wc, int i)
{
    int first = 0;
    for (int p = TPL_OPERAND(wc->tpl, i)->prior; p != _PyTRACE_TPL_NO_OPERAND;
         p = TPL_OPERAND(wc->tpl, p)->prior) {
        first += (int)wc->opd[p];
    }
    return first;
}

static int
span_slot(const WordCtx *wc, int i, int j)
{
    const _PyTraceTplOperand *o = TPL_OPERAND(wc->tpl, i);
    return _PyIR_SpanElementAt(&wc->m->words[wc->w], o->nhead, o->fixed,
                               span_first(wc, i) + j);
}

static const _PyFbHeader *
word_fb_entry(const WordCtx *wc)
{
    for (int i = 0; i < wc->tpl->noperands; i++) {
        if (TPL_OPERAND(wc->tpl, i)->kind == _PyTRACE_TPLOPD_FB) {
            return _PyIR_FbEntry(wc->m->words, (uint32_t)wc->opd[i]);
        }
    }
    return NULL;
}

static int32_t
target_word_block(M8Method *m, uint32_t target_w)
{
    if (target_w >= m->nwords) {
        return _PyMethodJit_GetInterpretBlock(m, target_w);
    }
    if (m->winfo[target_w].lowered && m->winfo[target_w].entry_block >= 0) {
        return m->winfo[target_w].entry_block;
    }
    return _PyMethodJit_GetInterpretBlock(m, target_w);
}

/* ---- Pre-check: can M8 lower word w natively? -------------------------- */

static int
tpl_arg_in_bounds(const M8Method *m, const _PyTraceTplArg *a,
                  const uint64_t *opd)
{
    if (a->kind == _PyTRACE_TPLARG_NAME) {
        if (m->code->co_names == NULL || !PyTuple_Check(m->code->co_names) ||
            opd[a->index] >= (uint64_t)PyTuple_GET_SIZE(m->code->co_names)) {
            return 0;
        }
    }
    else if (a->kind == _PyTRACE_TPLARG_TARGET) {
        if (opd[a->index] >= m->nwords) {
            return 0;
        }
    }
    return 1;
}

static int
can_lower_template(const M8Method *m, uint32_t w, int handler)
{
    const _PyTraceTpl *t = template_of(handler);
    if (t == NULL || t->backedge ||
        t->nblocks == 0 || t->nblocks > M8_MAX_TPL_BLOCKS ||
        t->nvalues > _PyTRACE_TPL_MAX_VALUES) {
        return 0;
    }
    uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    if (wlen == 0 || w + wlen > m->nwords) {
        return 0;
    }
    if (t->size != 0 && t->size > wlen) {
        return 0;
    }
    uint64_t opd[_PyTRACE_TPL_MAX_OPERANDS] = {0};
    const _PyIRWord *wp = &m->words[w];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        if (o->kind == _PyTRACE_TPLOPD_CALL_HOME) {
            continue;
        }
        if ((uint32_t)(o->offset + o->bits) > wlen * 64u) {
            return 0;
        }
        uint64_t v = field_bits(wp, o->offset, o->bits);
        if (o->kind == _PyTRACE_TPLOPD_TARGET) {
            int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                  64 - o->bits);
            int64_t tgt = (int64_t)w + 1 + d;
            if (tgt < 0 || (uint64_t)tgt >= m->nwords) {
                return 0;
            }
            opd[i] = (uint64_t)tgt;
        }
        else {
            opd[i] = v;
        }
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            for (int j = 0; j < op->nargs; j++) {
                if (!tpl_arg_in_bounds(m, TPL_ARG(t, op, j), opd)) {
                    return 0;
                }
            }
            switch (op->code) {
                case _PyTRACE_TPL_UNSUPPORTED:
                    return 0;
                case _PyTRACE_TPL_OP: {
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    if (info->lowering == _PyTRACE_LOWER_NONE || info->held != 0) {
                        return 0;
                    }
                    if (!is_field_op(op->op) && info->ncases > 1) {
                        return 0;
                    }
                    break;
                }
                case _PyTRACE_TPL_CASES: {
                    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
                    if (info->lowering == _PyTRACE_LOWER_NONE || info->held != 0) {
                        return 0;
                    }
                    if (info->lowering == _PyTRACE_LOWER_CALL) {
                        if (info->ncases == 0 || info->ncases > M8_MAX_CASES ||
                            op->flags > info->ncases || info->outcomes == NULL) {
                            return 0;
                        }
                    }
                    else if (info->lowering == _PyTRACE_LOWER_MACHINE) {
                        /* Checked ALU/float machine ops: 2 cases (fits/cold)
                         * or 3 cases (FloorDivChecked/LshiftChecked, cold ->
                         * interpret) */
                        if (info->ncases < 2 || info->ncases > M8_MAX_CASES) {
                            return 0;
                        }
                    }
                    else {
                        return 0;
                    }
                    for (int ei = 0; ei < op->flags; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            if (!tpl_arg_in_bounds(m, TPL_EDGE_ARG(t, e, j), opd)) {
                                return 0;
                            }
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_BRANCH:
                case _PyTRACE_TPL_GOTO: {
                    int nedges = op->code == _PyTRACE_TPL_BRANCH ? 2 : 1;
                    for (int ei = 0; ei < nedges; ei++) {
                        const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                        for (int j = 0; j < e->nargs; j++) {
                            if (!tpl_arg_in_bounds(m, TPL_EDGE_ARG(t, e, j), opd)) {
                                return 0;
                            }
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_EXIT:
                    if (op->aux != 0 && op->aux != 1 &&
                        op->aux != _PyTRACE_TPL_EXIT_RAISE &&
                        op->aux != _PyTRACE_TPL_EXIT_REDIRECT &&
                        op->aux != _PyTRACE_TPL_EXIT_ENTER &&
                        op->aux != _PyTRACE_TPL_EXIT_RETURN) {
                        return 0;
                    }
                    if (op->aux == 1 && opd[TPL_ARG(t, op, 0)->index] >= m->nwords) {
                        return 0;
                    }
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (op->flags != _PyTRACE_TPL_NO_OPERAND) {
                        /* Span TakeRange needs constant first/count */
                        const _PyTraceTplArg *af = TPL_ARG(t, op, 2);
                        const _PyTraceTplArg *an = TPL_ARG(t, op, 3);
                        if ((af->kind != _PyTRACE_TPLARG_CONST &&
                             af->kind != _PyTRACE_TPLARG_IMM) ||
                            (an->kind != _PyTRACE_TPLARG_CONST &&
                             an->kind != _PyTRACE_TPLARG_IMM)) {
                            return 0;
                        }
                    }
                    break;
                default:
                    break;
            }
        }
    }
    return 1;
}

int
_PyMethodJit_CanLowerWord(const M8Method *m, uint32_t w)
{
    int handler = IR_HANDLER(m->words[w]);
    if (handler == ROP_HANDLER_Jump_Warm) {
        int tgt = _PyMethodJit_StaticTarget(m->words, w);
        return tgt >= 0 && (uint32_t)tgt < m->nwords;
    }
    if (handler == ROP_HANDLER_Start_Frame) {
        int tgt = _PyMethodJit_StaticTarget(m->words, w);
        return tgt >= 0 && (uint32_t)tgt < m->nwords && w + 1 < m->nwords;
    }
    if (handler == ROP_HANDLER_Resume_Poll || handler == ROP_HANDLER_Resume_Warm) {
        return w + 1 < m->nwords;
    }
    if (handler == ROP_HANDLER_Call_PolyExact) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
        return wlen > 0 && w + wlen <= m->nwords;
    }
    if (handler == ROP_HANDLER_Unpack_Tuple
#ifndef Py_GIL_DISABLED
        || handler == ROP_HANDLER_Unpack_List
#endif
       ) {
        uint32_t wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
        uint32_t count = IR_A(m->words[w]);
        return wlen > 0 && w + wlen <= m->nwords && count <= _PY_ROP_PARK;
    }
    return can_lower_template(m, w, handler);
}

/* ---- Special fast lowerings: Jump.Warm and Start.Frame ----------------- */

static int
expand_jump_warm(M8Method *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyMethodJit_StaticTarget(m->words, w);
    assert(tgt >= 0 && (uint32_t)tgt < m->nwords);
    int32_t tgt_block = target_word_block(m, (uint32_t)tgt);
    if (tgt_block < 0) {
        return -1;
    }
    M8Block *b = &m->blocks[bid];
    b->term = M8_TERM_JUMP_WARM;
    b->warm_word = w;
    b->warm_target = (uint32_t)tgt;
    b->succ[0] = tgt_block;
    b->site_idx = m->winfo[w].site_idx;
    return 0;
}

static int
expand_start_frame(M8Method *m, uint32_t w)
{
    int32_t bid = m->winfo[w].entry_block;
    int tgt = _PyMethodJit_StaticTarget(m->words, w);
    int32_t entry_blk = target_word_block(m, (uint32_t)tgt);
    int32_t resume_blk = target_word_block(m, w + 1);
    int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
    if (entry_blk < 0 || resume_blk < 0 || slow_blk < 0) {
        return -1;
    }
    /* Block 0: check frame->depth <= tstate->depth_soft BEFORE InitImage;
     * slow path cleanly falls back to Start.Frame in evaluator. */
    BlockEmit be;
    be_init(&be, m, bid, w, 0);
    _PyTraceRef tstate = be_thread(&be);
    _PyTraceRef frame = be_frame(&be);
    _PyTraceRef a_soft[1] = {tstate};
    _PyTraceIns ins_soft = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Thread_depth_soft, .imm = -1,
    };
    _PyTraceRef soft = be_emit(&be, &ins_soft, a_soft);
    _PyTraceRef a_depth[1] = {frame};
    _PyTraceIns ins_depth = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Frame_depth, .imm = -1,
    };
    _PyTraceRef depth = be_emit(&be, &ins_depth, a_depth);
    _PyTraceRef a_le[2] = {depth, soft};
    _PyTraceIns ins_le = {
        .op = _PyTRACE_OP_arith_Le, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef fast = be_emit(&be, &ins_le, a_le);

    int32_t fast_bid = _PyMethodJit_NewBlock(m, -1, 0);
    if (fast_bid < 0) {
        return -1;
    }
    be_block(&be)->term = M8_TERM_BRANCH;
    be_block(&be)->cond = fast;
    be_block(&be)->succ[0] = fast_bid;
    be_block(&be)->succ[1] = slow_blk;

    /* Fast block: frame.InitImage(frame); skips = frame.StartEntry(tstate, frame, &words[1]) */
    be_init(&be, m, fast_bid, w, 0);
    tstate = be_thread(&be);
    frame = be_frame(&be);
    _PyTraceRef a_init[1] = {frame};
    _PyTraceIns ins_init = {
        .op = _PyTRACE_OP_frame_InitImage, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    (void)be_emit(&be, &ins_init, a_init);
    _PyTraceRef next_head = be_const(&be, _PyTRACE_REP_PTR,
                                     (int64_t)(uintptr_t)&m->words[w + 1]);
    _PyTraceRef a_se[3] = {tstate, frame, next_head};
    _PyTraceIns ins_se = {
        .op = _PyTRACE_OP_frame_StartEntry, .rep = _PyTRACE_REP_BOOL, .nargs = 3,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef skips = be_emit(&be, &ins_se, a_se);
    be_block(&be)->term = M8_TERM_BRANCH;
    be_block(&be)->cond = skips;
    be_block(&be)->succ[0] = entry_blk;
    be_block(&be)->succ[1] = resume_blk;
    return m->failed ? -1 : 0;
}

/* Load an 8-byte value with given rep from pointer ptr_ref via InlineValues.values[0] */
static _PyTraceRef
be_load_at_ptr(BlockEmit *be, _PyTraceRef ptr_ref, uint8_t rep)
{
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef neg = be_const(be, _PyTRACE_REP_I64, -(int64_t)f->offset);
    _PyTraceRef a0[2] = {ptr_ref, neg};
    _PyTraceIns ins0 = {
        .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef base = be_emit(be, &ins0, a0);
    _PyTraceRef a1[1] = {base};
    _PyTraceIns ins1 = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = rep, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_InlineValues_values, .imm = 0,
    };
    return be_emit(be, &ins1, a1);
}

static _PyTraceRef
be_load_word_at_ptr(BlockEmit *be, _PyTraceRef ptr_ref)
{
    return be_load_at_ptr(be, ptr_ref, _PyTRACE_REP_WORD);
}

/* Resume.Poll / Resume.Warm: check tstate->eval_breaker == code->_co_instrumentation_version.
 * Since _co_instrumentation_version always has (_PY_EVAL_EVENTS_MASK) bits clear,
 * equality proves BOTH instrumentation is current AND no eval-breaker events are
 * pending (matching _PyRop_InstrumentationCurrent + _PyFrame_CodeInstrumentationVersion).
 * On mismatch (stale instrumentation or pending event), exit cleanly to interpret. */
static int
expand_resume_poll(M8Method *m, uint32_t w)
{
    static_assert(sizeof(m->code->_co_instrumentation_version) == sizeof(int64_t),
                  "_co_instrumentation_version must be 64-bit");
    int32_t bid = m->winfo[w].entry_block;
    int32_t next_blk = target_word_block(m, w + 1);
    int32_t slow_blk = _PyMethodJit_GetInterpretBlock(m, w);
    if (next_blk < 0 || slow_blk < 0) {
        return -1;
    }
    BlockEmit be;
    be_init(&be, m, bid, w, 0);
    _PyTraceRef tstate = be_thread(&be);
    _PyTraceRef a_brk[1] = {tstate};
    _PyTraceIns ins_brk = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_I64, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Thread_eval_breaker, .imm = -1,
    };
    _PyTraceRef breaker = be_emit(&be, &ins_brk, a_brk);
    _PyTraceRef ver_ptr = be_const(&be, _PyTRACE_REP_PTR,
                                   (int64_t)(uintptr_t)&m->code->_co_instrumentation_version);
    _PyTraceRef version = be_load_at_ptr(&be, ver_ptr, _PyTRACE_REP_I64);
    _PyTraceRef a_eq[2] = {breaker, version};
    _PyTraceIns ins_eq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef current = be_emit(&be, &ins_eq, a_eq);
    be_block(&be)->term = M8_TERM_BRANCH;
    be_block(&be)->cond = current;
    be_block(&be)->succ[0] = next_blk;
    be_block(&be)->succ[1] = slow_blk;
    return m->failed ? -1 : 0;
}

/* Call.PolyExact: call.PolyProbe -> Exact (PushPolyExact) | Bound (PushPolyBoundExact) | Miss */
static int
expand_call_poly_exact(M8Method *m, uint32_t w)
{
    _PyIRWord head = m->words[w];
    uint32_t wlen = (uint32_t)_PyIR_WordLength(head);
    int dst_slot = (int)IR_A(head);
    int fn_slot = (int)IR_B(head);
    int fn_local = (head & IR_F_LOCAL_B) != 0;
    const _PyFbHeader *fb = _PyIR_FbEntry(m->words, (uint32_t)IR_D(head));

    int32_t entry_bid = m->winfo[w].entry_block;
    int32_t exact_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t bound_bid = _PyMethodJit_NewBlock(m, -1, 0);
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    if (exact_bid < 0 || bound_bid < 0 || miss_bid < 0) {
        return -1;
    }
    if (m->max_tpl_slots < 1) {
        m->max_tpl_slots = 1;
    }

    /* Entry: call.PolyProbe(tstate, frame, fn_v, &words[w], fb) */
    BlockEmit be;
    be_init(&be, m, entry_bid, w, 0);
    _PyTraceRef tstate = be_thread(&be);
    _PyTraceRef frame = be_frame(&be);
    _PyTraceRef fn_v = be_load_home(&be, fn_slot);
    _PyTraceRef site = be_const(&be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
    _PyTraceRef fb_ref = be_const(&be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)fb);
    M8Block *eb = be_block(&be);
    eb->term = M8_TERM_CASES;
    eb->call_op = _PyTRACE_OP_call_PolyProbe;
    eb->call_nargs = 5;
    eb->ncases = 3;
    eb->drain_after = 0;
    eb->call_out_slot = _PyTRACE_NO_REF;
    eb->call_args[0] = tstate;
    eb->call_args[1] = frame;
    eb->call_args[2] = fn_v;
    eb->call_args[3] = site;
    eb->call_args[4] = fb_ref;
    eb->succ[0] = exact_bid;
    eb->succ[1] = bound_bid;
    eb->succ[2] = miss_bid;
    eb->payload_slot[0] = 0;
    eb->payload_slot[1] = 0;
    eb->payload_slot[2] = -1;

    /* Exact & Bound paths: take fn, call PushPolyExact / PushPolyBoundExact, enter child */
    int32_t bids[2] = {exact_bid, bound_bid};
    uint16_t push_ops[2] = {
        _PyTRACE_OP_call_PushPolyExact,
        _PyTRACE_OP_call_PushPolyBoundExact,
    };
    for (int k = 0; k < 2; k++) {
        be_init(&be, m, bids[k], w, 0);
        tstate = be_thread(&be);
        frame = be_frame(&be);
        _PyTraceRef func = be_load_home(&be, fn_slot);
        if (fn_local) {
            func = be_dup(&be, func);
        }
        else {
            be_store_home(&be, fn_slot, be_const(&be, _PyTRACE_REP_WORD, 0));
        }
        _PyTraceRef ce = be_load_tpl(&be, 0, _PyTRACE_REP_PTR);
        site = be_const(&be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)&m->words[w]);
        _PyTraceRef pa[5] = {tstate, frame, func, site, ce};
        _PyTraceIns pins = {
            .op = push_ops[k], .rep = _PyTRACE_REP_PTR, .nargs = 5,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        _PyTraceRef child = be_emit(&be, &pins, pa);

        _PyTraceRef rs_val = be_const(&be, _PyTRACE_REP_I64, (int64_t)dst_slot);
        _PyTraceRef a_rs[2] = {frame, rs_val};
        _PyTraceIns i_rs = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_return_slot, .imm = -1,
        };
        (void)be_emit(&be, &i_rs, a_rs);

        _PyTraceRef next_pc = be_const(&be, _PyTRACE_REP_PTR,
                                       (int64_t)(uintptr_t)&m->words[w + wlen]);
        _PyTraceRef a_rp[2] = {frame, next_pc};
        _PyTraceIns i_rp = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Frame_return_pc, .imm = -1,
        };
        (void)be_emit(&be, &i_rp, a_rp);

        _PyTraceRef a_cf[2] = {tstate, child};
        _PyTraceIns i_cf = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_Thread_current_frame, .imm = -1,
        };
        (void)be_emit(&be, &i_cf, a_cf);

        be_publish_ip(&be);
        M8Block *b = be_block(&be);
        b->term = M8_TERM_EXIT_DISPATCH;
        b->disp_frame = child;
        b->disp_pc = _PyTRACE_NO_REF;
    }
    return m->failed ? -1 : 0;
}

/* Forward declaration used by expand_unpack_seq */
static void wc_decode_operands(WordCtx *wc);

/* Unpack.Tuple / Unpack.List (GIL, n <= _PY_ROP_PARK): single hot block */
static int
expand_unpack_seq(M8Method *m, uint32_t w, int is_list)
{
    WordCtx wc;
    memset(&wc, 0, sizeof(wc));
    wc.m = m;
    wc.w = w;
    wc.tpl = template_of(m->winfo[w].handler);
    wc.wlen = (uint32_t)_PyIR_WordLength(m->words[w]);
    wc_decode_operands(&wc);

    int src_slot = (int)wc.opd[0];
    int src_local = wc.opd_local[0];
    int n = (int)wc.opd[1];
    assert(n >= 0 && n <= _PY_ROP_PARK);

    int32_t bid = m->winfo[w].entry_block;
    int32_t miss_bid = _PyMethodJit_GetMissBlock(m, w);
    int32_t next_bid = target_word_block(m, w + wc.wlen);
    if (miss_bid < 0 || next_bid < 0) {
        return -1;
    }

    BlockEmit be;
    be_init(&be, m, bid, w, 0);
    _PyTraceRef v = be_load_home(&be, src_slot);

    /* Guard 1: val.IsObject(v) */
    _PyTraceRef a_iso[1] = {v};
    _PyTraceIns i_iso = {
        .op = _PyTRACE_OP_val_IsObject, .rep = _PyTRACE_REP_BOOL, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef is_obj = be_emit(&be, &i_iso, a_iso);
    int g0 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g0 < 0) {
        return -1;
    }
    _PyTraceRef ga0[1] = {is_obj};
    _PyTraceIns gi0 = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g0,
    };
    (void)be_emit(&be, &gi0, ga0);

    /* Guard 2: ob_type == &PyList_Type / &PyTuple_Type */
    _PyTraceRef a_aso[1] = {v};
    _PyTraceIns i_aso = {
        .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef obj = be_emit(&be, &i_aso, a_aso);
    _PyTraceRef a_tp[1] = {obj};
    _PyTraceIns i_tp = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = _PyTRACE_FIELD_Object_type, .imm = -1,
    };
    _PyTraceRef tp = be_emit(&be, &i_tp, a_tp);
    _PyTraceRef want_tp = be_const(&be, _PyTRACE_REP_PTR,
        (int64_t)(uintptr_t)(is_list ? &PyList_Type : &PyTuple_Type));
    _PyTraceRef a_tpeq[2] = {tp, want_tp};
    _PyTraceIns i_tpeq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef tp_ok = be_emit(&be, &i_tpeq, a_tpeq);
    int g1 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g1 < 0) {
        return -1;
    }
    _PyTraceRef ga1[1] = {tp_ok};
    _PyTraceIns gi1 = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g1,
    };
    (void)be_emit(&be, &gi1, ga1);

    /* Guard 3: ob_size == n */
    _PyTraceRef a_sz[1] = {obj};
    _PyTraceIns i_sz = {
        .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_SIZE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        .field = is_list ? _PyTRACE_FIELD_List_size : _PyTRACE_FIELD_Tuple_size,
        .imm = -1,
    };
    _PyTraceRef sz = be_emit(&be, &i_sz, a_sz);
    _PyTraceRef want_sz = be_const(&be, _PyTRACE_REP_SIZE, (int64_t)n);
    _PyTraceRef a_szeq[2] = {sz, want_sz};
    _PyTraceIns i_szeq = {
        .op = _PyTRACE_OP_arith_Eq, .rep = _PyTRACE_REP_BOOL, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef sz_ok = be_emit(&be, &i_szeq, a_szeq);
    int g2 = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
    if (g2 < 0) {
        return -1;
    }
    _PyTraceRef ga2[1] = {sz_ok};
    _PyTraceIns gi2 = {
        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = (uint16_t)g2,
    };
    (void)be_emit(&be, &gi2, ga2);

    /* Items pointer: list->ob_item or &tuple->ob_item[0] */
    _PyTraceRef items;
    if (is_list) {
        _PyTraceRef a_it[1] = {obj};
        _PyTraceIns i_it = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_List_items, .imm = -1,
        };
        items = be_emit(&be, &i_it, a_it);
    }
    else {
        _PyTraceRef off = be_const(&be, _PyTRACE_REP_I64,
                                   (int64_t)offsetof(PyTupleObject, ob_item));
        _PyTraceRef a_it[2] = {obj, off};
        _PyTraceIns i_it = {
            .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
        };
        items = be_emit(&be, &i_it, a_it);
    }

    /* Take temporary source BEFORE writing destinations (matches HOME_TAKE order) */
    _PyTraceRef taken_src = _PyTRACE_NO_REF;
    if (!src_local) {
        taken_src = v;
        be_store_home(&be, src_slot, be_const(&be, _PyTRACE_REP_WORD, 0));
    }

    /* Publish items into destination slots, saving old owners */
    const _PyTraceFieldInfo *ivf = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
    _PyTraceRef neg = be_const(&be, _PyTRACE_REP_I64, -(int64_t)ivf->offset);
    _PyTraceRef a_base[2] = {items, neg};
    _PyTraceIns i_base = {
        .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
    };
    _PyTraceRef base = be_emit(&be, &i_base, a_base);

    _PyTraceRef old_refs[_PY_ROP_PARK];
    for (int k = 0; k < n; k++) {
        int slot = span_slot(&wc, 1, k);
        old_refs[k] = be_load_home(&be, slot);
        _PyTraceRef la[1] = {base};
        _PyTraceIns li = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = _PyTRACE_FIELD_InlineValues_values, .imm = k,
        };
        _PyTraceRef item = be_emit(&be, &li, la);
        _PyTraceRef dup = be_dup(&be, item);
        be_store_home(&be, slot, dup);
    }

    /* Close old destination owners, then temporary source */
    for (int k = 0; k < n; k++) {
        be_close(&be, old_refs[k]);
    }
    if (taken_src != _PyTRACE_NO_REF) {
        be_close(&be, taken_src);
    }

    be_block(&be)->term = M8_TERM_JUMP;
    be_block(&be)->succ[0] = next_bid;
    return m->failed ? -1 : 0;
}

/* ---- Generic template expansion ---------------------------------------- */

static void
wc_decode_operands(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyIRWord *w = &wc->m->words[wc->w];
    for (int i = 0; i < t->noperands; i++) {
        const _PyTraceTplOperand *o = TPL_OPERAND(t, i);
        uint64_t v = field_bits(w, o->offset, o->bits);
        switch (o->kind) {
            case _PyTRACE_TPLOPD_HOME:
                wc->opd[i] = v + o->part;
                wc->opd_local[i] = o->local == 1 ||
                                   (o->local == 0 && ((w[0] >> o->flag) & 1));
                break;
            case _PyTRACE_TPLOPD_TARGET: {
                int64_t d = Py_ARITHMETIC_RIGHT_SHIFT(int64_t, (int64_t)(v << (64 - o->bits)),
                                                      64 - o->bits);
                wc->opd[i] = (uint64_t)((int64_t)wc->w + 1 + d);
                break;
            }
            case _PyTRACE_TPLOPD_CALL_HOME:
                wc->opd[i] = (uint64_t)_PyIR_CallOperand(
                    w, _PyIR_CallHasSelf(w[0]) + (int)o->offset - 1);
                wc->opd_local[i] = 0;
                break;
            default:
                wc->opd[i] = v;
                break;
        }
    }
}

/* Read template value index v into the current block (reusing local SSA ref
 * if defined in this block, else loading from its tpl_slot). */
static _PyTraceRef
wc_read_val(WordCtx *wc, BlockEmit *be, uint16_t v)
{
    if (wc->cur_val[v] != _PyTRACE_NO_REF) {
        return wc->cur_val[v];
    }
    if (wc->val_recipe[v] >= 0) {
        return (_PyTraceRef)(M8_REF_RECIPE + (uint32_t)wc->val_recipe[v]);
    }
    if (wc->val_slot[v] >= 0) {
        _PyTraceRef r = be_load_tpl(be, (uint16_t)wc->val_slot[v], wc->val_rep[v]);
        wc->cur_val[v] = r;
        return r;
    }
    /* Value was a local home that HOME_TAKE did not take -> NULL / unused */
    return _PyTRACE_NO_REF;
}

/* Record definition of template value v in current block; spills to tpl_slot
 * immediately if v is used across template blocks. */
static void
wc_def_val(WordCtx *wc, BlockEmit *be, uint16_t v, _PyTraceRef r)
{
    wc->cur_val[v] = r;
    if (wc->val_slot[v] >= 0 && r < M8_REF_RECIPE) {
        be_store_tpl(be, (uint16_t)wc->val_slot[v], r);
    }
}

static _PyTraceRef
wc_arg_ref(WordCtx *wc, BlockEmit *be, const _PyTraceTplArg *a, uint8_t rep)
{
    switch (a->kind) {
        case _PyTRACE_TPLARG_VALUE:
            return wc_read_val(wc, be, a->index);
        case _PyTRACE_TPLARG_CONST:
            return be_const(be, rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_I64 : rep,
                            wc->consts[a->index]);
        case _PyTRACE_TPLARG_IMM:
            return be_const(be, rep == _PyTRACE_REP_NONE ? _PyTRACE_REP_I64 : rep,
                            (int64_t)wc->opd[a->index]);
        case _PyTRACE_TPLARG_TARGET:
            return be_const(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)&wc->m->words[wc->opd[a->index]]);
        case _PyTRACE_TPLARG_FB:
            return be_const(be, _PyTRACE_REP_PTR, (int64_t)(uintptr_t)word_fb_entry(wc));
        case _PyTRACE_TPLARG_THREAD:
            return be_thread(be);
        case _PyTRACE_TPLARG_FRAME:
            return be_frame(be);
        case _PyTRACE_TPLARG_SITE:
            return be_const(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)&wc->m->words[wc->w]);
        case _PyTRACE_TPLARG_NEXT:
            return be_const(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)&wc->m->words[wc->w + wc->wlen]);
        case _PyTRACE_TPLARG_HOME: {
            _PyTraceRef frame = be_frame(be);
            _PyTraceRef a0[1] = {frame};
            _PyTraceIns ins0 = {
                .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                .field = _PyTRACE_FIELD_Frame_slots, .imm = -1,
            };
            _PyTraceRef base = be_emit(be, &ins0, a0);
            _PyTraceRef off = be_const(be, _PyTRACE_REP_I64,
                                       (int64_t)(wc->opd[a->index] * sizeof(PyValue)));
            _PyTraceRef a1[2] = {base, off};
            _PyTraceIns ins1 = {
                .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            };
            return be_emit(be, &ins1, a1);
        }
        case _PyTRACE_TPLARG_NULL:
            return be_const(be, _PyTRACE_REP_WORD, 0);
        case _PyTRACE_TPLARG_NAME:
            if (wc->m->code->co_names == NULL ||
                !PyTuple_Check(wc->m->code->co_names) ||
                wc->opd[a->index] >= (uint64_t)PyTuple_GET_SIZE(wc->m->code->co_names)) {
                wc->m->failed = 1;
                return _PyTRACE_NO_REF;
            }
            return be_const(be, _PyTRACE_REP_PTR,
                            (int64_t)(uintptr_t)_PyTrace_NameAt(wc->m->code, wc->opd[a->index]));
    }
    wc->m->failed = 1;
    return _PyTRACE_NO_REF;
}

static _PyTraceRef
be_new_slot(BlockEmit *be, uint16_t size)
{
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_trace_Slot,
        .rep = _PyTRACE_REP_PTR,
        .nargs = 0,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .imm = size,
    };
    return be_emit(be, &ins, NULL);
}

static _PyTraceRef
wc_struct_arg(WordCtx *wc, BlockEmit *be, const _PyTraceTplArg *a, uint16_t size)
{
    if (a->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[a->index] >= 0) {
        const M8Recipe *rec = &wc->recipes[wc->val_recipe[a->index]];
        _PyTraceRef slot = be_new_slot(be, size);
        for (int i = 0; i < rec->n; i++) {
            const _PyTraceFieldInfo *f = &_PyTrace_Fields[rec->field[i]];
            _PyTraceRef v = be_load_tpl(be, (uint16_t)rec->tpl_slot[i], rec->rep[i]);
            if (f->rep == _PyTRACE_REP_WORD && f->shape == _PyTRACE_SHAPE_SCALAR &&
                rec->rep[i] == _PyTRACE_REP_PTR) {
                /* Guarded field holds address of fb word -> load dynamically */
                v = be_load_word_at_ptr(be, v);
            }
            _PyTraceRef sa[2] = {slot, v};
            _PyTraceIns si = {
                .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
                .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                .field = rec->field[i], .imm = -1,
            };
            (void)be_emit(be, &si, sa);
        }
        return slot;
    }
    return wc_arg_ref(wc, be, a, _PyTRACE_REP_PTR);
}

static int
wc_op_args(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op,
           _PyTraceRef *args, int64_t *imm, _PyTraceRef *out_slot)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    int n = 0;
    *imm = 0;
    *out_slot = _PyTRACE_NO_REF;
    for (int i = 0; i < op->nargs; i++) {
        const _PyTraceTplArg *a = TPL_ARG(wc->tpl, op, i);
        if (is_field_op(op->op) && i == 1) {
            if (a->kind == _PyTRACE_TPLARG_NOINDEX) {
                *imm = -1;
                continue;
            }
            if (a->kind == _PyTRACE_TPLARG_CONST) {
                *imm = wc->consts[a->index];
                continue;
            }
            if (a->kind == _PyTRACE_TPLARG_IMM) {
                *imm = (int64_t)wc->opd[a->index];
                continue;
            }
            args[n++] = wc_arg_ref(wc, be, a, _PyTRACE_REP_SIZE);
            continue;
        }
        int j = is_field_op(op->op) && i > 1 ? i - 1 : i;
        uint8_t rep = j < info->nargs ? info->args[j] : _PyTRACE_REP_I64;
        if (is_field_op(op->op) && i == 2) {
            rep = _PyTrace_Fields[op->aux].rep;
            if (_PyTrace_Fields[op->aux].owned && rep == _PyTRACE_REP_PTR &&
                a->kind == _PyTRACE_TPLARG_VALUE &&
                _PyTRACE_TPLV_REP(TPL_VALUE(wc->tpl, a->index)) == _PyTRACE_REP_WORD) {
                rep = _PyTRACE_REP_WORD;
            }
        }
        if (!is_field_op(op->op) && ((info->structs >> j) & 1)) {
            args[n++] = wc_struct_arg(wc, be, a, info->struct_size);
            continue;
        }
        args[n++] = wc_arg_ref(wc, be, a, rep);
    }
    if (!is_field_op(op->op) && info->out_size) {
        *out_slot = be_new_slot(be, info->out_size);
        args[n++] = *out_slot;
    }
    return wc->m->failed ? -1 : n;
}

static int
needs_drain_after(int op)
{
    if (op == _PyTRACE_OP_frame_DrainFinalizers ||
        op == _PyTRACE_OP_own_RetireFrame ||
        op == _PyTRACE_OP_own_RetireFixed) {
        return 0;
    }
    uint8_t re = _PyTrace_Ops[op].reentry;
    return re == _PyTRACE_REENTRY_DRAINS || re == _PyTRACE_REENTRY_PYTHON;
}

static int
needs_ip_before_call(int op)
{
    if (_PyTrace_Ops[op].pure) {
        return 0;
    }
    switch (op) {
        case _PyTRACE_OP_frame_Unobserved:
        case _PyTRACE_OP_frame_InitImage:
        case _PyTRACE_OP_frame_StartEntry:
        case _PyTRACE_OP_frame_PushHead:
        case _PyTRACE_OP_frame_DrainFinalizers:
        case _PyTRACE_OP_own_RetireFixed:
        case _PyTRACE_OP_fb_RecordCallTarget:
        case _PyTRACE_OP_fb_Tick:
            return 0;
        default:
            return 1;
    }
}

/* Return how many outgoing template edges op uses (excluding edges we redirect
 * to INTERPRET rather than lowering the template target). */
static int
tpl_op_active_edges(const _PyTraceTplOp *op)
{
    if (op->code == _PyTRACE_TPL_BRANCH) {
        return 2;
    }
    if (op->code == _PyTRACE_TPL_GOTO) {
        return 1;
    }
    if (op->code == _PyTRACE_TPL_CASES) {
        const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
        if (info->lowering == _PyTRACE_LOWER_MACHINE) {
            return (info->ncases == 2 && info->cases[1] == _PyTRACE_REP_NONE) ? 2 : 1;
        }
        return op->flags;
    }
    return 0;
}

/* Pre-pass over template t: compute reachability, hot/cold blocks, single-pred
 * inlineable GOTO / machine-CASES chains, and cross-block value slots. */
static int
wc_analyze_template(WordCtx *wc)
{
    const _PyTraceTpl *t = wc->tpl;
    uint16_t tb_preds[M8_MAX_TPL_BLOCKS];
    uint8_t tb_inline_cand[M8_MAX_TPL_BLOCKS];
    int16_t tb_inline_pred[M8_MAX_TPL_BLOCKS];
    uint8_t tb_hot[M8_MAX_TPL_BLOCKS];

    for (int v = 0; v < t->nvalues; v++) {
        wc->val_slot[v] = -1;
        wc->val_rep[v] = _PyTRACE_TPLV_REP(TPL_VALUE(t, v));
        wc->val_recipe[v] = -1;
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        wc->tb_block[bi] = -1;
        wc->tb_reach[bi] = 0;
        wc->tb_cold[bi] = 1;
        wc->tb_pure_miss[bi] = (b->nops == 1 && TPL_OP(t, b->ops)->code == _PyTRACE_TPL_MISS);
        wc->tb_retired[bi] = 0;
        wc->tb_inline[bi] = 0;
        wc->tb_inline_next[bi] = -1;
        wc->tb_root[bi] = -1;
        tb_preds[bi] = 0;
        tb_inline_cand[bi] = 0;
        tb_inline_pred[bi] = -1;
        tb_hot[bi] = 0;
    }

    /* 1. Reachability BFS from block 0 + predecessor counts */
    int16_t queue[M8_MAX_TPL_BLOCKS];
    int qh = 0, qt = 0;
    wc->tb_reach[0] = 1;
    tb_preds[0] = 1;
    queue[qt++] = 0;
    while (qh < qt) {
        int bi = queue[qh++];
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            int nedges = tpl_op_active_edges(op);
            for (int ei = 0; ei < nedges; ei++) {
                const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
                    continue;
                }
                int dst = e->block;
                tb_preds[dst]++;
                if (op->code == _PyTRACE_TPL_GOTO ||
                    (op->code == _PyTRACE_TPL_CASES && ei == 0 &&
                     _PyTrace_Ops[op->op].lowering == _PyTRACE_LOWER_MACHINE)) {
                    tb_inline_cand[dst] = 1;
                    tb_inline_pred[dst] = (int16_t)bi;
                }
                if (!wc->tb_reach[dst]) {
                    wc->tb_reach[dst] = 1;
                    queue[qt++] = (int16_t)dst;
                }
            }
        }
    }

    /* 2. Hot-only BFS from block 0 (skipping freq==2 cold edges), unless forced cold */
    if (!wc->force_cold) {
        qh = qt = 0;
        tb_hot[0] = 1;
        wc->tb_cold[0] = 0;
        queue[qt++] = 0;
        while (qh < qt) {
            int bi = queue[qh++];
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->freq == 2 || e->block == _PyTRACE_TPL_NO_BLOCK ||
                        wc->tb_pure_miss[e->block]) {
                        continue;
                    }
                    int dst = e->block;
                    if (!tb_hot[dst]) {
                        tb_hot[dst] = 1;
                        wc->tb_cold[dst] = 0;
                        queue[qt++] = (int16_t)dst;
                    }
                }
            }
        }
    }

    /* 2b. For Return.* arms, mark every block reachable after own.Retire* as
     * frame-retired so subsequent be_close() calls never write a freed frame's
     * instr_ptr. */
    if (wc->is_return_arm) {
        qh = qt = 0;
        for (int bi = 0; bi < t->nblocks; bi++) {
            if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
                continue;
            }
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            int retires = 0;
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                if (op->code == _PyTRACE_TPL_OP &&
                    (op->op == _PyTRACE_OP_own_RetireFrame ||
                     op->op == _PyTRACE_OP_own_RetireFixed)) {
                    retires = 1;
                    break;
                }
            }
            if (!retires) {
                continue;
            }
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        !wc->tb_retired[e->block]) {
                        wc->tb_retired[e->block] = 1;
                        queue[qt++] = (int16_t)e->block;
                    }
                }
            }
        }
        while (qh < qt) {
            int bi = queue[qh++];
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    if (e->block != _PyTRACE_TPL_NO_BLOCK && !wc->tb_pure_miss[e->block] &&
                        !wc->tb_retired[e->block]) {
                        wc->tb_retired[e->block] = 1;
                        queue[qt++] = (int16_t)e->block;
                    }
                }
            }
        }
    }

    /* 3. Mark single-predecessor inlineable blocks (matching hot/cold class) */
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        if (tb_preds[bi] == 1 && tb_inline_cand[bi] && tb_inline_pred[bi] >= 0 &&
            wc->tb_cold[bi] == wc->tb_cold[tb_inline_pred[bi]]) {
            wc->tb_inline[bi] = 1;
            wc->tb_inline_next[tb_inline_pred[bi]] = (int16_t)bi;
        }
    }

    /* 4. Map each reachable block to its inline-chain root */
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] || wc->tb_inline[bi]) {
            continue;
        }
        int cur = bi;
        while (cur >= 0) {
            wc->tb_root[cur] = (int16_t)bi;
            cur = wc->tb_inline_next[cur];
        }
    }

    /* 5. Record defining root block for each value; allocate tpl_slots for
     * params of non-inlined reachable blocks. */
    int16_t def_root[_PyTRACE_TPL_MAX_VALUES];
    for (int v = 0; v < t->nvalues; v++) {
        def_root[v] = -1;
    }
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int p = 0; p < b->nparams; p++) {
            uint16_t pv = TPL_PARAM(t, b, p);
            def_root[pv] = wc->tb_root[bi];
            if (!wc->tb_inline[bi] && wc->val_slot[pv] < 0) {
                wc->val_slot[pv] = alloc_tpl_slot(wc);
            }
        }
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                def_root[op->dst] = wc->tb_root[bi];
            }
        }
    }

    /* 6. Walk each root's inline chain to detect cross-root or cross-split uses */
    for (int root = 0; root < t->nblocks; root++) {
        if (!wc->tb_reach[root] || wc->tb_pure_miss[root] || wc->tb_inline[root]) {
            continue;
        }
        uint8_t split_seen = 0;
        int16_t def_seg[_PyTRACE_TPL_MAX_VALUES];
        for (int v = 0; v < t->nvalues; v++) {
            def_seg[v] = -1;
        }
        int seg = 0;
        for (int bi = root; bi >= 0; bi = wc->tb_inline_next[bi]) {
            const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
            for (int p = 0; p < b->nparams; p++) {
                def_seg[TPL_PARAM(t, b, p)] = (int16_t)seg;
            }
            for (int i = 0; i < b->nops; i++) {
                const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
                for (int j = 0; j < op->nargs; j++) {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, j);
                    if (a->kind == _PyTRACE_TPLARG_VALUE) {
                        uint16_t v = a->index;
                        if (def_root[v] != root || (split_seen && def_seg[v] != seg)) {
                            if (wc->val_slot[v] < 0) {
                                wc->val_slot[v] = alloc_tpl_slot(wc);
                            }
                        }
                    }
                }
                int nedges = tpl_op_active_edges(op);
                for (int ei = 0; ei < nedges; ei++) {
                    const _PyTraceTplEdge *e = TPL_EDGE(t, op->aux + ei);
                    int inlined = (e->block != _PyTRACE_TPL_NO_BLOCK &&
                                   wc->tb_inline[e->block] &&
                                   wc->tb_inline_next[bi] == (int16_t)e->block);
                    int eval_in_be = inlined || op->code == _PyTRACE_TPL_GOTO;
                    for (int j = 0; j < e->nargs; j++) {
                        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, j);
                        if (ea->kind == _PyTRACE_TPLARG_VALUE) {
                            uint16_t v = ea->index;
                            if (!eval_in_be || def_root[v] != root ||
                                (split_seen && def_seg[v] != seg)) {
                                if (wc->val_slot[v] < 0) {
                                    wc->val_slot[v] = alloc_tpl_slot(wc);
                                }
                            }
                        }
                    }
                }
                if (op->dst != _PyTRACE_TPL_NO_VALUE) {
                    def_seg[op->dst] = (int16_t)seg;
                }
                int splits = 0;
                if (op->code == _PyTRACE_TPL_ARGS_SPEND) {
                    splits = 1;
                }
                else if (op->code == _PyTRACE_TPL_TAKE_RANGE &&
                         op->flags == _PyTRACE_TPL_NO_OPERAND) {
                    splits = 1;
                }
                else if (op->code == _PyTRACE_TPL_OP &&
                         _PyTrace_Ops[op->op].lowering == _PyTRACE_LOWER_CALL &&
                         needs_drain_after(op->op)) {
                    splits = 1;
                }
                if (splits) {
                    split_seen = 1;
                    seg++;
                }
            }
        }
    }

    /* 7. Pre-allocate M8Blocks for reachable non-inlined non-trivial blocks */
    int has_record_call = 0, has_fb_tick = 0;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi]) {
            continue;
        }
        const _PyTraceTplBlock *b = TPL_BLOCK(t, bi);
        for (int i = 0; i < b->nops; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, b->ops + i);
            if (op->code == _PyTRACE_TPL_OP &&
                op->op == _PyTRACE_OP_fb_RecordCallTarget) {
                has_record_call = 1;
            }
            else if (op->code == _PyTRACE_TPL_CASES &&
                     op->op == _PyTRACE_OP_fb_Tick) {
                has_fb_tick = 1;
            }
        }
    }
    wc->defer_record_call = (uint8_t)(has_record_call && has_fb_tick);
    wc->pending_record_call = 0;
    wc->record_fn_slot = -1;
    wc->record_fb_slot = -1;

    wc->tb_block[0] = wc->entry_bid;
    for (int bi = 1; bi < t->nblocks; bi++) {
        if (!wc->tb_reach[bi] || wc->tb_pure_miss[bi] || wc->tb_inline[bi]) {
            continue;
        }
        int32_t bid = _PyMethodJit_NewBlock(wc->m, -1, wc->tb_cold[bi]);
        if (bid < 0) {
            return -1;
        }
        wc->tb_block[bi] = bid;
    }
    return 0;
}

/* Bind edge arguments (and optional payload ref) directly into wc->cur_val[]
 * for an inlined target template block without leaving the current M8Block. */
static void
wc_bind_inline_edge(WordCtx *wc, BlockEmit *be, int edge_idx, _PyTraceRef payload_ref)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;

    _PyTraceRef vals[_PyTRACE_TPL_MAX_VALUES];
    int8_t rec[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[ea->index] >= 0) {
            rec[i] = wc->val_recipe[ea->index];
            vals[i] = _PyTRACE_NO_REF;
        }
        else {
            rec[i] = -1;
            vals[i] = wc_arg_ref(wc, be, ea, wc->val_rep[pv]);
        }
    }
    if (npayload >= 1 && payload_ref != _PyTRACE_NO_REF) {
        wc_def_val(wc, be, TPL_PARAM(t, tb, 0), payload_ref);
    }
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        if (rec[i] >= 0) {
            wc->val_recipe[pv] = rec[i];
        }
        else {
            wc_def_val(wc, be, pv, vals[i]);
        }
    }
}

/* Resolve a template edge to a target M8Block id, creating a small edge-move
 * adapter block if the edge passes e->nargs > 0 arguments to target params.
 * If inline_in_be != NULL and e->nargs > 0, emits the edge moves directly into
 * inline_in_be (used for GOTO). */
static int32_t
wc_resolve_edge(WordCtx *wc, BlockEmit *inline_in_be, int edge_idx,
                int16_t *out_payload_slot, int16_t *out_second_slot)
{
    const _PyTraceTpl *t = wc->tpl;
    const _PyTraceTplEdge *e = TPL_EDGE(t, edge_idx);
    if (out_payload_slot != NULL) {
        *out_payload_slot = -1;
    }
    if (out_second_slot != NULL) {
        *out_second_slot = -1;
    }
    if (e->block == _PyTRACE_TPL_NO_BLOCK || wc->tb_pure_miss[e->block]) {
        /* Cold generic miss fallback: fb.Tick -> due must exit to raw _PyEval_JitMiss
         * (not back to itself and not to _PyEval_JitInterpret which would re-run the
         * specialized arm). */
        if (wc->raw_miss_bid >= 0) {
            return wc->raw_miss_bid;
        }
        /* Generic arms (ncands > 0) use a NO_BLOCK edge for fb.Tick -> due
         * (specialization warmup), NOT a specialization guard miss. */
        if (wc->tpl->ncands > 0) {
            return _PyMethodJit_GetInterpretBlock(wc->m, wc->w);
        }
        return _PyMethodJit_GetMissBlock(wc->m, wc->w);
    }
    const _PyTraceTplBlock *tb = TPL_BLOCK(t, e->block);
    int npayload = tb->nparams - e->nargs;
    if (out_payload_slot != NULL && npayload >= 1) {
        *out_payload_slot = wc->val_slot[TPL_PARAM(t, tb, 0)];
    }
    if (out_second_slot != NULL && npayload >= 2) {
        *out_second_slot = wc->val_slot[TPL_PARAM(t, tb, 1)];
    }
    int32_t target_bid = wc->tb_block[e->block];
    if (e->nargs == 0) {
        return target_bid;
    }
    BlockEmit adapter;
    BlockEmit *dst_be = inline_in_be;
    int32_t adapter_bid = -1;
    if (dst_be == NULL) {
        adapter_bid = _PyMethodJit_NewBlock(wc->m, -1,
            wc->force_cold || e->freq == 2 || wc->tb_cold[e->block]);
        if (adapter_bid < 0) {
            return -1;
        }
        be_init(&adapter, wc->m, adapter_bid, wc->w, wc->tb_retired[e->block]);
        /* In an adapter block, template values must be read from tpl_slots */
        dst_be = &adapter;
    }
    /* Evaluate all edge args before storing to avoid clobbering cycles */
    _PyTraceRef vals[_PyTRACE_TPL_MAX_VALUES];
    int16_t dst_slots[_PyTRACE_TPL_MAX_VALUES];
    for (int i = 0; i < e->nargs; i++) {
        uint16_t pv = TPL_PARAM(t, tb, npayload + i);
        const _PyTraceTplArg *ea = TPL_EDGE_ARG(t, e, i);
        if (ea->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[ea->index] >= 0) {
            /* Recipe propagation via block param: copy recipe index */
            wc->val_recipe[pv] = wc->val_recipe[ea->index];
            vals[i] = _PyTRACE_NO_REF;
            dst_slots[i] = -1;
            continue;
        }
        if (dst_be == &adapter && ea->kind == _PyTRACE_TPLARG_VALUE) {
            vals[i] = be_load_tpl(dst_be, (uint16_t)wc->val_slot[ea->index],
                                  wc->val_rep[ea->index]);
        }
        else {
            vals[i] = wc_arg_ref(wc, dst_be, ea, wc->val_rep[pv]);
        }
        dst_slots[i] = wc->val_slot[pv];
    }
    for (int i = 0; i < e->nargs; i++) {
        if (dst_slots[i] >= 0) {
            be_store_tpl(dst_be, (uint16_t)dst_slots[i], vals[i]);
        }
    }
    if (adapter_bid >= 0) {
        wc->m->blocks[adapter_bid].term = M8_TERM_JUMP;
        wc->m->blocks[adapter_bid].succ[0] = target_bid;
        return adapter_bid;
    }
    return target_bid;
}

static int
wc_expand_op(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    /* Mark departure before frame retirement so _PyJit_Reclaim keeps unit live */
    if (op->op == _PyTRACE_OP_own_RetireFrame || op->op == _PyTRACE_OP_own_RetireFixed) {
        _PyTraceIns md = {
            .op = _PyTRACE_OP_frame_MarkDeparture, .rep = _PyTRACE_REP_NONE,
            .nargs = 0, .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        (void)be_emit(be, &md, NULL);
    }
    if (op->op == _PyTRACE_OP_own_Close) {
        _PyTraceRef v = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyTRACE_REP_WORD);
        if (v != _PyTRACE_NO_REF) {
            be_close(be, v);
        }
        return wc->m->failed ? -1 : 0;
    }
    if (op->op == _PyTRACE_OP_own_Dup) {
        _PyTraceRef v = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyTRACE_REP_WORD);
        _PyTraceRef r = be_dup(be, v);
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            wc_def_val(wc, be, op->dst, r);
        }
        return wc->m->failed ? -1 : 0;
    }

    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm;
    _PyTraceRef out_slot;
    int n = wc_op_args(wc, be, op, args, &imm, &out_slot);
    if (n < 0) {
        return -1;
    }

    if (op->op == _PyTRACE_OP_fb_RecordCallTarget && wc->defer_record_call && n == 2) {
        int16_t s_fn = alloc_tpl_slot(wc);
        int16_t s_fb = alloc_tpl_slot(wc);
        be_store_tpl(be, (uint16_t)s_fn, args[0]);
        be_store_tpl(be, (uint16_t)s_fb, args[1]);
        wc->pending_record_call = 1;
        wc->record_fn_slot = s_fn;
        wc->record_fb_slot = s_fb;
        return wc->m->failed ? -1 : 0;
    }

    /* Fold constant int51 / small-int arithmetic directly into a trace.Const */
    if (op->op == _PyTRACE_OP_arith_Add && n == 2 &&
        op->dst != _PyTRACE_TPL_NO_VALUE) {
        const _PyTraceIR *ir = be_block(be)->ir;
        if (ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
            ir->ins[args[1]].op == _PyTRACE_OP_trace_Const) {
            int64_t sum = (int64_t)((uint64_t)ir->ins[args[0]].imm +
                                    (uint64_t)ir->ins[args[1]].imm);
            wc_def_val(wc, be, op->dst, be_const(be, info->cases[0], sum));
            return wc->m->failed ? -1 : 0;
        }
    }
    if (op->op == _PyTRACE_OP_val_FromInlineInt && n == 1 &&
        op->dst != _PyTRACE_TPL_NO_VALUE) {
        const _PyTraceIR *ir = be_block(be)->ir;
        if (ir->ins[args[0]].op == _PyTRACE_OP_trace_Const &&
            _PyValue_IntFitsInline(ir->ins[args[0]].imm)) {
            int64_t bits = (int64_t)PyValue_FromInlineInt(ir->ins[args[0]].imm).bits;
            wc_def_val(wc, be, op->dst, be_const(be, _PyTRACE_REP_WORD, bits));
            return wc->m->failed ? -1 : 0;
        }
    }

    if (info->lowering == _PyTRACE_LOWER_CALL && needs_ip_before_call(op->op)) {
        be_publish_ip(be);
    }

    /* Route 1-case calls that require finalizer draining through M8_TERM_CASES */
    if (info->lowering == _PyTRACE_LOWER_CALL && needs_drain_after(op->op)) {
        int32_t cont_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
        if (cont_bid < 0) {
            return -1;
        }
        M8Block *b = be_block(be);
        b->term = M8_TERM_CASES;
        b->call_op = op->op;
        b->call_nargs = (uint8_t)n;
        b->ncases = 1;
        b->drain_after = 1;
        b->call_out_slot = out_slot;
        for (int i = 0; i < n; i++) {
            b->call_args[i] = args[i];
        }
        b->succ[0] = cont_bid;
        int16_t pslot = -1;
        if (op->dst != _PyTRACE_TPL_NO_VALUE) {
            if (wc->val_slot[op->dst] < 0) {
                wc->val_slot[op->dst] = alloc_tpl_slot(wc);
            }
            pslot = wc->val_slot[op->dst];
        }
        b->payload_slot[0] = pslot;
        /* Switch to continuation block and clear block-local value cache */
        uint8_t ip_pub = be->ip_published;
        uint8_t retired = be->frame_retired;
        be_init(be, wc->m, cont_bid, wc->w, retired);
        be->ip_published = ip_pub;
        for (int v = 0; v < wc->tpl->nvalues; v++) {
            wc->cur_val[v] = _PyTRACE_NO_REF;
        }
        return 0;
    }

    uint8_t rep;
    if (op->dst == _PyTRACE_TPL_NO_VALUE) {
        rep = _PyTRACE_REP_NONE;
    }
    else if (is_field_op(op->op)) {
        rep = op->rep;
    }
    else {
        rep = info->cases[0];
        if (rep == _PyTRACE_REP_ANY) {
            rep = n > 0 ? be_block(be)->ir->ins[args[0]].rep : _PyTRACE_REP_I64;
        }
    }
    uint16_t emit_op = op->op;
    if (emit_op == _PyTRACE_OP_obj_StoreField && op->dst == _PyTRACE_TPL_NO_VALUE) {
        emit_op = _PyTRACE_OP_obj_InitField;
    }
    _PyTraceIns ins = {
        .op = emit_op,
        .rep = rep,
        .nargs = (uint8_t)n,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = is_field_op(op->op) ? op->aux : 0,
        .imm = is_field_op(op->op) ? imm : 0,
    };
    _PyTraceRef r = be_emit(be, &ins, args);
    if (op->op == _PyTRACE_OP_own_RetireFrame || op->op == _PyTRACE_OP_own_RetireFixed) {
        be->frame_retired = 1;
    }
    if (op->dst != _PyTRACE_TPL_NO_VALUE) {
        wc_def_val(wc, be, op->dst, r);
    }
    if (!info->pure) {
        wc->had_effect = 1;
    }
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_fb_load(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    const _PyTraceTplArg *a = TPL_ARG(wc->tpl, op, 0);
    int guarded = (op->flags & _PyTRACE_TPL_FB_GUARDED) != 0;
    const _PyTraceFieldInfo *f = &_PyTrace_Fields[op->aux];

    if (a->kind == _PyTRACE_TPLARG_VALUE && wc->val_recipe[a->index] >= 0) {
        const M8Recipe *rec = &wc->recipes[wc->val_recipe[a->index]];
        for (int i = 0; i < rec->n; i++) {
            if (rec->field[i] != op->aux) {
                continue;
            }
            _PyTraceRef r = be_load_tpl(be, (uint16_t)rec->tpl_slot[i], rec->rep[i]);
            if (guarded) {
                r = be_load_word_at_ptr(be, r);
            }
            wc_def_val(wc, be, op->dst, r);
            return wc->m->failed ? -1 : 0;
        }
        wc->m->failed = 1;
        return -1;
    }

    _PyTraceRef base = wc_arg_ref(wc, be, a, _PyTRACE_REP_PTR);
    if (wc->m->failed) {
        return -1;
    }
    if (!guarded && f->shape == _PyTRACE_SHAPE_INLINE) {
        /* Inline field: address of base + f->offset */
        _PyTraceRef a0[1] = {base};
        _PyTraceIns ins = {
            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_PTR, .nargs = 1,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = op->aux, .imm = -1,
        };
        wc_def_val(wc, be, op->dst, be_emit(be, &ins, a0));
        return wc->m->failed ? -1 : 0;
    }
    _PyTraceRef a0[1] = {base};
    _PyTraceIns ins = {
        .op = _PyTRACE_OP_obj_LoadField,
        .rep = guarded ? _PyTRACE_REP_WORD : op->rep,
        .nargs = 1,
        .own = _PyTRACE_OWN_NONE,
        .keeper = _PyTRACE_NO_REF,
        .snap = _PyTRACE_NO_SNAP,
        .field = op->aux,
        .imm = f->shape == _PyTRACE_SHAPE_SCALAR ? -1 : 0,
    };
    wc_def_val(wc, be, op->dst, be_emit(be, &ins, a0));
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_recipe(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    if (wc->nrecipes >= MAX_RECIPES || op->nargs / 2 > MAX_RECIPE_FIELDS) {
        wc->m->failed = 1;
        return -1;
    }
    int ridx = wc->nrecipes++;
    M8Recipe *rec = &wc->recipes[ridx];
    rec->n = 0;
    for (int i = 0; i + 1 < op->nargs; i += 2) {
        int field = (int)wc->consts[TPL_ARG(wc->tpl, op, i)->index];
        const _PyTraceTplArg *va = TPL_ARG(wc->tpl, op, i + 1);
        uint8_t rep = _PyTrace_Fields[field].rep;
        if (va->kind == _PyTRACE_TPLARG_VALUE &&
            _PyTRACE_TPLV_REP(TPL_VALUE(wc->tpl, va->index)) == _PyTRACE_REP_PTR) {
            rep = _PyTRACE_REP_PTR;
        }
        _PyTraceRef v = wc_arg_ref(wc, be, va, rep);
        int16_t slot = alloc_tpl_slot(wc);
        be_store_tpl(be, (uint16_t)slot, v);
        rec->field[rec->n] = (uint16_t)field;
        rec->tpl_slot[rec->n] = slot;
        rec->rep[rec->n] = rep;
        rec->n++;
    }
    wc->val_recipe[op->dst] = (int8_t)ridx;
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_take_range(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op)
{
    _PyTraceRef obj = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 0), _PyTRACE_REP_PTR);
    if (op->flags == _PyTRACE_TPL_NO_OPERAND) {
        /* Call arguments into child Frame.slots[dst_off..] via helper call */
        _PyTraceRef dst_off = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 1), _PyTRACE_REP_I64);
        _PyTraceRef first = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 2), _PyTRACE_REP_I64);
        _PyTraceRef count = wc_arg_ref(wc, be, TPL_ARG(wc->tpl, op, 3), _PyTRACE_REP_I64);
        int32_t cont_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
        if (cont_bid < 0) {
            return -1;
        }
        M8Block *b = be_block(be);
        b->term = M8_TERM_TAKE_ARGS;
        b->helper_word = wc->w;
        b->helper_child = obj;
        b->helper_dst_off = dst_off;
        b->helper_first = first;
        b->helper_count = count;
        b->succ[0] = cont_bid;
        uint8_t ip_pub = be->ip_published;
        uint8_t retired = be->frame_retired;
        be_init(be, wc->m, cont_bid, wc->w, retired);
        be->ip_published = ip_pub;
        for (int v = 0; v < wc->tpl->nvalues; v++) {
            wc->cur_val[v] = _PyTRACE_NO_REF;
        }
        return 0;
    }
    /* Span TakeRange: constant first and n */
    const _PyTraceTplArg *ad = TPL_ARG(wc->tpl, op, 1);
    const _PyTraceTplArg *af = TPL_ARG(wc->tpl, op, 2);
    const _PyTraceTplArg *an = TPL_ARG(wc->tpl, op, 3);
    int64_t d = ad->kind == _PyTRACE_TPLARG_CONST ? wc->consts[ad->index]
                                                  : (int64_t)wc->opd[ad->index];
    int64_t first = af->kind == _PyTRACE_TPLARG_CONST ? wc->consts[af->index]
                                                      : (int64_t)wc->opd[af->index];
    int64_t n = an->kind == _PyTRACE_TPLARG_CONST ? wc->consts[an->index]
                                                  : (int64_t)wc->opd[an->index];
    int nfixed = _PyCode_IRFixed(wc->m->code);
    for (int64_t i = 0; i < n; i++) {
        int slot = span_slot(wc, op->flags, (int)(first + i));
        _PyTraceRef v = be_load_home(be, slot);
        if (slot < nfixed) {
            v = be_dup(be, v);
        }
        else {
            be_store_home(be, slot, be_const(be, _PyTRACE_REP_WORD, 0));
        }
        _PyTraceRef ia[2] = {obj, v};
        _PyTraceIns ii = {
            .op = _PyTRACE_OP_obj_InitField, .rep = _PyTRACE_REP_NONE, .nargs = 2,
            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
            .field = op->aux, .imm = d + i,
        };
        (void)be_emit(be, &ii, ia);
    }
    return wc->m->failed ? -1 : 0;
}

static int
wc_expand_cases(WordCtx *wc, BlockEmit *be, const _PyTraceTplOp *op,
                int cur_bi, int *out_inline_next)
{
    *out_inline_next = -1;
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op->op];
    _PyTraceRef args[_PyTRACE_MAX_ARGS + 1];
    int64_t imm;
    _PyTraceRef out_slot;
    int n = wc_op_args(wc, be, op, args, &imm, &out_slot);
    if (n < 0) {
        return -1;
    }

    if (info->lowering == _PyTRACE_LOWER_MACHINE) {
        /* Checked ALU / FloatWord machine op: case 0 continues, non-0 jumps
         * via guard exit to case 1 (or INTERPRET for 3-case FloorDiv/Lshift). */
        const _PyTraceTplEdge *e0 = TPL_EDGE(wc->tpl, op->aux + 0);
        int inline_ok = (e0->block != _PyTRACE_TPL_NO_BLOCK &&
                         wc->tb_inline[e0->block] &&
                         wc->tb_inline_next[cur_bi] == (int16_t)e0->block);
        int16_t p0 = -1, s0 = -1;
        int32_t ok_bid = -1;
        if (!inline_ok) {
            ok_bid = wc_resolve_edge(wc, NULL, op->aux + 0, &p0, &s0);
            if (ok_bid < 0) {
                return -1;
            }
        }
        int32_t fail_bid;
        if (info->ncases == 2 && info->cases[1] == _PyTRACE_REP_NONE) {
            fail_bid = wc_resolve_edge(wc, NULL, op->aux + 1, NULL, NULL);
        }
        else {
            /* Machine ops with payload on case 1 (AddChecked/SubChecked/
             * NegChecked) or 3 cases (FloorDivChecked/LshiftChecked) execute
             * before any frame effect; fall back to the evaluator for the
             * cold overflow/zero-division path so the exact C handler runs. */
            fail_bid = wc->raw_miss_bid >= 0
                ? wc->raw_miss_bid
                : _PyMethodJit_GetInterpretBlock(wc->m, wc->w);
        }
        if (fail_bid < 0) {
            return -1;
        }
        int g = _PyMethodJit_AddGuard(wc->m, be_block(be), fail_bid);
        if (g < 0) {
            return -1;
        }
        _PyTraceIns ins = {
            .op = op->op,
            .rep = info->cases[0],
            .nargs = (uint8_t)n,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = (uint16_t)g,
            .imm = 0,
        };
        _PyTraceRef r = be_emit(be, &ins, args);
        if (inline_ok) {
            wc_bind_inline_edge(wc, be, op->aux + 0, r);
            *out_inline_next = e0->block;
            return wc->m->failed ? -1 : 0;
        }
        if (p0 >= 0) {
            be_store_tpl(be, (uint16_t)p0, r);
        }
        be_block(be)->term = M8_TERM_JUMP;
        be_block(be)->succ[0] = ok_bid;
        return wc->m->failed ? -1 : 0;
    }

    /* Multi-way LOWER_CALL terminator (1..3 cases) */
    if (needs_ip_before_call(op->op)) {
        be_publish_ip(be);
    }
    int32_t succ[M8_MAX_CASES];
    int16_t pslot[M8_MAX_CASES];
    int16_t sslot[M8_MAX_CASES];
    for (int i = 0; i < M8_MAX_CASES; i++) {
        succ[i] = -1;
        pslot[i] = -1;
        sslot[i] = -1;
    }
    int ncases = op->flags;
    for (int ci = 0; ci < ncases; ci++) {
        succ[ci] = wc_resolve_edge(wc, NULL, op->aux + ci, &pslot[ci], &sslot[ci]);
        if (succ[ci] < 0) {
            return -1;
        }
    }
    if (op->op == _PyTRACE_OP_fb_Tick && wc->pending_record_call) {
        wc->pending_record_call = 0;
        int32_t rec_bid = _PyMethodJit_NewBlock(wc->m, -1, be_block(be)->is_cold);
        if (rec_bid < 0) {
            return -1;
        }
        BlockEmit rec_be;
        be_init(&rec_be, wc->m, rec_bid, wc->w, be->frame_retired);
        _PyTraceRef r_fn = be_load_tpl(&rec_be, (uint16_t)wc->record_fn_slot, _PyTRACE_REP_WORD);
        _PyTraceRef r_fb = be_load_tpl(&rec_be, (uint16_t)wc->record_fb_slot, _PyTRACE_REP_PTR);
        _PyTraceRef r_args[2] = {r_fn, r_fb};
        _PyTraceIns r_ins = {
            .op = _PyTRACE_OP_fb_RecordCallTarget,
            .rep = _PyTRACE_REP_NONE,
            .nargs = 2,
            .own = _PyTRACE_OWN_NONE,
            .keeper = _PyTRACE_NO_REF,
            .snap = _PyTRACE_NO_SNAP,
        };
        (void)be_emit(&rec_be, &r_ins, r_args);
        M8Block *rb = be_block(&rec_be);
        rb->term = M8_TERM_JUMP;
        rb->succ[0] = succ[0];
        succ[0] = rec_bid;
    }
    M8Block *b = be_block(be);
    b->term = M8_TERM_CASES;
    b->call_op = op->op;
    b->call_nargs = (uint8_t)n;
    b->ncases = (uint8_t)ncases;
    b->drain_after = (uint8_t)needs_drain_after(op->op);
    b->call_out_slot = out_slot;
    for (int i = 0; i < n; i++) {
        b->call_args[i] = args[i];
    }
    for (int ci = 0; ci < ncases; ci++) {
        b->succ[ci] = succ[ci];
        b->payload_slot[ci] = pslot[ci];
        b->second_slot[ci] = sslot[ci];
    }
    return wc->m->failed ? -1 : 0;
}

static int
expand_template_word_as(M8Method *m, uint32_t w, int handler, int32_t entry_bid,
                        uint8_t force_cold, int32_t raw_miss_bid)
{
    WordCtx wc;
    memset(&wc, 0, sizeof(wc));
    wc.m = m;
    wc.w = w;
    wc.tpl = template_of(handler);
    wc.wlen = (raw_miss_bid < 0 && wc.tpl->size)
        ? wc.tpl->size : (uint32_t)_PyIR_WordLength(m->words[w]);
    wc.is_return_arm = (_PyIR_HandlerFamily[handler] == IR_FAMILY_Return);
    wc.force_cold = force_cold;
    wc.entry_bid = entry_bid;
    wc.raw_miss_bid = raw_miss_bid;
    tpl_init_consts(wc.consts);
    wc_decode_operands(&wc);

    if (wc_analyze_template(&wc) < 0) {
        return -1;
    }

    const _PyTraceTpl *t = wc.tpl;
    for (int bi = 0; bi < t->nblocks; bi++) {
        if (!wc.tb_reach[bi] || wc.tb_pure_miss[bi] || wc.tb_inline[bi]) {
            continue;
        }
        BlockEmit be;
        be_init(&be, m, wc.tb_block[bi], w, wc.tb_retired[bi]);
        for (int v = 0; v < t->nvalues; v++) {
            wc.cur_val[v] = _PyTRACE_NO_REF;
        }

        int cur_bi = bi;
        while (cur_bi >= 0 && !m->failed) {
            const _PyTraceTplBlock *tb = TPL_BLOCK(t, cur_bi);
            int next_inline_bi = -1;
            for (int i = 0; i < tb->nops && !m->failed; i++) {
            const _PyTraceTplOp *op = TPL_OP(t, tb->ops + i);
            switch (op->code) {
                case _PyTRACE_TPL_OP:
                    if (wc_expand_op(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_CONST:
                    wc_def_val(&wc, &be, op->dst,
                               wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), op->rep));
                    break;
                case _PyTRACE_TPL_VIEW: {
                    _PyTraceRef r = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                    if (r != _PyTRACE_NO_REF && op->rep == _PyTRACE_REP_PTR &&
                        be_block(&be)->ir->ins[r].rep == _PyTRACE_REP_WORD) {
                        _PyTraceRef a0[1] = {r};
                        _PyTraceIns ins = {
                            .op = _PyTRACE_OP_val_AsObject, .rep = _PyTRACE_REP_PTR,
                            .nargs = 1, .own = _PyTRACE_OWN_NONE,
                            .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                        };
                        r = be_emit(&be, &ins, a0);
                    }
                    wc_def_val(&wc, &be, op->dst, r);
                    break;
                }
                case _PyTRACE_TPL_USE:
                    wc_def_val(&wc, &be, op->dst, be_load_home(&be, (int)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_TAKE: {
                    int slot = (int)wc.opd[op->aux];
                    _PyTraceRef v = be_load_home(&be, slot);
                    if (wc.opd_local[op->aux]) {
                        v = be_dup(&be, v);
                    }
                    else {
                        be_store_home(&be, slot, be_const(&be, _PyTRACE_REP_WORD, 0));
                    }
                    wc_def_val(&wc, &be, op->dst, v);
                    break;
                }
                case _PyTRACE_TPL_EVICT: {
                    int slot = (int)wc.opd[op->aux];
                    _PyTraceRef v = be_load_home(&be, slot);
                    be_store_home(&be, slot, be_const(&be, _PyTRACE_REP_WORD, 0));
                    wc_def_val(&wc, &be, op->dst, v);
                    break;
                }
                case _PyTRACE_TPL_FB_LOAD:
                    if (wc_expand_fb_load(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_RECIPE:
                    if (wc_expand_recipe(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_HOME_WRITE: {
                    _PyTraceRef v = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_WORD);
                    be_store_home(&be, (int)wc.opd[op->aux], v);
                    break;
                }
                case _PyTRACE_TPL_HOME_TAKE: {
                    if (!wc.opd_local[op->aux]) {
                        int slot = (int)wc.opd[op->aux];
                        _PyTraceRef v = be_load_home(&be, slot);
                        be_store_home(&be, slot, be_const(&be, _PyTRACE_REP_WORD, 0));
                        wc_def_val(&wc, &be, op->dst, v);
                    }
                    else {
                        /* Local not taken: store 0 into tpl_slot if cross-block */
                        wc.cur_val[op->dst] = _PyTRACE_NO_REF;
                        if (wc.val_slot[op->dst] >= 0) {
                            be_store_tpl(&be, (uint16_t)wc.val_slot[op->dst],
                                         be_const(&be, _PyTRACE_REP_WORD, 0));
                        }
                    }
                    break;
                }
                case _PyTRACE_TPL_HOME_CLEAR:
                    if (!wc.opd_local[op->aux]) {
                        be_store_home(&be, (int)wc.opd[op->aux],
                                      be_const(&be, _PyTRACE_REP_WORD, 0));
                    }
                    break;
                case _PyTRACE_TPL_HOME_OLD:
                    wc_def_val(&wc, &be, op->dst, be_load_home(&be, (int)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_POINT:
                    break;
                case _PyTRACE_TPL_CLOSE: {
                    const _PyTraceTplArg *a = TPL_ARG(t, op, 0);
                    _PyTraceRef v = wc_arg_ref(&wc, &be, a, _PyTRACE_REP_WORD);
                    if (v != _PyTRACE_NO_REF) {
                        be_close(&be, v);
                    }
                    break;
                }
                case _PyTRACE_TPL_COUNT:
                    wc_def_val(&wc, &be, op->dst,
                               be_const(&be, _PyTRACE_REP_SIZE, (int64_t)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_SLOT:
                    wc_def_val(&wc, &be, op->dst,
                               be_const(&be, _PyTRACE_REP_I64, (int64_t)wc.opd[op->aux]));
                    break;
                case _PyTRACE_TPL_DISCARD:
                    wc_def_val(&wc, &be, op->dst,
                               be_const(&be, _PyTRACE_REP_I64,
                                        (int64_t)_PyFrame_DiscardSlotForCodeObject(m->code)));
                    break;
                case _PyTRACE_TPL_TAKE_RANGE:
                    if (wc_expand_take_range(&wc, &be, op) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_PUBLISH_ITEMS: {
                    _PyTraceRef items = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_PTR);
                    const _PyTraceFieldInfo *f = &_PyTrace_Fields[_PyTRACE_FIELD_InlineValues_values];
                    _PyTraceRef neg = be_const(&be, _PyTRACE_REP_I64, -(int64_t)f->offset);
                    _PyTraceRef a0[2] = {items, neg};
                    _PyTraceIns i0 = {
                        .op = _PyTRACE_OP_obj_AddressAt, .rep = _PyTRACE_REP_PTR, .nargs = 2,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                    };
                    _PyTraceRef base = be_emit(&be, &i0, a0);
                    int n = (int)wc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int slot = span_slot(&wc, op->aux, k);
                        _PyTraceRef old = be_load_home(&be, slot);
                        if (wc.nitems_old >= MAX_PENDING) {
                            m->failed = 1;
                            return -1;
                        }
                        int16_t ts = alloc_tpl_slot(&wc);
                        be_store_tpl(&be, (uint16_t)ts, old);
                        wc.items_old_slot[wc.nitems_old++] = ts;
                        _PyTraceRef la[1] = {base};
                        _PyTraceIns li = {
                            .op = _PyTRACE_OP_obj_LoadField, .rep = _PyTRACE_REP_WORD, .nargs = 1,
                            .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF, .snap = _PyTRACE_NO_SNAP,
                            .field = _PyTRACE_FIELD_InlineValues_values, .imm = k,
                        };
                        _PyTraceRef item = be_emit(&be, &li, la);
                        _PyTraceRef dup = be_dup(&be, item);
                        be_store_home(&be, slot, dup);
                    }
                    break;
                }
                case _PyTRACE_TPL_MOVE_HOMES:
                case _PyTRACE_TPL_COPY_HOMES: {
                    int copy = (op->code == _PyTRACE_TPL_COPY_HOMES);
                    int n = (int)wc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int from = span_slot(&wc, op->flags, k);
                        int to = span_slot(&wc, op->aux, k);
                        _PyTraceRef v = be_load_home(&be, from);
                        if (copy) {
                            v = be_dup(&be, v);
                        }
                        else {
                            be_store_home(&be, from, be_const(&be, _PyTRACE_REP_WORD, 0));
                        }
                        be_store_home(&be, to, v);
                    }
                    break;
                }
                case _PyTRACE_TPL_TAKE_HOMES: {
                    int n = (int)wc.opd[op->aux];
                    for (int k = 0; k < n; k++) {
                        int slot = span_slot(&wc, op->aux, k);
                        _PyTraceRef v = be_load_home(&be, slot);
                        be_store_home(&be, slot, be_const(&be, _PyTRACE_REP_WORD, 0));
                        if (wc.nitems_old >= MAX_PENDING) {
                            m->failed = 1;
                            return -1;
                        }
                        int16_t ts = alloc_tpl_slot(&wc);
                        be_store_tpl(&be, (uint16_t)ts, v);
                        wc.items_old_slot[wc.nitems_old++] = ts;
                    }
                    break;
                }
                case _PyTRACE_TPL_CLOSE_ITEMS:
                    for (int k = 0; k < wc.nitems_old; k++) {
                        _PyTraceRef old = be_load_tpl(&be, (uint16_t)wc.items_old_slot[k],
                                                      _PyTRACE_REP_WORD);
                        be_close(&be, old);
                    }
                    wc.nitems_old = 0;
                    break;
                case _PyTRACE_TPL_ARGS_SPEND: {
                    be_publish_ip(&be);
                    int32_t cont_bid = _PyMethodJit_NewBlock(m, -1, be_block(&be)->is_cold);
                    if (cont_bid < 0) {
                        return -1;
                    }
                    M8Block *b = be_block(&be);
                    b->term = M8_TERM_SPEND_ARGS;
                    b->helper_word = w;
                    b->helper_kept_slot = op->aux == _PyTRACE_TPL_NO_VALUE
                        ? -1 : (int64_t)wc.opd[op->aux];
                    b->succ[0] = cont_bid;
                    uint8_t ip_pub = be.ip_published;
                    uint8_t retired = be.frame_retired;
                    be_init(&be, m, cont_bid, w, retired);
                    be.ip_published = ip_pub;
                    for (int v = 0; v < t->nvalues; v++) {
                        wc.cur_val[v] = _PyTRACE_NO_REF;
                    }
                    break;
                }
                case _PyTRACE_TPL_RETIRE: {
                    /* Clear all temporary source homes first, then close them */
                    _PyTraceRef to_close[_PyTRACE_MAX_ARGS];
                    int nc = 0;
                    for (int j = 0; j < op->nargs; j++) {
                        int oi = TPL_ARG(t, op, j)->index;
                        if (wc.opd_local[oi]) {
                            continue;
                        }
                        int slot = (int)wc.opd[oi];
                        to_close[nc++] = be_load_home(&be, slot);
                        be_store_home(&be, slot, be_const(&be, _PyTRACE_REP_WORD, 0));
                    }
                    for (int j = 0; j < nc; j++) {
                        be_close(&be, to_close[j]);
                    }
                    break;
                }
                case _PyTRACE_TPL_CHECK: {
                    _PyTraceRef cond = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    if (be_block(&be)->ir->ins[cond].op == _PyTRACE_OP_trace_Const &&
                        be_block(&be)->ir->ins[cond].imm != 0) {
                        break;  /* statically true guard */
                    }
                    int32_t miss_bid = wc.raw_miss_bid >= 0
                        ? wc.raw_miss_bid
                        : _PyMethodJit_GetMissBlock(m, w);
                    if (miss_bid < 0) {
                        return -1;
                    }
                    int g = _PyMethodJit_AddGuard(m, be_block(&be), miss_bid);
                    if (g < 0) {
                        return -1;
                    }
                    _PyTraceRef ga[1] = {cond};
                    _PyTraceIns gi = {
                        .op = _PyTRACE_OP_trace_Guard, .rep = _PyTRACE_REP_NONE, .nargs = 1,
                        .own = _PyTRACE_OWN_NONE, .keeper = _PyTRACE_NO_REF,
                        .snap = (uint16_t)g,
                    };
                    (void)be_emit(&be, &gi, ga);
                    break;
                }
                case _PyTRACE_TPL_BRANCH: {
                    _PyTraceRef cond = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0), _PyTRACE_REP_BOOL);
                    if (be_block(&be)->ir->ins[cond].op == _PyTRACE_OP_trace_Const) {
                        int taken = be_block(&be)->ir->ins[cond].imm != 0 ? 0 : 1;
                        int32_t bid = wc_resolve_edge(&wc, &be, op->aux + taken, NULL, NULL);
                        if (bid < 0) {
                            return -1;
                        }
                        be_block(&be)->term = M8_TERM_JUMP;
                        be_block(&be)->succ[0] = bid;
                        break;
                    }
                    int32_t t_bid = wc_resolve_edge(&wc, NULL, op->aux + 0, NULL, NULL);
                    int32_t f_bid = wc_resolve_edge(&wc, NULL, op->aux + 1, NULL, NULL);
                    if (t_bid < 0 || f_bid < 0) {
                        return -1;
                    }
                    be_block(&be)->term = M8_TERM_BRANCH;
                    be_block(&be)->cond = cond;
                    be_block(&be)->succ[0] = t_bid;
                    be_block(&be)->succ[1] = f_bid;
                    break;
                }
                case _PyTRACE_TPL_CASES:
                    if (wc_expand_cases(&wc, &be, op, cur_bi, &next_inline_bi) < 0) {
                        return -1;
                    }
                    break;
                case _PyTRACE_TPL_GOTO: {
                    const _PyTraceTplEdge *ge = TPL_EDGE(t, op->aux);
                    if (ge->block != _PyTRACE_TPL_NO_BLOCK &&
                        wc.tb_inline[ge->block] &&
                        wc.tb_inline_next[cur_bi] == (int16_t)ge->block) {
                        wc_bind_inline_edge(&wc, &be, op->aux, _PyTRACE_NO_REF);
                        next_inline_bi = ge->block;
                        break;
                    }
                    int32_t tgt_bid = wc_resolve_edge(&wc, &be, op->aux, NULL, NULL);
                    if (tgt_bid < 0) {
                        return -1;
                    }
                    be_block(&be)->term = M8_TERM_JUMP;
                    be_block(&be)->succ[0] = tgt_bid;
                    break;
                }
                case _PyTRACE_TPL_MISS:
                    be_block(&be)->term = (wc.raw_miss_bid < 0 && wc.tpl->ncands > 0)
                        ? M8_TERM_EXIT_INTERPRET : M8_TERM_EXIT_MISS;
                    be_block(&be)->exit_word = w;
                    break;
                case _PyTRACE_TPL_EXIT: {
                    switch (op->aux) {
                        case 0: {
                            int32_t next_bid = target_word_block(m, w + wc.wlen);
                            if (next_bid < 0) {
                                return -1;
                            }
                            M8Block *b = be_block(&be);
                            b->term = M8_TERM_JUMP;
                            b->succ[0] = next_bid;
                            break;
                        }
                        case 1: {
                            uint32_t tw = (uint32_t)wc.opd[TPL_ARG(t, op, 0)->index];
                            int32_t tgt_bid = target_word_block(m, tw);
                            if (tgt_bid < 0) {
                                return -1;
                            }
                            M8Block *b = be_block(&be);
                            b->term = M8_TERM_JUMP;
                            b->succ[0] = tgt_bid;
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_RAISE: {
                            const _PyTraceTplArg *a0 = TPL_ARG(t, op, 0);
                            const _PyTraceTplArg *a1 = TPL_ARG(t, op, 1);
                            uint32_t entry = (uint32_t)(a0->kind == _PyTRACE_TPLARG_CONST
                                ? wc.consts[a0->index] : (int64_t)wc.opd[a0->index]);
                            uint8_t use_ip = (uint8_t)((a1->kind == _PyTRACE_TPLARG_CONST
                                ? wc.consts[a1->index] : (int64_t)wc.opd[a1->index]) != 0);
                            M8Block *b = be_block(&be);
                            b->term = M8_TERM_EXIT_RAISE;
                            b->exit_word = w;
                            b->raise_entry = entry;
                            b->raise_use_frame_ip = use_ip;
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_REDIRECT: {
                            M8Block *b = be_block(&be);
                            b->term = M8_TERM_EXIT_REDIRECT;
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_ENTER: {
                            /* Publish caller's instr_ptr before switching to child frame */
                            be_publish_ip(&be);
                            _PyTraceRef child = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0),
                                                           _PyTRACE_REP_PTR);
                            M8Block *b = be_block(&be);
                            b->term = M8_TERM_EXIT_DISPATCH;
                            b->disp_frame = child;
                            b->disp_pc = _PyTRACE_NO_REF;  // load child->instr_ptr
                            break;
                        }
                        case _PyTRACE_TPL_EXIT_RETURN: {
                            _PyTraceRef to_frame = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 0),
                                                              _PyTRACE_REP_PTR);
                            _PyTraceRef to_pc = wc_arg_ref(&wc, &be, TPL_ARG(t, op, 1),
                                                           _PyTRACE_REP_PTR);
                            M8Block *b = be_block(&be);
                            b->term = M8_TERM_EXIT_DISPATCH;
                            b->disp_frame = to_frame;
                            b->disp_pc = to_pc;
                            break;
                        }
                        default:
                            m->failed = 1;
                            return -1;
                    }
                    break;
                }
                default:
                    m->failed = 1;
                    return -1;
            }
            }
            cur_bi = next_inline_bi;
        }
        if (m->failed || be_block(&be)->term == M8_TERM_NONE) {
            m->failed = 1;
            return -1;
        }
    }
    assert(!wc.pending_record_call);
    return 0;
}

/* Mirrors Python/jit.c word_has_missed(): returns the family's generic handler
 * if word w is a specialized arm whose feedback shows misses since specialization,
 * else 0. */
static int
word_has_missed(const M8Method *m, uint32_t w)
{
    int handler = m->winfo[w].handler;
    int generic = _PyJit_GenericOf(handler);
    if (generic == handler) {
        return 0;
    }
    _PyFbHeader *h = _PyIR_InstrFeedback(m->code, m->exec, &m->words[w]);
    if (h == NULL || h == _PyIR_FbEntry(m->words, IR_FB_SHARED)) {
        return 0;
    }
    int missed = h->state == FB_POLY || h->state == FB_MEGA || h->jit_missed ||
        h->counter.value_and_backoff != adaptive_counter_cooldown().value_and_backoff;
    return missed ? generic : 0;
}

static int
expand_miss_generic(M8Method *m, uint32_t w, int generic)
{
    int32_t fallback_entry = _PyMethodJit_NewBlock(m, -1, 1);
    int32_t raw_miss = _PyMethodJit_NewBlock(m, -1, 1);
    if (fallback_entry < 0 || raw_miss < 0) {
        return -1;
    }
    m->blocks[raw_miss].term = M8_TERM_EXIT_MISS;
    m->blocks[raw_miss].exit_word = w;
    if (expand_template_word_as(m, w, generic, fallback_entry, 1, raw_miss) < 0) {
        return -1;
    }
    m->winfo[w].miss_block = fallback_entry;
    m->unit->miss_copies++;
    return 0;
}

int
_PyMethodJit_ExpandMethod(M8Method *m)
{
    for (uint32_t w = 0; w < m->nwords; w++) {
        if (!m->winfo[w].is_head || !m->winfo[w].lowered) {
            continue;
        }
        int h = m->winfo[w].handler;
        int generic = word_has_missed(m, w);
        if (generic != 0 && can_lower_template(m, w, generic)) {
            if (expand_miss_generic(m, w, generic) < 0) {
                return -1;
            }
        }
        int rc;
        if (h == ROP_HANDLER_Jump_Warm) {
            rc = expand_jump_warm(m, w);
        }
        else if (h == ROP_HANDLER_Start_Frame) {
            rc = expand_start_frame(m, w);
        }
        else if (h == ROP_HANDLER_Resume_Poll || h == ROP_HANDLER_Resume_Warm) {
            rc = expand_resume_poll(m, w);
        }
        else if (h == ROP_HANDLER_Call_PolyExact) {
            rc = expand_call_poly_exact(m, w);
        }
        else if (h == ROP_HANDLER_Unpack_Tuple) {
            rc = expand_unpack_seq(m, w, 0);
        }
#ifndef Py_GIL_DISABLED
        else if (h == ROP_HANDLER_Unpack_List) {
            rc = expand_unpack_seq(m, w, 1);
        }
#endif
        else {
            rc = expand_template_word_as(m, w, h, m->winfo[w].entry_block, 0, -1);
        }
        if (rc < 0 || m->failed) {
            return -1;
        }
    }
    return 0;
}

#endif  /* _PY_JIT_SUPPORTED */
