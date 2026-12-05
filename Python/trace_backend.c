/* The trace backend's target-neutral half (Include/internal/
 * pycore_trace_target.h; pyjit/design/jit.md 6.8 pass 8, 6.10;
 * externs-and-call-backend.md 2).
 *
 * A trace is allocated by a forward linear scan over its SSA order
 * (Python/trace_alloc.c) and emitted in one pass into a buffer, which is
 * then placed in the JIT's code memory (Python/jit_memory.c) with its unwind
 * frame after it (Python/jit_unwind.c).  This file holds the driver, the
 * buffer with its labels, fixups and unwind rows, the frame's layout, the
 * lowering loop, the call sequence, the exit sites and their metadata, and
 * placement; the target (Python/trace_x64.c) holds the register file, the
 * ABI tables, the encoder and instruction selection.
 *
 * Frame.  The trace is entered by a tail call, with the stack as at a
 * function's entry.  The prologue saves the registers the entry's
 * convention preserves (none in the tail-call convention's preserve_none
 * and no_callee_saved_registers forms), then reserves the frame that
 * pycore_trace_target.h lays out, and the stack pointer stays there until
 * an exit's handler or a kernel's return restores it.  The unwind frame
 * states the saves and the reservation.
 *
 * Exits.  Each guard jumps to a stub that stores its exit number and jumps
 * to the trace's handler, which saves every register in the exit state,
 * calls _PyTrace_Exit() (Python/trace_exit.c) and tail-calls what it
 * returns with the state's outgoing frame, next_instr and word. */

#include "Python.h"
#include "pycore_bitutils.h"         // _Py_popcount32()
#include "pycore_code.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_unwind.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_trace.h"
#include "pycore_trace_facts.h"
#include "pycore_honesty.h"
#include "pycore_trace_target.h"
#include "generated_trace_machine.c.h"

#ifdef _PY_JIT_SUPPORTED

#include <stdarg.h>

/* Maximum trace stack frame (saved registers included).  Frames above a
 * 4 KiB page are probed page-by-page in _PyTraceTarget_Prologue(). */
#define MAX_FRAME 65536

/* ---- The buffer, its labels and unwind rows ------------------------------ */

void
_PyTraceCodegen_Error(_PyTraceCodegen *c, const char *format, ...)
{
    if (c->failed) {
        return;
    }
    c->failed = 1;
    va_list va;
    va_start(va, format);
    PyOS_vsnprintf(c->msg, c->msg_size, format, va);
    va_end(va);
}

int
_PyTraceCodegen_Grow(_PyTraceCodegen *c, void **items, int *cap, int len, size_t size)
{
    if (len < *cap) {
        return 0;
    }
    int want = *cap ? *cap * 2 : 32;
    void *more = _PyTraceZone_Grow(c->ir->zone, *items, (size_t)*cap * size,
                                   (size_t)want * size);
    if (more == NULL) {
        _PyTraceCodegen_Error(c, "out of memory");
        return -1;
    }
    *items = more;
    *cap = want;
    return 0;
}

/* The code is full: double it, or fail and start the code again */
void
_PyTraceCodegen_GrowCode(_PyTraceCodegen *c)
{
    uint32_t want = c->cap ? c->cap * 2 : 4096;
    uint8_t *more = _PyTraceZone_Grow(c->ir->zone, c->code, c->cap, want);
    if (more == NULL) {
        _PyTraceCodegen_Error(c, "out of memory");
        c->len = 0;
        return;
    }
    c->code = more;
    c->cap = want;
}

int
_PyTraceCodegen_NewLabel(_PyTraceCodegen *c)
{
    if (_PyTraceCodegen_Grow(c, (void **)&c->labels, &c->labels_cap, c->nlabels,
                             sizeof(uint32_t)) < 0) {
        return 0;
    }
    c->labels[c->nlabels] = UINT32_MAX;
    return c->nlabels++;
}

void
_PyTraceCodegen_Fixup(_PyTraceCodegen *c, int label, uintptr_t target)
{
    if (_PyTraceCodegen_Grow(c, (void **)&c->fixups, &c->fixups_cap, c->nfixups,
                             sizeof(_PyTraceFixup)) == 0) {
        c->fixups[c->nfixups++] = (_PyTraceFixup){c->len, label, target};
    }
}

void
_PyTraceCodegen_Cfi(_PyTraceCodegen *c, uint8_t op, uint8_t cls, uint8_t reg, uint32_t value)
{
    if (_PyTraceCodegen_Grow(c, (void **)&c->cfi, &c->cfi_cap, c->ncfi,
                             sizeof(_PyTraceCfiRow)) == 0) {
        c->cfi[c->ncfi++] = (_PyTraceCfiRow){c->len, op, cls, reg, value};
    }
}

const _PyTraceAbi *
_PyTraceCodegen_EntryAbi(const _PyTraceCodegen *c)
{
    return c->kernel ? &_PyTraceTarget_CAbi : &_PyTraceTarget_TailAbi;
}

/* ---- Exits ------------------------------------------------------------ */

int
_PyTraceCodegen_NewExit(_PyTraceCodegen *c, uint16_t snap)
{
    if (_PyTraceCodegen_Grow(c, (void **)&c->exits, &c->exits_cap, c->nexits,
                             sizeof(_PyTraceExitSite)) < 0) {
        return 0;
    }
    if (c->nexits >= c->max_exits) {
        _PyTraceCodegen_Error(c, "more exits than the snapshots of its instructions");
        return 0;
    }
    c->exits[c->nexits] = (_PyTraceExitSite){_PyTraceCodegen_NewLabel(c), snap, 0, c->at};
    return c->nexits++;
}

int
_PyTraceCodegen_ReturnedCont(const _PyTraceIR *ir, uint16_t snap)
{
    const _PyTraceSnap *s = &ir->snaps[snap];
    return s->kind == _PyTRACE_SNAP_CONT && ir->conts[s->cont].start == _PyTRACE_CONT_RETURNED;
}

void
_PyTraceCodegen_MovesToPhis(_PyTraceCodegen *c, int backedge)
{
    const _PyTraceIR *ir = c->ir;
    _PyTraceMove moves[64];
    int n = 0;
    for (uint32_t k = c->loop + 1;
         k < ir->nins && ir->ins[k].op == _PyTRACE_OP_trace_Phi; k++)
    {
        if (n == (int)Py_ARRAY_LENGTH(moves)) {
            _PyTRACE_FAIL(c, "more than 64 phis");
        }
        _PyTraceV_trace_Phi phi = _PyTraceV_trace_Phi_of(ir, k);
        _PyTraceRef src = backedge ? phi.back : phi.entry;
        moves[n++] = (_PyTraceMove){c->loc[k], c->loc[src],
                                    (uint8_t)_PyTraceCodegen_Class(ir, (_PyTraceRef)k)};
    }
    _PyTraceAlloc_ParallelMove(c, moves, n);
}

/* ---- The call sequence ------------------------------------------------- */

uint32_t
_PyTraceCodegen_CallArea(const _PyTraceCSig *sig, const _PyTraceCallLayout *layout)
{
    /* The stack arguments, then the eightbytes of structs in registers,
     * which are staged there so that no register argument's source is
     * overwritten before it moves */
    uint32_t words = layout->nslots;
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        if (sig->args[p->arg].kind == _PyTRACE_C_AGG && p->at.where != _PyTRACE_LOC_ARG) {
            words++;
        }
    }
    return (uint32_t)_Py_SIZE_ROUND_UP(8 * words, _PyTraceTarget_CAbi.stack_align);
}

