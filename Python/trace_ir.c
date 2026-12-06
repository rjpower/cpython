/* The trace IR: its op table, building and verification
 * (Include/internal/pycore_trace_ir.h). */

#include "Python.h"
#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_floatobject.h"
#include "pycore_frame.h"
#include "pycore_ir.h"               // _PyIR_CallOperand()
#include "pycore_interpframe.h"
#include "pycore_jit_memory.h"      // _PY_JIT_SUPPORTED
#include "pycore_list.h"
#include "pycore_long.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_enumobject.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_rop_rows.h"
#include "pycore_trace_facts.h"     // _PyTraceFacts_Kind() for dumps
#include "pycore_trace_ir.h"
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "pycore_rop_leaves.h"      // the rows that the evaluator's leaves define

/* Tracing is compiled out where the JIT is not supported (the free-threaded
 * build) */
#ifdef _PY_JIT_SUPPORTED

#include <stdarg.h>
#include <string.h>

static inline uint64_t
_PyTrace_DoubleBits(double d)
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

static inline double
_PyTrace_BitsDouble(uint64_t bits)
{
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}

/* The op table, the field table, the calls' evaluation adapters and
 * outcomes (Tools/cases_generator/rop_trace_ops.py) */
#include "generated_trace_ops.c.h"

/* Part word w at its C width: the bits above it are undefined */
static inline uint64_t
part_at_width(uint64_t w, int width, int is_signed)
{
    if (width >= 8) {
        return w;
    }
    int shift = 64 - 8 * width;
    return is_signed ? (uint64_t)((int64_t)(w << shift) >> shift) : (w << shift) >> shift;
}

static int
test_holds(const _PyTraceCTest *t, const uint64_t *parts, int ncase)
{
    uint64_t w = part_at_width(parts[t->part], t->width, t->is_signed);
    int64_t v = t->is_signed ? (int64_t)w : 0;
    switch (t->test) {
        case _PyTRACE_CT_TRUE:
        case _PyTRACE_CT_NONNULL:
        case _PyTRACE_CT_NONZERO:
            return w != 0;
        case _PyTRACE_CT_FALSE:
        case _PyTRACE_CT_NULL:
        case _PyTRACE_CT_ZERO:
            return w == 0;
        case _PyTRACE_CT_NEGATIVE:
            return v < 0;
        case _PyTRACE_CT_POSITIVE:
            return v > 0;
        case _PyTRACE_CT_NONNEGATIVE:
            return v >= 0;
        case _PyTRACE_CT_INDEX:
            return w == part_at_width((uint64_t)ncase, t->width, t->is_signed);
    }
    Py_UNREACHABLE();
}

int
_PyTrace_CallOutcome(int op, const uint64_t *parts, _PyTraceRet *ret)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[op];
    assert(info->outcomes != NULL);
    for (int i = 0; i < info->ncases; i++) {
        const _PyTraceCOutcome *o = &info->outcomes[i];
        int holds = 1;
        for (int t = 0; t < o->ntests && holds; t++) {
            holds = test_holds(&o->tests[t], parts, i);
        }
        if (!holds) {
            continue;
        }
        ret->index = i;
        ret->payload = o->payload == _PyTRACE_PART_NONE ? 0 :
            part_at_width(parts[o->payload], o->width, o->is_signed);
        return 0;
    }
    return -1;
}

int
_PyTrace_OpNamed(const char *name)
{
    for (int op = 0; op < _PyTRACE_OP_COUNT; op++) {
        if (strcmp(_PyTrace_Ops[op].name, name) == 0) {
            return op;
        }
    }
    return -1;
}

int
_PyTrace_FieldNamed(const char *name)
{
    for (int f = 0; f < _PyTRACE_FIELD_COUNT; f++) {
        if (strcmp(_PyTrace_Fields[f].name, name) == 0) {
            return f;
        }
    }
    return -1;
}

_PyTraceIR *
_PyTraceIR_New(_PyTraceZone *zone, int kernel)
{
    _PyTraceIR *ir = _PyTraceZone_Alloc(zone, sizeof(_PyTraceIR));
    if (ir != NULL) {
        ir->zone = zone;
        ir->kernel = kernel;
    }
    return ir;
}