/* Argument a into dst, of class cls */
static void
place_arg(_PyTraceCodegen *c, _PyTraceLoc dst, int cls, const _PyTraceCallArg *a)
{
    switch (a->kind) {
        case _PyTRACE_SRC_VALUE:
            _PyTraceTarget_Move(c, dst, a->loc, cls);
            break;
        case _PyTRACE_SRC_IMM:
            _PyTraceTarget_LoadImm(c, dst, a->imm);
            break;
        case _PyTRACE_SRC_STACK:
        case _PyTRACE_SRC_STACK_ADDR:
            _PyTraceTarget_StackWord(c, dst, (int32_t)a->imm, a->kind == _PyTRACE_SRC_STACK_ADDR);
            break;
    }
}

int
_PyTraceCodegen_Call(_PyTraceCodegen *c, const void *fn, const _PyTraceCSig *sig,
                     const _PyTraceCallArg *args, const _PyTraceCallArg *result,
                     _PyTraceCallLayout *layout)
{
    if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, sig, layout) < 0) {
        _PyTraceCodegen_Error(c, "a C signature the convention cannot pass");
        return -1;
    }
    if (layout->result_in_memory && result == NULL) {
        _PyTraceCodegen_Error(c, "a C result in memory, which the call has no place for");
        return -1;
    }
    uint32_t area = _PyTraceCodegen_CallArea(sig, layout);
    if (area > c->out_bytes) {
        _PyTraceCodegen_Error(c, "a call needs %u bytes of the outgoing area, which has %u",
                              area, c->out_bytes);
        return -1;
    }
    /* The outgoing area first: storing it reads the arguments' sources and
     * writes no register but the target's scratch */
    _PyTraceLoc staged[_PyTRACE_MAX_C_PARTS];
    uint32_t next_stage = layout->nslots;
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        const _PyTraceCallArg *a = &args[p->arg];
        if (sig->args[p->arg].kind == _PyTRACE_C_AGG) {
            /* A struct's words, from its address */
            assert(a->kind == _PyTRACE_SRC_VALUE);
            uint32_t slot = p->at.where == _PyTRACE_LOC_ARG ? p->at.spill : next_stage++;
            _PyTraceTarget_CopyWords(c, slot, a->loc, p->word, p->words);
            staged[i] = (_PyTraceLoc){_PyTRACE_LOC_ARG, 0, (uint16_t)slot};
        }
        else if (p->at.where == _PyTRACE_LOC_ARG) {
            place_arg(c, p->at, p->cls, a);
        }
    }
    /* The register arguments that are values: one parallel move */
    _PyTraceMove moves[_PyTRACE_MAX_C_PARTS];
    int n = 0;
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        const _PyTraceCallArg *a = &args[p->arg];
        if (p->at.where != _PyTRACE_LOC_ARG && sig->args[p->arg].kind != _PyTRACE_C_AGG &&
            a->kind == _PyTRACE_SRC_VALUE) {
            moves[n++] = (_PyTraceMove){p->at, a->loc, p->cls};
        }
    }
    _PyTraceAlloc_ParallelMove(c, moves, n);
    /* Then the register arguments that read no register: a memory result's
     * address, immediates, the frame's words, and the staged eightbytes of
     * structs */
    if (layout->result_in_memory) {
        place_arg(c, _PyTraceLoc_Reg(_PyTRACE_GPR, _PyTraceTarget_CAbi.args[_PyTRACE_GPR][0]),
                  _PyTRACE_GPR, result);
    }
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        const _PyTraceCallArg *a = &args[p->arg];
        if (p->at.where == _PyTRACE_LOC_ARG) {
            continue;
        }
        if (sig->args[p->arg].kind == _PyTRACE_C_AGG) {
            _PyTraceTarget_Move(c, p->at, staged[i], p->cls);
        }
        else if (a->kind != _PyTRACE_SRC_VALUE) {
            place_arg(c, p->at, p->cls, a);
        }
    }
    _PyTraceTarget_Call(c, fn);
    return c->failed ? -1 : 0;
}

/* void _PyTrace_DropCall(uint64_t r0, uint64_t r1, const uint64_t *area,
 *                        uint32_t op, uint32_t owned) */
static const _PyTraceCSig DROP_CALL_SIG = {
    5, 0, {{0}},
    {_PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_PTR, _PyTRACE_CS_INT(4, 0),
     _PyTRACE_CS_INT(4, 0)}};

#ifdef Py_HONESTY_SCOPES
/* The result area's word where an assert build saves the honesty scope that
 * a call's replaces (two words), past the three a call uses */
#define SCOPE_WORD 3
#endif

/* The address of the result area, as an argument */
static _PyTraceCallArg
area_arg(_PyTraceCodegen *c)
{
    return (_PyTraceCallArg){_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
}

/* A call of a row's C function under its own signature: its operands, one
 * per argument (a struct by value from its slot), then the out parameter,
 * the result area's address where it is not the op's out slot (the
 * slot is the last operand); the tests of the case it follows; then its
 * payload, the part that case names */
static void
lower_call(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    /* Every row alike: its operands in order, whatever their names */
    const _PyTraceRef *operands = _PyTraceIR_Operands(c->ir, ins);
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    const _PyTraceCSig *sig = &info->csig;
    int to_area = info->out == _PyTRACE_OUT_AREA;
    if (sig->nargs != ins->nargs + to_area || info->outcomes == NULL) {
        _PyTRACE_FAIL(c, "%%%u: %s's operands are not its C function's arguments", k,
                      info->name);
    }
    _PyTraceCallArg args[_PyTRACE_MAX_C_ARGS];
    for (int i = 0; i < ins->nargs; i++) {
        int cls = _PyTraceCodegen_Class(c->ir, operands[i]);
        uint8_t kind = sig->args[i].kind;
        if (cls != (kind == _PyTRACE_C_F64 ? _PyTRACE_FPR : _PyTRACE_GPR)) {
            _PyTRACE_FAIL(c, "%%%u: %s's operand %d is not of its C argument's class", k,
                          info->name, i);
        }
        args[i] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, c->loc[operands[i]], 0};
    }
    if (to_area) {
        args[ins->nargs] = area_arg(c);
    }
    int e = -1;
    if (info->ncases > 1) {
        e = _PyTraceCodegen_NewExit(c, ins->snap);
        if (c->failed) {
            return;
        }
        _PyTraceTarget_StressCheck(c, e);
    }
    /* The out slot's address is the slot operand, whose register the call
     * may clobber where the operand dies at it: such an address is kept in
     * the result area's first word, which a row that writes its slot does
     * not otherwise use */
    _PyTraceLoc slot = {_PyTRACE_LOC_NONE, 0, 0};
    if (info->out == _PyTRACE_OUT_SLOT) {
        slot = c->loc[operands[ins->nargs - 1]];
        if (slot.where == _PyTRACE_LOC_GPR &&
            !(_PyTraceTarget_CAbi.preserved[_PyTRACE_GPR] & (1u << slot.reg))) {
            assert(info->area == 0);
            _PyTraceLoc kept = _PyTraceCodegen_AreaLoc(c, 0);
            _PyTraceTarget_Move(c, kept, slot, _PyTRACE_GPR);
            slot = kept;
        }
    }
#ifdef Py_HONESTY_SCOPES
    /* The extern's scope, with the scope it replaces in the area's words
     * past the call's own */
    int scoped = (info->scope & _PyTRACE_SCOPED) != 0;
    int32_t save = (int32_t)c->area_off + 8 * SCOPE_WORD;
    if (scoped) {
        _PyTraceTarget_ScopeEnter(c, info->scope & ~_PyTRACE_SCOPED, info->name, save);
    }
#endif
    _PyTraceCallLayout layout;
    _PyTraceCallArg result = area_arg(c);
    if (_PyTraceCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
        return;
    }
#ifdef Py_HONESTY_SCOPES
    if (scoped) {
        _PyTraceTarget_ScopeLeave(c, save);
    }
#endif
    /* Where each part the call left is */
    _PyTraceLoc parts[_PyTRACE_NPARTS];
    for (int p = 0; p < _PyTRACE_NPARTS; p++) {
        parts[p] = (_PyTraceLoc){_PyTRACE_LOC_NONE, 0, 0};
    }
    for (int r = 0; r < 2 && r < layout.nresult && !layout.result_in_memory; r++) {
        parts[_PyTRACE_PART_R0 + r] = layout.result[r].at;
    }
    for (uint32_t w = 0; w < 3 && 8 * w < info->area; w++) {
        parts[_PyTRACE_PART_M0 + w] = _PyTraceCodegen_AreaLoc(c, (int)w);
    }
    parts[_PyTRACE_PART_SLOT] = slot;
    int64_t ncase = info->ncases > 1 ? _PyTraceIR_Case(ins) : 0;
    const _PyTraceCOutcome *o = &info->outcomes[ncase];
    if (e >= 0) {
        int exit = c->exits[e].label;
        /* Another case's payload may be an owner, which the exit drops; a
         * continuation exit decodes the case and payload from the parts
         * itself */
        uint32_t others = info->owned & ~(1u << ncase);
        if (_PyTraceCodegen_ReturnedCont(c->ir, ins->snap)) {
            others = 0;
            c->exits[e].call_op = ins->op;
            memcpy(c->exits[e].parts, parts, sizeof(parts));
        }
        if (others == 0) {
            for (int t = 0; t < o->ntests; t++) {
                _PyTraceTarget_Test(c, &o->tests[t], parts[o->tests[t].part], (int)ncase, 0,
                                    exit);
            }
        }
        else {
            /* The tests but the last go to the drop when they fail, the
             * last over it when it holds */
            int hit = _PyTraceCodegen_NewLabel(c);
            int miss = _PyTraceCodegen_NewLabel(c);
            for (int t = 0; t < o->ntests; t++) {
                int last = t == o->ntests - 1;
                _PyTraceTarget_Test(c, &o->tests[t], parts[o->tests[t].part], (int)ncase,
                                    last, last ? hit : miss);
            }
            _PyTraceCodegen_Bind(c, miss);
            _PyTraceLoc r0 = parts[_PyTRACE_PART_R0], r1 = parts[_PyTRACE_PART_R1];
            _PyTraceCallArg drop[5] = {
                {_PyTRACE_SRC_IMM, {0}, 0},
                {_PyTRACE_SRC_IMM, {0}, 0},
                area_arg(c),
                {_PyTRACE_SRC_IMM, {0}, (int64_t)ins->op},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)others},
            };
            if (r0.where == _PyTRACE_LOC_GPR) {
                drop[0] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, r0, 0};
            }
            if (r1.where == _PyTRACE_LOC_GPR) {
                drop[1] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, r1, 0};
            }
            _PyTraceCallLayout drop_layout;
            if (_PyTraceCodegen_Call(c, (const void *)_PyTrace_DropCall, &DROP_CALL_SIG,
                                     drop, NULL, &drop_layout) < 0) {
                return;
            }
            _PyTraceTarget_Jump(c, exit);
            _PyTraceCodegen_Bind(c, hit);
        }
    }
    if (!_PyTraceCodegen_HasResult(ins)) {
        return;
    }
    if (o->payload == _PyTRACE_PART_NONE || parts[o->payload].where == _PyTRACE_LOC_NONE) {
        _PyTRACE_FAIL(c, "%%%u: case %d of %s has no payload part", k, (int)ncase, info->name);
    }
    _PyTraceTarget_MovePart(c, c->cur[k], parts[o->payload], _PyTraceCodegen_Class(c->ir, k),
                            o->width, o->is_signed);
    _PyTraceCodegen_Define(c, k);
}

#ifndef NDEBUG
/* The registers a MACHINE op's lowering wrote are its result's, the
 * target's scratch registers and what its row declares
 * (externs-and-call-backend.md 4.1) */
static void
check_writes(_PyTraceCodegen *c, _PyTraceRef k, const _PyTraceIns *ins)
{
    const _PyTraceMachineRow *con = &_PyTrace_Machine[ins->op];
    if (con->flags & _PyTRACE_CON_LEAVES) {
        return;
    }
    uint32_t allowed[_PyTRACE_NCLASSES];
    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        allowed[cls] = _PyTraceTarget_Regs[cls].scratch |
                       _PyTraceTarget_Rows[ins->op].clobbers[cls];
        if (con->flags & _PyTRACE_CON_CALL) {
            allowed[cls] |= ~_PyTraceTarget_CAbi.preserved[cls];
        }
    }
    _PyTraceLoc l = c->cur[k];
    if (_PyTraceCodegen_HasResult(ins) &&
        (l.where == _PyTRACE_LOC_GPR || l.where == _PyTRACE_LOC_FPR)) {
        allowed[_PyTraceCodegen_Class(c->ir, k)] |= 1u << l.reg;
    }
    if (con->flags & _PyTRACE_CON_PHIS) {
        for (uint32_t p = k + 1; p < c->ir->nins && c->ir->ins[p].op == _PyTRACE_OP_trace_Phi;
             p++) {
            _PyTraceLoc pl = c->loc[p];
            if (pl.where == _PyTRACE_LOC_GPR || pl.where == _PyTRACE_LOC_FPR) {
                allowed[_PyTraceCodegen_Class(c->ir, (_PyTraceRef)p)] |= 1u << pl.reg;
            }
        }
    }
    for (int cls = 0; cls < _PyTRACE_NCLASSES; cls++) {
        uint32_t extra = c->written[cls] & ~allowed[cls];
        if (extra) {
            _PyTRACE_FAIL(c, "%%%u: %s writes %s register %d, which its row does not declare",
                          k, _PyTrace_Ops[ins->op].name, cls == _PyTRACE_FPR ? "FPR" : "GPR",
                          __builtin_ctz(extra));
        }
    }
}
#endif

void
_PyTraceCodegen_Lower(_PyTraceCodegen *c, _PyTraceRef k)
{
    const _PyTraceIns *ins = &c->ir->ins[k];
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (info->lowering == _PyTRACE_LOWER_CALL) {
        lower_call(c, k, ins);
        return;
    }
    if (info->lowering != _PyTRACE_LOWER_MACHINE) {
        _PyTRACE_FAIL(c, "%%%u: %s is not lowered", k, info->name);
    }
    memset(c->written, 0, sizeof(c->written));
    _PyTraceTarget_Lower(c, k);
#ifndef NDEBUG
    check_writes(c, k, ins);
#endif
}