uint8_t
_PyTraceIR_DeclaredRep(const _PyTraceIR *ir, const _PyTraceIns *ins, const _PyTraceRef *args)
{
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    uint8_t rep = info->cases[_PyTraceIR_Case(ins)];
    if (ins->op == _PyTRACE_OP_obj_LoadField && ins->field < _PyTRACE_FIELD_COUNT) {
        const _PyTraceFieldInfo *f = &_PyTrace_Fields[ins->field];
        int member = f->shape != _PyTRACE_SHAPE_SCALAR && ins->nargs == 1 && ins->imm < 0;
        rep = member ? _PyTRACE_REP_PTR : f->rep;
    }
    else if (ins->op == _PyTRACE_OP_obj_StoreField && ins->field < _PyTRACE_FIELD_COUNT) {
        rep = _PyTrace_Fields[ins->field].owned ? _PyTrace_Fields[ins->field].rep
                                                : _PyTRACE_REP_NONE;
    }
    if (rep == _PyTRACE_REP_ANY) {
        /* An op of any rep (arith.Add, trace.Phi) has its first operand's;
         * a constant without one is an integer */
        rep = ins->nargs > 0 && args[0] < ir->nins ? ir->ins[args[0]].rep
                                                   : _PyTRACE_REP_I64;
    }
    return rep;
}

_PyTraceRef
_PyTraceIR_Emit(_PyTraceIR *ir, const _PyTraceIns *proto, const _PyTraceRef *args)
{
    if (ir->error || ir->nins >= _PyTRACE_MAX_INS ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->ins, &ir->ins_cap, ir->nins, 1,
                             sizeof(_PyTraceIns)) < 0 ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->locs, &ir->locs_cap, ir->nins, 1,
                             sizeof(uint32_t)) < 0 ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->operands, &ir->operands_cap,
                             ir->noperands, proto->nargs, sizeof(_PyTraceRef)) < 0)
    {
        ir->error = 1;
        return _PyTRACE_NO_REF;
    }
    _PyTraceIns ins = *proto;
    if (!ir->unchecked) {
        assert(ins.keeper == _PyTRACE_NO_REF || ins.keeper < ir->nins);
        for (int i = 0; i < ins.nargs; i++) {
            assert(args[i] < ir->nins || (ins.op == _PyTRACE_OP_trace_Phi && i == 1));
        }
    }
    ins.args = ir->noperands;
    memcpy(&ir->operands[ir->noperands], args, proto->nargs * sizeof(_PyTraceRef));
    ir->noperands += proto->nargs;
    if (ins.rep == _PyTRACE_REP_NONE && ins.op < _PyTRACE_OP_COUNT) {
        ins.rep = _PyTraceIR_DeclaredRep(ir, &ins, args);
    }
    ir->ins[ir->nins] = ins;
    ir->locs[ir->nins] = ir->loc;
    return (_PyTraceRef)ir->nins++;
}

uint16_t
_PyTraceIR_Snapshot(_PyTraceIR *ir, _PyTraceSnapKind kind, uint32_t word,
                    uint32_t raise_entry, const _PyTraceSnapFrame *frames, uint32_t nframes,
                    const _PyTraceHome *homes, uint32_t nhomes,
                    const _PyTraceRef *releases, uint32_t nreleases)
{
    if (ir->error || ir->nsnaps >= _PyTRACE_NO_SNAP ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->snaps, &ir->snaps_cap, ir->nsnaps, 1,
                             sizeof(_PyTraceSnap)) < 0 ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->frames, &ir->frames_cap, ir->nframes,
                             nframes, sizeof(_PyTraceSnapFrame)) < 0 ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->homes, &ir->homes_cap, ir->nhomes,
                             nhomes, sizeof(_PyTraceHome)) < 0 ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->releases, &ir->releases_cap,
                             ir->nreleases, nreleases, sizeof(_PyTraceRef)) < 0)
    {
        ir->error = 1;
        return _PyTRACE_NO_SNAP;
    }
    ir->snaps[ir->nsnaps] = (_PyTraceSnap){
        .kind = (uint8_t)kind, .word = word, .raise_entry = raise_entry,
        .frames = ir->nframes, .nframes = nframes,
        .homes = ir->nhomes, .nhomes = nhomes,
        .releases = ir->nreleases, .nreleases = nreleases};
    memcpy(&ir->frames[ir->nframes], frames, nframes * sizeof(_PyTraceSnapFrame));
    ir->nframes += nframes;
    memcpy(&ir->homes[ir->nhomes], homes, nhomes * sizeof(_PyTraceHome));
    ir->nhomes += nhomes;
    memcpy(&ir->releases[ir->nreleases], releases, nreleases * sizeof(_PyTraceRef));
    ir->nreleases += nreleases;
    return (uint16_t)ir->nsnaps++;
}