/* The outgoing area: the largest that a called row's layout needs.  The
 * backend's own calls take no stack arguments. */
static uint32_t
outgoing_area(_PyTraceCodegen *c)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t area = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyTraceOpInfo *info = &_PyTrace_Ops[ir->ins[k].op];
        if (info->lowering != _PyTRACE_LOWER_CALL) {
            continue;
        }
        _PyTraceCallLayout layout;
        if (_PyTraceAbi_Classify(&_PyTraceTarget_CAbi, &info->csig, &layout) < 0) {
            _PyTraceCodegen_Error(c, "%%%u: %s has a C signature the convention cannot pass",
                                  k, info->name);
            return 0;
        }
        uint32_t need = _PyTraceCodegen_CallArea(&info->csig, &layout);
        area = need > area ? need : area;
    }
    return area;
}

/* The exits' stubs, then the handler they go to */
static void
emit_exits(_PyTraceCodegen *c)
{
    int handler = _PyTraceCodegen_NewLabel(c);
    for (int e = 0; e < c->nexits; e++) {
        _PyTraceCodegen_Bind(c, c->exits[e].label);
        _PyTraceTarget_ExitStub(c, e, handler);
    }
    _PyTraceCodegen_Bind(c, handler);
    _PyTraceTarget_ExitHandler(c);
}

static size_t
write_frame(_PyTraceCodegen *c, uint8_t *buffer, size_t code_size)
{
    _PyJitUnwind u;
    _PyJitUnwind_Begin(&u, buffer, code_size);
    uint32_t at = 0;
    for (int i = 0; i < c->ncfi; i++) {
        _PyTraceCfiRow *row = &c->cfi[i];
        _PyJitUnwind_Advance(&u, row->at - at);
        at = row->at;
        switch (row->op) {
            case _PyTRACE_CFI_OFFSET_CFA:
                _PyJitUnwind_DefCfaOffset(&u, row->value);
                break;
            case _PyTRACE_CFI_SAVED:
                _PyJitUnwind_Offset(&u, _PyTraceTarget_Regs[row->cls].dwarf[row->reg],
                                    row->value);
                break;
            case _PyTRACE_CFI_REMEMBER:
                _PyJitUnwind_RememberState(&u);
                break;
            case _PyTRACE_CFI_RESTORE:
                _PyJitUnwind_RestoreState(&u);
                break;
            case _PyTRACE_CFI_DEF_CFA:
                _PyJitUnwind_DefCfa(&u, _PyTraceTarget_Regs[row->cls].dwarf[row->reg],
                                    row->value);
                break;
        }
    }
    _PyJitUnwind_End(&u);
    return _PyJitUnwind_Terminate(&u);
}

/* ---- The compiled trace ----------------------------------------------- */

/* The next n items of size bytes in the trace's block, zeroed, or NULL if
 * the block is full (it holds what trace_block_size() counted) */
static void *
take(_PyTraceCodegen *c, size_t n, size_t size, size_t align)
{
    uintptr_t at = _Py_SIZE_ROUND_UP((uintptr_t)c->pool, align);
    size_t bytes = n * size;
    if ((uintptr_t)c->pool_end < at || (size_t)((uintptr_t)c->pool_end - at) < bytes) {
        return NULL;
    }
    c->pool = (char *)at + bytes;
    return (void *)at;
}
#define TAKE(c, n, T) ((T *)take((c), (n), sizeof(T), _Alignof(T)))

/* The kind of the word an exit at instruction at writes for v (home_word()
 * in trace_exit.c): what a side trace from the exit knows of the home at its
 * start.  A double's word is an inline float where it is not NaN; a NaN's is
 * an immortal float, so a double that may be NaN gives no kind.  An immortal
 * kind includes NULL. */
static uint8_t
written_kind(const _PyTraceCodegen *c, _PyTraceRef v, uint32_t at)
{
    switch (c->ir->ins[v].rep) {
        case _PyTRACE_REP_SCALED:
            return _PyTRACE_KIND_INT;
        case _PyTRACE_REP_F64:
            return (c->has_facts &&
                    _PyTraceFacts_Has(&c->facts, v, _PyTRACE_FACT_BIT(_PyTRACE_FACT_NOT_NAN), at))
                   ? _PyTRACE_KIND_FLOAT : _PyTRACE_KIND_ANY;
        case _PyTRACE_REP_SIZE:
            return _PyTRACE_KIND_INDEX;
        case _PyTRACE_REP_BOOL:
            return _PyTRACE_KIND_OBJECT;
        case _PyTRACE_REP_WORD: {
            uint8_t kind = c->has_facts ? (uint8_t)_PyTraceFacts_Kind(&c->facts, v, at)
                                        : _PyTRACE_KIND_ANY;
            return kind == _PyTRACE_KIND_IMMORTAL ? _PyTRACE_KIND_ANY : kind;
        }
    }
    return _PyTRACE_KIND_ANY;
}

/* Whether lowering instruction k can emit an exit site */
static int
emits_exit(const _PyTraceCodegen *c, uint32_t k)
{
    const _PyTraceIns *ins = &c->ir->ins[k];
    if (ins->snap == _PyTRACE_NO_SNAP || ins->op == _PyTRACE_OP_trace_Flush) {
        return 0;
    }
    if (ins->op == _PyTRACE_OP_own_Close) {
        _PyTraceRef v = _PyTraceV_own_Close_of(c->ir, k).value;
        int is_uncounted = c->has_facts ? _PyTraceFacts_Uncounted(&c->facts, v, k)
                                        : (c->ir->ins[v].rep != _PyTRACE_REP_WORD);
        if (is_uncounted) {
            return 0;
        }
    }
    const _PyTraceOpInfo *info = &_PyTrace_Ops[ins->op];
    if (info->lowering == _PyTRACE_LOWER_CALL && info->ncases <= 1) {
        return 0;
    }
    return 1;
}

static uint32_t
count_dirty_homes(const _PyTraceIR *ir, const _PyTraceSnap *s)
{
    uint32_t nh = 0;
    for (uint32_t h = 0; h < s->nhomes; h++) {
        if (ir->homes[s->homes + h].restore != _PyTRACE_RESTORE_KEEP) {
            nh++;
        }
    }
    return nh;
}

/* Fill dst[0..s->nframes-1] with zeroed padding so memcmp is exact */
static void
fill_exit_frames(const _PyTraceCodegen *c, const _PyTraceSnap *s, _PyTraceExitFrame *dst)
{
    const _PyTraceIR *ir = c->ir;
    memset(dst, 0, (size_t)s->nframes * sizeof(_PyTraceExitFrame));
    /* The root's pointer is the trace's frame, which the exit has; a
     * virtual frame has none, and the exit builds it from its logical
     * frame */
    for (uint32_t i = 1; i < s->nframes; i++) {
        const _PyTraceSnapFrame *f = &ir->frames[s->frames + i];
        const _PyTraceLFrame *lf = &ir->lframes[f->lframe];
        if (f->frame != _PyTRACE_NO_REF) {
            dst[i].frame = c->loc[f->frame];
            dst[i].complete = lf->complete;
            continue;
        }
        PyCodeObject *code = (PyCodeObject *)ir->codes[lf->code];
        dst[i].exec = code->_co_exec;
        dst[i].call_word = lf->call_word;
        dst[i].ret_word = lf->ret_word;
        dst[i].return_slot = lf->return_slot;
        dst[i].complete = lf->complete;
    }
}