int
_PyTraceIR_Code(_PyTraceIR *ir, void *code)
{
    for (uint32_t i = 0; i < ir->ncodes; i++) {
        if (ir->codes[i] == code) {
            return (int)i;
        }
    }
    if (ir->error || _PyTraceZone_Reserve(ir->zone, (void **)&ir->codes, &ir->codes_cap,
                                          ir->ncodes, 1, sizeof(void *)) < 0) {
        ir->error = 1;
        return -1;
    }
    ir->codes[ir->ncodes] = code;
    return (int)ir->ncodes++;
}

int
_PyTraceIR_LFrame(_PyTraceIR *ir, const _PyTraceLFrame *lf)
{
    if (ir->error || ir->nlframes >= _PyTRACE_NO_LFRAME ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->lframes, &ir->lframes_cap,
                             ir->nlframes, 1, sizeof(_PyTraceLFrame)) < 0) {
        ir->error = 1;
        return -1;
    }
    ir->lframes[ir->nlframes] = *lf;
    return (int)ir->nlframes++;
}

int
_PyTraceIR_CopyFrames(_PyTraceIR *out, const _PyTraceIR *ir)
{
    assert(out->ncodes == 0 && out->nlframes == 0);
    for (uint32_t i = 0; i < ir->ncodes; i++) {
        if (_PyTraceIR_Code(out, ir->codes[i]) < 0) {
            return -1;
        }
    }
    for (uint32_t i = 0; i < ir->nlframes; i++) {
        if (_PyTraceIR_LFrame(out, &ir->lframes[i]) < 0) {
            return -1;
        }
    }
    out->callees = ir->callees;
    out->ncallees = ir->ncallees;
    return 0;
}

int
_PyTraceIR_InCallWindow(const _PyIRWord *head, int slot)
{
    if (slot == (int)IR_B(head[0])) {
        return 1;
    }
    int n = _PyIR_CallSlotOperands(head[0]);
    for (int i = 0; i < n; i++) {
        if (_PyIR_CallOperand(head, i) == slot) {
            return 1;
        }
    }
    return 0;
}

int
_PyTraceIR_FlushStores(const _PyTraceIR *ir, int kind, const _PyTraceSnap *s,
                       const _PyTraceHome *home)
{
    if (home->restore == _PyTRACE_RESTORE_KEEP) {
        return 0;
    }
    if (kind == _PyTRACE_FLUSH_ALL) {
        return 1;
    }
    if (home->frame + 1u != s->nframes) {
        return 0;
    }
    if (kind == _PyTRACE_FLUSH_FRAME) {
        return 1;
    }
    const _PyTraceSnapFrame *f = &ir->frames[s->frames + home->frame];
    PyCodeObject *code = (PyCodeObject *)ir->codes[ir->lframes[f->lframe].code];
    return _PyTraceIR_InCallWindow(&code->_co_exec->words[f->word], home->slot);
}

uint8_t
_PyTraceIR_RestoreOf(const _PyTraceIR *ir, _PyTraceRef v)
{
    const _PyTraceIns *ins = &ir->ins[v];
    switch (ins->rep) {
        case _PyTRACE_REP_SCALED:
            return _PyTRACE_RESTORE_INT;
        case _PyTRACE_REP_SIZE:
            return _PyTRACE_RESTORE_INDEX;
        case _PyTRACE_REP_BOOL:
            return _PyTRACE_RESTORE_BOOL;
        case _PyTRACE_REP_F64:
            return _PyTRACE_RESTORE_DOUBLE;
    }
    return ins->own == _PyTRACE_OWN_BORROWED ? _PyTRACE_RESTORE_DUP : _PyTRACE_RESTORE_STORE;
}

/* The unboxed reps (jit.md 4.6): the box rows are the reps' words as the
 * exit's restore actions make them (_PyTrace_Exit's home_word) */