/* Fill dst with only the non-KEEP homes of s, zeroing padding bytes */
static uint32_t
fill_exit_homes(const _PyTraceCodegen *c, const _PyTraceSnap *s, uint32_t at,
                _PyTraceExitHome *dst)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t nh = count_dirty_homes(ir, s);
    if (nh == 0) {
        return 0;
    }
    memset(dst, 0, (size_t)nh * sizeof(_PyTraceExitHome));
    uint32_t out = 0;
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyTraceHome *home = &ir->homes[s->homes + h];
        if (home->restore == _PyTRACE_RESTORE_KEEP) {
            continue;
        }
        dst[out].slot = home->slot;
        dst[out].frame = home->frame;
        dst[out].restore = home->restore;
        dst[out].kind = written_kind(c, home->value, at);
        dst[out].loc = c->loc[home->value];
        out++;
    }
    return out;
}

static void
fill_exit_releases(const _PyTraceCodegen *c, const _PyTraceSnap *s, _PyTraceLoc *dst)
{
    static_assert(sizeof(_PyTraceLoc) == 4, "_PyTraceLoc must have no padding");
    const _PyTraceIR *ir = c->ir;
    for (uint32_t r = 0; r < s->nreleases; r++) {
        dst[r] = c->loc[ir->releases[s->releases + r]];
    }
}

typedef struct {
    const void *data;
    size_t bytes;
    uint64_t hash;
} exit_slice;

typedef struct {
    exit_slice *items;
    int n, cap;
} exit_slice_set;

static uint64_t
slice_hash(const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < bytes; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static const void *
slice_set_find(const exit_slice_set *set, const void *data, size_t bytes, uint64_t hash)
{
    for (int i = 0; i < set->n; i++) {
        if (set->items[i].hash == hash && set->items[i].bytes == bytes &&
            memcmp(set->items[i].data, data, bytes) == 0) {
            return set->items[i].data;
        }
    }
    return NULL;
}

static int
slice_set_add(_PyTraceCodegen *c, exit_slice_set *set, const void *data, size_t bytes,
              uint64_t hash)
{
    if (_PyTraceCodegen_Grow(c, (void **)&set->items, &set->cap, set->n,
                             sizeof(exit_slice)) < 0) {
        return -1;
    }
    set->items[set->n++] = (exit_slice){data, bytes, hash};
    return 0;
}

static int
alloc_exit_scratch(_PyTraceCodegen *c, _PyTraceExitFrame **fbuf, _PyTraceExitHome **hbuf,
                   _PyTraceLoc **rbuf)
{
    const _PyTraceIR *ir = c->ir;
    uint32_t max_frames = 0, max_homes = 0, max_releases = 0;
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        const _PyTraceSnap *s = &ir->snaps[i];
        if (s->nframes > max_frames) {
            max_frames = s->nframes;
        }
        if (s->nhomes > max_homes) {
            max_homes = s->nhomes;
        }
        if (s->nreleases > max_releases) {
            max_releases = s->nreleases;
        }
    }
    *fbuf = max_frames ? _PyTraceZone_Alloc(ir->zone, (size_t)max_frames * sizeof(_PyTraceExitFrame))
                       : NULL;
    *hbuf = max_homes ? _PyTraceZone_Alloc(ir->zone, (size_t)max_homes * sizeof(_PyTraceExitHome))
                      : NULL;
    *rbuf = max_releases ? _PyTraceZone_Alloc(ir->zone, (size_t)max_releases * sizeof(_PyTraceLoc))
                         : NULL;
    if ((max_frames && *fbuf == NULL) || (max_homes && *hbuf == NULL) ||
        (max_releases && *rbuf == NULL)) {
        _PyTraceCodegen_Error(c, "out of memory");
        return -1;
    }
    return 0;
}

/* What the exits of c need in the trace's pool, in bytes, after filtering
 * _PyTRACE_RESTORE_KEEP homes and deduplicating identical frames, homes and
 * releases slices across exits.  Called after register allocation so all
 * locations and c->nconsts are known. */
static size_t
exits_size(_PyTraceCodegen *c, int *max_exits)
{
    const _PyTraceIR *ir = c->ir;
    size_t bytes = 0;
    int n = 0;
    _PyTraceExitFrame *fbuf = NULL;
    _PyTraceExitHome *hbuf = NULL;
    _PyTraceLoc *rbuf = NULL;
    if (alloc_exit_scratch(c, &fbuf, &hbuf, &rbuf) < 0) {
        *max_exits = 0;
        return 0;
    }
    exit_slice_set frame_set = {0}, home_set = {0}, rel_set = {0};
#define NEED(count, T) (bytes += (size_t)(count) * sizeof(T) + _Alignof(T) - 1)
    if (c->nconsts != 0) {
        NEED(c->nconsts, uint64_t);
    }
    for (uint32_t k = 0; k < ir->nins; k++) {
        if (!emits_exit(c, k)) {
            continue;
        }
        const _PyTraceSnap *s = &ir->snaps[ir->ins[k].snap];
        n++;
        if (s->nframes != 0) {
            fill_exit_frames(c, s, fbuf);
            size_t fb = (size_t)s->nframes * sizeof(_PyTraceExitFrame);
            uint64_t fh = slice_hash(fbuf, fb);
            if (slice_set_find(&frame_set, fbuf, fb, fh) == NULL) {
                void *copy = _PyTraceZone_Alloc(ir->zone, fb);
                if (copy == NULL) {
                    _PyTraceCodegen_Error(c, "out of memory");
                    *max_exits = 0;
                    return 0;
                }
                memcpy(copy, fbuf, fb);
                if (slice_set_add(c, &frame_set, copy, fb, fh) < 0) {
                    *max_exits = 0;
                    return 0;
                }
                NEED(s->nframes, _PyTraceExitFrame);
            }
        }
        uint32_t nh = fill_exit_homes(c, s, k, hbuf);
        if (nh != 0) {
            size_t hb = (size_t)nh * sizeof(_PyTraceExitHome);
            uint64_t hh = slice_hash(hbuf, hb);
            if (slice_set_find(&home_set, hbuf, hb, hh) == NULL) {
                void *copy = _PyTraceZone_Alloc(ir->zone, hb);
                if (copy == NULL) {
                    _PyTraceCodegen_Error(c, "out of memory");
                    *max_exits = 0;
                    return 0;
                }
                memcpy(copy, hbuf, hb);
                if (slice_set_add(c, &home_set, copy, hb, hh) < 0) {
                    *max_exits = 0;
                    return 0;
                }
                NEED(nh, _PyTraceExitHome);
            }
        }
        if (s->nreleases != 0) {
            fill_exit_releases(c, s, rbuf);
            size_t rb = (size_t)s->nreleases * sizeof(_PyTraceLoc);
            uint64_t rh = slice_hash(rbuf, rb);
            if (slice_set_find(&rel_set, rbuf, rb, rh) == NULL) {
                void *copy = _PyTraceZone_Alloc(ir->zone, rb);
                if (copy == NULL) {
                    _PyTraceCodegen_Error(c, "out of memory");
                    *max_exits = 0;
                    return 0;
                }
                memcpy(copy, rbuf, rb);
                if (slice_set_add(c, &rel_set, copy, rb, rh) < 0) {
                    *max_exits = 0;
                    return 0;
                }
                NEED(s->nreleases, _PyTraceLoc);
            }
        }
        if (s->kind == _PyTRACE_SNAP_CONT) {
            NEED(1, _PyTraceExitCont);
            uint32_t nv = ir->conts[s->cont].nvalues;
            if (nv != 0) {
                NEED(nv, _PyTraceLoc);
                NEED(nv, uint16_t);
            }
        }
    }
#undef NEED
    *max_exits = n;
    return bytes;
}

/* A continuation exit's start, with the locations of what it reads */
static int
exit_cont(_PyTraceCodegen *c, const _PyTraceExitSite *site, const _PyTraceSnap *s,
          _PyTraceExitInfo *x)
{
    if (s->kind != _PyTRACE_SNAP_CONT) {
        return 0;
    }
    const _PyTraceIR *ir = c->ir;
    const _PyTraceCont *cont = &ir->conts[s->cont];
    _PyTraceExitCont *xc = TAKE(c, 1, _PyTraceExitCont);
    if (xc == NULL) {
        return -1;
    }
    x->cont = xc;
    *xc = (_PyTraceExitCont){cont->handler, cont->block, cont->op, cont->start, cont->ncase};
    if (cont->payload != _PyTRACE_NO_REF) {
        xc->payload = c->loc[cont->payload];
    }
    if (cont->out != _PyTRACE_NO_REF) {
        xc->out = c->loc[cont->out];
    }
    if (cont->start == _PyTRACE_CONT_RETURNED) {
        /* The parts the call left: registers, which the exit handler saved,
         * and words of the frame */
        xc->call_op = site->call_op;
        memcpy(xc->parts, site->parts, sizeof(xc->parts));
        if (xc->out.where != _PyTRACE_LOC_NONE) {
            xc->parts[_PyTRACE_PART_SLOT] = xc->out;
        }
    }
    if (cont->nvalues != 0) {
        xc->values = TAKE(c, cont->nvalues, _PyTraceLoc);
        xc->index = TAKE(c, cont->nvalues, uint16_t);
        if (xc->index == NULL || xc->values == NULL) {
            return -1;
        }
        xc->nvalues = cont->nvalues;
        for (uint32_t i = 0; i < cont->nvalues; i++) {
            const _PyTraceContValue *v = &ir->cont_values[cont->values + i];
            xc->index[i] = v->index;
            xc->values[i] = c->loc[v->value];
        }
    }
    return 0;
}

/* Fill the trace's exits (already in its block) from the exit sites,
 * skipping KEEP homes and deduplicating identical frames, homes and releases
 * arrays across exits in the same trace */
static int
exit_infos(_PyTraceCodegen *c)
{
    const _PyTraceIR *ir = c->ir;
    _PyTraceExitInfo *exits = c->trace->exits;
    if (c->nconsts != 0) {
        c->trace->consts = TAKE(c, c->nconsts, uint64_t);
        if (c->trace->consts == NULL) {
            return -1;
        }
        memcpy(c->trace->consts, c->consts, c->nconsts * sizeof(uint64_t));
    }
    _PyTraceExitFrame *fbuf = NULL;
    _PyTraceExitHome *hbuf = NULL;
    _PyTraceLoc *rbuf = NULL;
    if (alloc_exit_scratch(c, &fbuf, &hbuf, &rbuf) < 0) {
        return -1;
    }
    exit_slice_set frame_set = {0}, home_set = {0}, rel_set = {0};
    for (int e = 0; e < c->nexits; e++) {
        const _PyTraceSnap *s = &ir->snaps[c->exits[e].snap];
        _PyTraceExitInfo *x = &exits[e];
        x->kind = s->kind;
        x->word = s->word;
        x->raise_entry = s->raise_entry;
        x->nreleases = s->nreleases;
        x->end = c->exits[e].end;
        x->peeled = (c->loop != UINT32_MAX && c->exits[e].at < c->loop) ? 1 : 0;
        x->nframes = s->nframes;
        if (s->nframes != 0) {
            fill_exit_frames(c, s, fbuf);
            size_t fb = (size_t)s->nframes * sizeof(_PyTraceExitFrame);
            uint64_t fh = slice_hash(fbuf, fb);
            const void *existing = slice_set_find(&frame_set, fbuf, fb, fh);
            if (existing != NULL) {
                x->frames = (_PyTraceExitFrame *)existing;
            }
            else {
                x->frames = TAKE(c, s->nframes, _PyTraceExitFrame);
                if (x->frames == NULL) {
                    return -1;
                }
                memcpy(x->frames, fbuf, fb);
                if (slice_set_add(c, &frame_set, x->frames, fb, fh) < 0) {
                    return -1;
                }
            }
        }
        uint32_t nh = fill_exit_homes(c, s, c->exits[e].at, hbuf);
        x->nhomes = nh;
        if (nh != 0) {
            size_t hb = (size_t)nh * sizeof(_PyTraceExitHome);
            uint64_t hh = slice_hash(hbuf, hb);
            const void *existing = slice_set_find(&home_set, hbuf, hb, hh);
            if (existing != NULL) {
                x->homes = (_PyTraceExitHome *)existing;
            }
            else {
                x->homes = TAKE(c, nh, _PyTraceExitHome);
                if (x->homes == NULL) {
                    return -1;
                }
                memcpy(x->homes, hbuf, hb);
                if (slice_set_add(c, &home_set, x->homes, hb, hh) < 0) {
                    return -1;
                }
            }
        }
        if (s->nreleases != 0) {
            fill_exit_releases(c, s, rbuf);
            size_t rb = (size_t)s->nreleases * sizeof(_PyTraceLoc);
            uint64_t rh = slice_hash(rbuf, rb);
            const void *existing = slice_set_find(&rel_set, rbuf, rb, rh);
            if (existing != NULL) {
                x->releases = (_PyTraceLoc *)existing;
            }
            else {
                x->releases = TAKE(c, s->nreleases, _PyTraceLoc);
                if (x->releases == NULL) {
                    return -1;
                }
                memcpy(x->releases, rbuf, rb);
                if (slice_set_add(c, &rel_set, x->releases, rb, rh) < 0) {
                    return -1;
                }
            }
        }
        if (exit_cont(c, &c->exits[e], s, x) < 0) {
            return -1;
        }
    }
    if (c->loop != UINT32_MAX) {
        for (int e = 0; e < c->nexits; e++) {
            if (!exits[e].peeled) {
                continue;
            }
            for (int j = 0; j < c->nexits; j++) {
                if (exits[j].peeled) {
                    continue;
                }
                if (exits[j].word == exits[e].word &&
                    exits[j].nframes == exits[e].nframes &&
                    exits[j].kind != _PyTRACE_SNAP_RAISE &&
                    exits[j].kind != _PyTRACE_SNAP_COMPLETE &&
                    exits[j].kind != _PyTRACE_SNAP_CONT) {
                    exits[e].peeled_dup = 1;
                    break;
                }
            }
        }
    }
    return 0;
}