static const _PyTraceRepInfo rep_infos[] = {
    {_PyTRACE_REP_SCALED, _PyTRACE_RESTORE_INT, _PyTRACE_OP_val_FromIntScaled,
     _PyTRACE_OP_val_IntScaled, _PyTRACE_KIND_INT},
    {_PyTRACE_REP_F64, _PyTRACE_RESTORE_DOUBLE, _PyTRACE_OP_val_DoubleWord,
     _PyTRACE_OP_val_AsDouble, _PyTRACE_KIND_FLOAT},
    {_PyTRACE_REP_SIZE, _PyTRACE_RESTORE_INDEX, _PyTRACE_OP_val_TagIndex,
     _PyTRACE_OP_val_UntagIndex, _PyTRACE_KIND_INDEX},
};

const _PyTraceRepInfo *
_PyTraceIR_RepInfo(uint8_t rep)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rep_infos); i++) {
        if (rep_infos[i].rep == rep) {
            return &rep_infos[i];
        }
    }
    return NULL;
}

const _PyTraceRepInfo *
_PyTraceIR_RepOfKind(int kind)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rep_infos); i++) {
        if (rep_infos[i].kind == kind) {
            return &rep_infos[i];
        }
    }
    return NULL;
}

_PyTraceRef
_PyTraceIR_Unboxed(const _PyTraceIR *ir, _PyTraceRef w)
{
    if (w >= ir->nins) {
        return _PyTRACE_NO_REF;
    }
    const _PyTraceIns *made = &ir->ins[w];
    for (size_t r = 0; r < Py_ARRAY_LENGTH(rep_infos); r++) {
        for (int i = 0; i < _PyTRACE_NIDENTITIES; i++) {
            if (_PyTrace_Identities[i].op == rep_infos[r].unbox &&
                made->op == _PyTrace_Identities[i].of &&
                (_PyTrace_Identities[i].ncase == 0xFF ||
                 made->imm == _PyTrace_Identities[i].ncase)) {
                return _PyTraceIR_Operands(ir, made)[0];
            }
        }
    }
    return _PyTRACE_NO_REF;
}

int
_PyTraceIR_Continue(_PyTraceIR *ir, uint16_t snap, const _PyTraceCont *cont,
                    const _PyTraceContValue *values, uint32_t nvalues)
{
    if (ir->error || snap >= ir->nsnaps ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->conts, &ir->conts_cap, ir->nconts, 1,
                             sizeof(_PyTraceCont)) < 0 ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->cont_values, &ir->cont_values_cap,
                             ir->ncont_values, nvalues,
             sizeof(_PyTraceContValue)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    _PyTraceCont *c = &ir->conts[ir->nconts];
    *c = *cont;
    c->values = ir->ncont_values;
    c->nvalues = nvalues;
    memcpy(&ir->cont_values[ir->ncont_values], values, nvalues * sizeof(_PyTraceContValue));
    ir->ncont_values += nvalues;
    ir->snaps[snap].kind = _PyTRACE_SNAP_CONT;
    ir->snaps[snap].cont = ir->nconts++;
    return 0;
}

_PyTraceWork _PyTrace_Work;

int
_PyTraceIR_Elide(_PyTraceIR *ir, _PyTraceRef cond, int want)
{
    if (ir->error ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->elided, &ir->elided_cap, ir->nelided, 1,
             sizeof(_PyTraceElided)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    ir->elided[ir->nelided++] = (_PyTraceElided){ir->nins, cond, (uint8_t)(want != 0)};
    return 0;
}

int
_PyTraceIR_Depend(_PyTraceIR *ir, uint32_t at, _PyTraceRef by, int want)
{
    if (ir->error ||
        _PyTraceZone_Reserve(ir->zone, (void **)&ir->deps, &ir->deps_cap, ir->ndeps, 1,
             sizeof(_PyTraceDep)) < 0)
    {
        ir->error = 1;
        return -1;
    }
    ir->deps[ir->ndeps++] = (_PyTraceDep){at, by, (uint8_t)(want != 0)};
    return 0;
}

void
_PyTraceIR_Count(const _PyTraceIR *ir, _PyTraceCounts *counts)
{
    memset(counts, 0, sizeof(*counts));
    counts->instructions = ir->nins;
    counts->snapshots = ir->nsnaps;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        counts->guards += op == _PyTRACE_OP_trace_Guard || _PyTrace_Ops[op].ncases > 1;
        counts->loads += op == _PyTRACE_OP_obj_LoadField ||
                         op == _PyTRACE_OP_mem_Load8 || op == _PyTRACE_OP_mem_Load16 ||
                         op == _PyTRACE_OP_mem_Load32 || op == _PyTRACE_OP_mem_Load64;
        counts->refcounts += op == _PyTRACE_OP_own_Dup || op == _PyTRACE_OP_own_Close;
    }
}