void
_PyCompiledTrace_Free(_PyCompiledTrace *trace)
{
    if (trace == NULL) {
        return;
    }
    if (trace->exits != NULL) {
        for (uint32_t e = 0; e < trace->nexits; e++) {
            if (trace->exits[e].fast_link.start != NULL) {
                _PyJitMemory_Free(&trace->exits[e].fast_link);
            }
        }
    }
    if (trace->code.start != NULL) {
        /* The unwinder reads the frame to forget it: deregister first */
        _PyJitUnwind_Deregister(&trace->unwind);
        _PyJitMemory_Free(&trace->code);
    }
    if (trace->iterations != NULL) {
        _PyTrace_SlotFree(_PyInterpreterState_GET(), trace->iterations);
    }
    for (uint32_t i = 0; i < trace->ninlined; i++) {
        Py_DECREF(trace->inlined[i]);
    }
    _PyTraceOwned_Free(trace->callees);
    PyMem_RawFree(trace);
}

static void
free_base(_PyTrace *base)
{
    _PyCompiledTrace_Free((_PyCompiledTrace *)base);
}

/* The trace's name for gdb and the perf map */
static void
trace_name(char *name, size_t size, const _PyTraceIR *ir, PyCodeObject *root, uint32_t anchor)
{
    PyOS_snprintf(name, size, "py::trace:kernel");
    if (root == NULL) {
        return;
    }
    int has_loop = 0, has_link = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        if (op == _PyTRACE_OP_trace_Loop) {
            has_loop = 1;
            break;
        }
        if (op == _PyTRACE_OP_trace_Link) {
            has_link = 1;
        }
    }
    PyObject *exc = PyErr_GetRaisedException();
    const char *qualname = PyUnicode_AsUTF8(root->co_qualname);
    const char *filename = PyUnicode_AsUTF8(root->co_filename);
    if (qualname != NULL && filename != NULL) {
        if (has_loop) {
            PyOS_snprintf(name, size, "py::trace:root:%s:%s:%u", qualname, filename, anchor);
        }
        else if (has_link) {
            PyOS_snprintf(name, size, "py::trace:side:%s:%s:%u", qualname, filename, anchor);
        }
        else {
            PyOS_snprintf(name, size, "py::trace:%s:%s:%u", qualname, filename, anchor);
        }
    }
    PyErr_Clear();
    PyErr_SetRaisedException(exc);
}

/* Place the code and its frame in code memory, and resolve the jumps */
static int
place(_PyTraceCodegen *c)
{
    _PyCompiledTrace *t = c->trace;
    size_t frame_offset = _Py_SIZE_ROUND_UP(c->len, 8);
    size_t bound = 128 + (size_t)c->ncfi * 16;
    uint8_t *frame = _PyTraceZone_Alloc(c->ir->zone, bound);
    if (frame == NULL) {
        _PyTraceCodegen_Error(c, "out of memory");
        return -1;
    }
    size_t frame_size = write_frame(c, frame, c->len);
    assert(frame_size <= bound);
    if (_PyJitMemory_Alloc(frame_offset + frame_size, &t->code) < 0) {
        _PyTraceCodegen_Error(c, "no code memory for the trace");
        return -1;
    }
    uint8_t *base = t->code.start;
    memcpy(base, c->code, c->len);
    memset(base + c->len, 0xCC, frame_offset - c->len);
    memcpy(base + frame_offset, frame, frame_size);
    for (int i = 0; i < c->nfixups; i++) {
        _PyTraceFixup *f = &c->fixups[i];
        uintptr_t target = f->label >= 0 ? (uintptr_t)(base + c->labels[f->label]) : f->target;
        if (_PyTraceTarget_Patch(base, f, target) < 0) {
            /* Code memory is placed within reach of libpython's text, where
             * every target of a trace is */
            _PyTraceCodegen_Error(c, "a call does not reach its target");
            return -1;
        }
    }
    if (_PyJitMemory_Seal(&t->code) < 0) {
        _PyTraceCodegen_Error(c, "the trace's code memory cannot be sealed");
        return -1;
    }
    if (!c->kernel) {
        for (int e = 0; e < c->nexits; e++) {
            t->exits[e].stub = base + c->labels[c->exits[e].label];
        }
    }
    t->base.entry = base;
    _PyJitUnwind_Register(&t->unwind, &t->code, frame_offset, t->name);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyJit_PerfMapEnabled(interp)) {
        PyUnstable_WritePerfMapEntry(base, (unsigned int)frame_offset, t->name);
    }
    return 0;
}

_PyCompiledTrace *
_PyTrace_Compile(const _PyTraceIR *ir, PyCodeObject *root, uint32_t anchor)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyTraceManager *mgr = (!ir->kernel && interp != NULL) ? interp->ceval.trace : NULL;
    PyTime_t compile_t0 = 0;
    if (mgr != NULL) {
        (void)PyTime_MonotonicRaw(&compile_t0);
    }
    char msg[256] = "";
#ifndef NDEBUG
    /* Release builds trust the verifier the passes ran (assert builds run it
     * after each, trace_pass.c); the backend's tests call it themselves */
    if (_PyTraceIR_Verify(ir, msg, sizeof(msg)) < 0) {
        PyErr_Format(PyExc_ValueError, "trace does not verify: %s", msg);
        return NULL;
    }
#endif
    if (_PyJitMemory_Init() < 0) {
        PyErr_SetString(PyExc_RuntimeError, "no code memory for traces");
        return NULL;
    }
    char name[512];
    trace_name(name, sizeof(name), ir, root, anchor);
    size_t name_size = strlen(name) + 1;
    uint32_t n = ir->nins;
    uint8_t stress = ir->kernel ? _PyTRACE_OFF : (uint8_t)_PyTrace_RequestedMode();
    _PyTraceCodegen c = {.ir = ir, .kernel = ir->kernel, .stress = stress, .msg = msg,
                         .msg_size = sizeof(msg), .loop = UINT32_MAX,
                         .fused_value = _PyTRACE_NO_REF, .fuse_want = _PyTRACE_NO_REF,
                         .linear_fuse = 1};
    c.loc = _PyTraceZone_Alloc(ir->zone, n * sizeof(_PyTraceLoc));
    c.end = _PyTraceZone_Alloc(ir->zone, n * sizeof(uint32_t));
    c.uses = _PyTraceZone_Alloc(ir->zone, n * sizeof(uint16_t));
    if (c.loc == NULL || c.end == NULL || c.uses == NULL ||
        _PyTraceFacts_Build(&c.facts, ir) < 0) {
        _PyTraceCodegen_Error(&c, "out of memory");
    }
    else {
        c.has_facts = 1;
    }
    if (!c.failed) {
        _PyTraceAlloc_Intervals(&c);
        _PyTraceAlloc_Allocate(&c);
    }
    if (!c.failed) {
        c.out_bytes = outgoing_area(&c);
        uint32_t fixed = (uint32_t)_PyTraceCodegen_SpillDisp(&c, c.nspills);
        c.area_off = _Py_SIZE_ROUND_UP(fixed, 16);
        for (uint32_t k = 0; k < n; k++) {
            const _PyTraceOpInfo *info = &_PyTrace_Ops[ir->ins[k].op];
            if (info->lowering != _PyTRACE_LOWER_CALL) {
                continue;
            }
            /* A row that writes its out slot may keep the slot's address in
             * the area's first word (lower_call) */
            uint32_t need = info->out == _PyTRACE_OUT_SLOT ? 8 : info->area;
#ifdef Py_HONESTY_SCOPES
            if (info->scope & _PyTRACE_SCOPED) {
                need = 8 * (SCOPE_WORD + 2);
            }
#endif
            if (need > c.area_size) {
                c.area_size = need;
            }
        }
        c.area_size = _Py_SIZE_ROUND_UP(c.area_size, 16);
        c.slots_off = c.area_off + c.area_size;
        for (uint32_t k = 0; k < n; k++) {
            if (ir->ins[k].op == _PyTRACE_OP_trace_Slot) {
                c.slots_size += (uint32_t)_Py_SIZE_ROUND_UP(
                    _PyTraceV_trace_Slot_of(ir, k).size, 16);
            }
        }
        c.state_off = c.slots_off + c.slots_size;
        uint32_t fsize = c.state_off + (uint32_t)sizeof(_PyTraceExitState);
        /* The registers the entry's convention preserves, which the
         * prologue saves */
        c.npushes = _Py_popcount32(_PyTraceCodegen_EntryAbi(&c)->preserved[_PyTRACE_GPR] &
                                   _PyTraceTarget_Regs[_PyTRACE_GPR].allocatable);
        uint32_t above = _PyTRACE_TARGET_ENTRY_BYTES + 8 * (uint32_t)c.npushes;
        /* The stack pointer is aligned for a call after the reservation */
        uint32_t align = _PyTraceTarget_CAbi.stack_align;
        fsize = _Py_SIZE_ROUND_UP(above + fsize, align) - above;
        c.frame_size = fsize;
        if (above + fsize > MAX_FRAME) {
            c.frame_too_large = 1;
            _PyTraceCodegen_Error(&c, "the frame is %u bytes, over %d", above + fsize,
                                  MAX_FRAME);
        }
        c.loop_label = _PyTraceCodegen_NewLabel(&c);
    }
    int max_exits = 0;
    size_t exits_bytes = 0;
    if (!c.failed) {
        exits_bytes = exits_size(&c, &max_exits);
    }
    if (c.failed) {
        if (mgr != NULL) {
            PyTime_t compile_t1 = 0;
            if (PyTime_MonotonicRaw(&compile_t1) == 0 && compile_t1 > compile_t0) {
                mgr->compile_ns += (uint64_t)(compile_t1 - compile_t0);
            }
        }
        /* The one refusal the recorder counts apart (_PyTrace_ABORT_FRAME) */
        PyErr_Format(c.frame_too_large ? PyExc_OverflowError : PyExc_ValueError,
                     "trace does not compile: %s", msg);
        return NULL;
    }
    /* One block: the header and its name, its codes' words and inlined
     * codes, the exits, the stress state, then the compact, deduplicated
     * exits' arrays (exits_size()) */
    size_t stress_bytes = _PyTrace_IsStress(stress)
                          ? sizeof(_PyTraceStress) + (size_t)max_exits + 1 : 0;
    size_t size = _Py_SIZE_ROUND_UP(sizeof(_PyCompiledTrace) + name_size, 8);
    /* The words of every code its frames run, the root's first, and the
     * codes it inlines (ir->codes past the root), which it holds */
    uint32_t ncodes = ir->ncodes > 1 ? ir->ncodes : 1;
    size_t words_at = size;
    size += ncodes * sizeof(const _PyIRWord *);
    size_t inlined_at = size;
    size += (ncodes - 1) * sizeof(PyCodeObject *);
    size_t exits_at = size;
    size += (size_t)(max_exits ? max_exits : 1) * sizeof(_PyTraceExitInfo);
    size_t stress_at = size;
    size += _Py_SIZE_ROUND_UP(stress_bytes, 8);
    size_t pool_at = size;
    size += exits_bytes;
    _PyCompiledTrace *t = PyMem_RawCalloc(1, size);
    if (t == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(t->name, name, name_size);
    t->base.free = free_base;
    t->root = root;
    t->anchor = anchor;
    t->kernel = (uint8_t)ir->kernel;
    t->stress = stress;
    t->exits = (_PyTraceExitInfo *)((char *)t + exits_at);
    if (root != NULL) {
        const _PyIRWord **words = (const _PyIRWord **)((char *)t + words_at);
        t->inlined = (PyCodeObject **)((char *)t + inlined_at);
        assert(ir->ncodes == 0 || ir->codes[0] == root);
        _PyCodeExec *exec = _PyCode_GetExec(root);
        words[0] = exec != NULL ? exec->words : NULL;
        t->base.words = words;
        t->base.nwords = 1;
        for (uint32_t i = 1; i < ir->ncodes; i++) {
            PyCodeObject *code = (PyCodeObject *)ir->codes[i];
            exec = _PyCode_GetExec(code);
            words[t->base.nwords++] = exec != NULL ? exec->words : NULL;
            t->inlined[t->ninlined++] = (PyCodeObject *)Py_NewRef(code);
        }
    }
    if (_PyTrace_IsStress(t->stress)) {
        t->stress_state = (void *)((char *)t + stress_at);
        t->stress_state->taken = (uint8_t *)(t->stress_state + 1);
        t->stress_state->seed = 0x9E3779B9u;
        t->stress_state->countdown = 1 + (anchor % 7);
    }
    c.trace = t;
    c.pool = (char *)t + pool_at;
    c.pool_end = (char *)t + size;
    c.max_exits = max_exits;
    if (c.loop != UINT32_MAX && !ir->kernel) {
        t->iterations = _PyTrace_SlotAlloc(_PyInterpreterState_GET());
        if (t->iterations == NULL) {
            _PyTraceCodegen_Error(&c, "no counter slot for the trace");
        }
        else {
            t->iterations->count = 0;
        }
    }
    if (!c.failed) {
        _PyTraceTarget_Prologue(&c);
        for (uint32_t k = 0; k < n && !c.failed; k++) {
            c.at = k;
            _PyTraceAlloc_Enter(&c, k);
            _PyTraceCodegen_Lower(&c, (_PyTraceRef)k);
        }
        c.at = n;
        if (!c.failed && c.loop != UINT32_MAX) {
            _PyTraceCodegen_MovesToPhis(&c, 1);
            _PyTraceTarget_Jump(&c, c.loop_label);
        }
        for (int i = 0; i < c.ncolds && !c.failed; i++) {
            _PyTraceTarget_ColdClose(&c, &c.colds[i]);
        }
        if (!c.failed) {
            emit_exits(&c);
            _PyTraceTarget_Constants(&c);
        }
    }
    if (!c.failed) {
        if (exit_infos(&c) < 0) {
            _PyTraceCodegen_Error(&c, "the exits do not fit the trace's block");
        }
        else {
            t->nexits = (uint32_t)c.nexits;
        }
    }
    if (!c.failed) {
        t->out_bytes = c.out_bytes;
        t->frame_size = c.frame_size;
        place(&c);
    }
    if (mgr != NULL) {
        PyTime_t compile_t1 = 0;
        if (PyTime_MonotonicRaw(&compile_t1) == 0 && compile_t1 > compile_t0) {
            mgr->compile_ns += (uint64_t)(compile_t1 - compile_t0);
        }
    }
    if (c.failed) {
        _PyCompiledTrace_Free(t);
        /* The one refusal the recorder counts apart (_PyTrace_ABORT_FRAME) */
        PyErr_Format(c.frame_too_large ? PyExc_OverflowError : PyExc_ValueError,
                     "trace does not compile: %s", msg);
        return NULL;
    }
    if (ir->callees != NULL) {
        _PyTraceZone_Disown(ir->zone, ir->callees);
        t->callees = ir->callees;
    }
    return t;
}

#endif  /* _PY_JIT_SUPPORTED */