/* ---- Dumps ------------------------------------------------------------ */

int
_PyTraceIR_WriteInsEx(FILE *out, const _PyTraceIR *ir, const _PyTraceFacts *facts,
                      uint32_t k, int verbose)
{
    const _PyTraceIns *ins = &ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (fprintf(out, "%%%u = %s", (unsigned)k, info->name) < 0) {
        return -1;
    }
    if (ins->op == _PyTRACE_OP_obj_LoadField || ins->op == _PyTRACE_OP_obj_StoreField ||
        ins->op == _PyTRACE_OP_obj_InitField) {
        if (fprintf(out, " %s", _PyTrace_Fields[ins->field].name) < 0) {
            return -1;
        }
    }
    const _PyTraceRef *args = _PyTraceIR_Operands(ir, ins);
    for (int i = 0; i < ins->nargs; i++) {
        if (fprintf(out, i ? ", %%%u" : " %%%u", (unsigned)args[i]) < 0) {
            return -1;
        }
    }
    if ((ins->op == _PyTRACE_OP_trace_Const || info->ncases > 1 ||
         ins->op == _PyTRACE_OP_trace_TplLoad || ins->op == _PyTRACE_OP_trace_TplStore ||
         ins->op == _PyTRACE_OP_mem_Load8 || ins->op == _PyTRACE_OP_mem_Load16 ||
         ins->op == _PyTRACE_OP_mem_Load32 || ins->op == _PyTRACE_OP_mem_Load64 ||
         ins->op == _PyTRACE_OP_mem_Store8 || ins->op == _PyTRACE_OP_mem_Store16 ||
         ins->op == _PyTRACE_OP_mem_Store32 || ins->op == _PyTRACE_OP_mem_Store64 ||
         (ins->imm != 0 && ins->op != _PyTRACE_OP_trace_Guard)) &&
        fprintf(out, " #%lld", (long long)ins->imm) < 0) {
        return -1;
    }
    /* A loop-carried value's kind at the loop's head and its ownership,
     * which the backedge's guards and the optimizer's elisions rest on */
    if (ins->op == _PyTRACE_OP_trace_Phi && ins->rep == _PyTRACE_REP_WORD) {
        static const char *const kinds[] = {"any", "int", "float", "index", "object", "immortal"};
        static const char *const owns[] = {"", "owned", "borrowed", "uncounted"};
        int kind = facts == NULL ? _PyTRACE_KIND_ANY : _PyTraceFacts_Kind(facts, k, k + 1);
        if (fprintf(out, " : %s %s", kinds[kind % 6], owns[ins->own % 4]) < 0) {
            return -1;
        }
        if (ins->keeper != _PyTRACE_NO_REF &&
            fprintf(out, "(k=%%%u)", (unsigned)ins->keeper) < 0) {
            return -1;
        }
    }
    else if (ins->op == _PyTRACE_OP_trace_Phi) {
        static const char *const reps[] = {
            [_PyTRACE_REP_SCALED] = "scaled", [_PyTRACE_REP_F64] = "f64",
            [_PyTRACE_REP_SIZE] = "size", [_PyTRACE_REP_BOOL] = "bool",
            [_PyTRACE_REP_I64] = "i64", [_PyTRACE_REP_PTR] = "ptr"};
        const char *rep = ins->rep < Py_ARRAY_LENGTH(reps) ? reps[ins->rep] : NULL;
        if (fprintf(out, " : %s", rep != NULL ? rep : "?") < 0) {
            return -1;
        }
    }
    else if (verbose && (ins->own != _PyTRACE_OWN_NONE || ins->keeper != _PyTRACE_NO_REF)) {
        static const char *const own_tag[] = {"", "O", "B", "U"};
        const char *tag = ins->own < Py_ARRAY_LENGTH(own_tag) ? own_tag[ins->own] : "?";
        if (ins->keeper != _PyTRACE_NO_REF) {
            if (fprintf(out, " :%s(k=%%%u)", tag, (unsigned)ins->keeper) < 0) {
                return -1;
            }
        }
        else if (fprintf(out, " :%s", tag) < 0) {
            return -1;
        }
    }
    if (ins->snap != _PyTRACE_NO_SNAP) {
        const _PyTraceSnap *s = &ir->snaps[ins->snap];
        static const char *const kinds[] = {"before", "at", "raise", "cont", "complete"};
        if (fprintf(out, " [%s w%u", kinds[s->kind % 5], (unsigned)s->word) < 0) {
            return -1;
        }
        /* The frames past the root: f<i>:%frame@w<word>, or a virtual
         * frame's f<i>:virtual@w<word>; a home of frame i > 0 is
         * f<i>.s<slot>, a virtual frame's function f<i>.fn, and a committed
         * home (stored by a trace.Flush) is s<slot>~ */
        for (uint32_t i = 1; i < s->nframes; i++) {
            const _PyTraceSnapFrame *f = &ir->frames[s->frames + i];
            int r = f->frame == _PyTRACE_NO_REF
                    ? fprintf(out, " f%u:virtual@w%u", (unsigned)i, (unsigned)f->word)
                    : fprintf(out, " f%u:%%%u@w%u", (unsigned)i, (unsigned)f->frame,
                              (unsigned)f->word);
            if (r < 0) {
                return -1;
            }
        }
        for (uint32_t h = 0; h < s->nhomes; h++) {
            const _PyTraceHome *home = &ir->homes[s->homes + h];
            if (home->frame != 0 && fprintf(out, " f%u.", (unsigned)home->frame) < 0) {
                return -1;
            }
            if (home->slot == _PyTRACE_SLOT_FUNC) {
                if (fprintf(out, "fn=%%%u", (unsigned)home->value) < 0) {
                    return -1;
                }
                continue;
            }
            if (fprintf(out, "%ss%u%s%%%u", home->frame != 0 ? "" : " ",
                        (unsigned)home->slot,
                        home->restore == _PyTRACE_RESTORE_KEEP ? "~" : "=",
                        (unsigned)home->value) < 0) {
                return -1;
            }
        }
        for (uint32_t r = 0; r < s->nreleases; r++) {
            if (fprintf(out, " close %%%u", (unsigned)ir->releases[s->releases + r]) < 0) {
                return -1;
            }
        }
        if (s->kind == _PyTRACE_SNAP_CONT) {
            /* The template op it runs from, and its values: v<index>=%ref */
            const _PyTraceCont *ct = &ir->conts[s->cont];
            static const char *const starts[] = {"at", "case", "returned"};
            if (fprintf(out, " from %s b%u.%u", starts[ct->start % 3], (unsigned)ct->block,
                        (unsigned)ct->op) < 0 ||
                (ct->start == _PyTRACE_CONT_CASE &&
                 fprintf(out, " #%u", (unsigned)ct->ncase) < 0) ||
                (ct->payload != _PyTRACE_NO_REF &&
                 fprintf(out, " payload %%%u", (unsigned)ct->payload) < 0) ||
                (ct->out != _PyTRACE_NO_REF &&
                 fprintf(out, " out %%%u", (unsigned)ct->out) < 0)) {
                return -1;
            }
            for (uint32_t i = 0; i < ct->nvalues; i++) {
                const _PyTraceContValue *v = &ir->cont_values[ct->values + i];
                if (fprintf(out, " v%u=%%%u", (unsigned)v->index, (unsigned)v->value) < 0) {
                    return -1;
                }
            }
        }
        if (fputc(']', out) == EOF) {
            return -1;
        }
    }
    return 0;
}

int
_PyTraceIR_WriteIns(FILE *out, const _PyTraceIR *ir, const _PyTraceFacts *facts, uint32_t k)
{
    return _PyTraceIR_WriteInsEx(out, ir, facts, k, 0);
}

int
_PyTraceIR_WriteEx(FILE *out, const _PyTraceIR *ir, int verbose)
{
    /* Without memory for the facts, no kinds */
    _PyTraceFacts facts;
    const _PyTraceFacts *known = _PyTraceFacts_Build(&facts, ir) < 0 ? NULL : &facts;
    int rc = 0;
    for (uint32_t k = 0; k < ir->nins && rc == 0; k++) {
        if (fputs("  ", out) == EOF || _PyTraceIR_WriteInsEx(out, ir, known, k, verbose) < 0 ||
            fputc('\n', out) == EOF) {
            rc = -1;
        }
    }
    return rc;
}

int
_PyTraceIR_Write(FILE *out, const _PyTraceIR *ir)
{
    return _PyTraceIR_WriteEx(out, ir, 0);
}

#endif  /* _PY_JIT_SUPPORTED */
