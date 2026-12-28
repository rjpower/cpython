/*
 * Target-neutral trace compilation driver (_PyTrace_Compile): orchestrates
 * register allocation (alloc.c), stack-frame layout, C call sequencing, exit
 * snapshot metadata interning, and hot/cold executable placement via the
 * target hooks in backends/<arch>/ to produce a _PyCompiledTrace.
 *
 * Frame offsets, deduplicated exit snapshot slices, and hot/cold stream
 * placements must stay consistent with emitted DWARF unwind metadata. Target
 * register files and machine encodings live in backends/<arch>/.
 */

#include "Python.h"
#include "pycore_bitutils.h"         // _Py_popcount32()
#include "pycore_code.h"
#include "pycore_honesty.h"
#include "pycore_jit_memory.h"
#include "pycore_jit_trace.h"
#include "pycore_jit_unwind.h"
#include "pycore_pystate.h"         // _PyInterpreterState_GET()
#include "pycore_value.h"           // PyValue_From*, _PyValue_Word
#define PYJIT_ALLOW_IR_IMPL 1
#include "ir_impl.h"
#include "jit_facts.h"
#include "jit_log.h"
#include "jit_osr.h"
#include "jit_target.h"
#include "jit_annot.h"
#include "jit_method_target.h"
#include "jit_trace_target.h"

#include <math.h>                   // isnan()

#ifdef _PY_JIT_SUPPORTED

#include "generated_jit_machine.c.h"

/* Frame and exit ABI (jit_target.h; pyjit/design/jit.md 6.8, 6.10):
 *
 * Frame.  The trace is entered by a tail call, with the stack as at a
 * function's entry.  The prologue saves the registers the entry's
 * convention preserves (none in caller-clobbered tail-call ABI forms),
 * then reserves the frame that jit_target.h lays out, and the stack
 * pointer stays there until an exit's handler or a kernel's return
 * restores it.  The unwind frame states the saves and the reservation.
 *
 * Exits.  Each guard jumps to a stub that stores its exit number and jumps
 * to the trace's handler, which saves every register in the exit state,
 * calls _PyTrace_Exit() (Python/jit/trace/exit.c) and tail-calls what it
 * returns with the state's outgoing frame, next_instr, and word. */

/* Maximum trace stack frame (saved registers included).  Frames above a
 * 4 KiB page are probed page-by-page in _PyJitTarget_Prologue(). */
#define MAX_FRAME 65536

const _PyJitAbi *
_PyJitCodegen_EntryAbi(const _PyJitCodegen *c)
{
    return c->kernel ? &_PyJitTarget_CAbi : &_PyJitTarget_TailAbi;
}

/* ---- Exits ---- */

int
_PyJitCodegen_NewExit(_PyJitCodegen *c, uint16_t snap)
{
    if (_PyJitAsm_Grow(&c->a, (void **)&c->exits, &c->exits_cap, c->nexits,
                       sizeof(_PyTraceExitSite)) < 0) {
        return 0;
    }
    if (c->nexits >= c->max_exits) {
        _PyJitAsm_Error(&c->a, "more exits than the snapshots of its instructions");
        return 0;
    }
    c->exits[c->nexits] = (_PyTraceExitSite){_PyJitAsm_Label(&c->a), snap, 0, c->at};
    return c->nexits++;
}

int
_PyJitCodegen_ReturnedCont(const _PyJitIR *ir, uint16_t snap)
{
    const _PyJitSnap *s = &ir->snaps[snap];
    return s->kind == _PyJIT_SNAP_CONT && ir->conts[s->cont].start == _PyTRACE_CONT_RETURNED;
}

void
_PyJitCodegen_MovesToPhis(_PyJitCodegen *c, int backedge)
{
    const _PyJitIR *ir = c->ir;
    _PyJitMove moves[64];
    int n = 0;
    for (uint32_t k = c->loop + 1;
         k < ir->nins && ir->ins[k].op == _PyJIT_OP_core_Phi; k++)
    {
        if (n == (int)Py_ARRAY_LENGTH(moves)) {
            _PyTRACE_FAIL(c, "more than 64 phis");
        }
        _PyJitV_core_Phi phi = _PyJitV_core_Phi_of(ir, k);
        _PyJitRef src = backedge ? phi.back : phi.entry;
        moves[n++] = (_PyJitMove){c->loc[k], c->loc[src],
                                    (uint8_t)_PyJitCodegen_Class(ir, (_PyJitRef)k)};
    }
    _PyJitAlloc_ParallelMove(c, moves, n);
}

/* ---- The call sequence ---- */

uint32_t
_PyJitCodegen_CallArea(const _PyTraceCSig *sig, const _PyTraceCallLayout *layout)
{
    /* The stack arguments, then the eightbytes of structs in registers,
     * which are staged there so that no register argument's source is
     * overwritten before it moves */
    uint32_t words = layout->nslots;
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        if (sig->args[p->arg].kind == _PyTRACE_C_AGG) {
            if (p->by_ref) {
                words += p->words;
            }
            else if (p->at.where != _PyJIT_LOC_ARG) {
                words++;
            }
        }
    }
    return (uint32_t)_Py_SIZE_ROUND_UP(8 * words, _PyJitTarget_CAbi.stack_align);
}

/* Argument a into dst, of class cls */
static void
place_arg(_PyJitCodegen *c, _PyJitLoc dst, int cls, const _PyTraceCallArg *a)
{
    switch (a->kind) {
        case _PyTRACE_SRC_VALUE:
            _PyJitTarget_Move(c, dst, a->loc, cls);
            break;
        case _PyTRACE_SRC_IMM:
            _PyJitTarget_LoadImm(c, dst, a->imm);
            break;
        case _PyTRACE_SRC_STACK:
        case _PyTRACE_SRC_STACK_ADDR:
            _PyJitTarget_StackWord(c, dst, (int32_t)a->imm, a->kind == _PyTRACE_SRC_STACK_ADDR);
            break;
    }
}

int
_PyJitCodegen_Call(_PyJitCodegen *c, const void *fn, const _PyTraceCSig *sig,
                     const _PyTraceCallArg *args, const _PyTraceCallArg *result,
                     _PyTraceCallLayout *layout)
{
    if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, sig, layout) < 0) {
        _PyJitAsm_Error(&c->a, "a C signature the convention cannot pass");
        return -1;
    }
    if (layout->result_in_memory && result == NULL) {
        _PyJitAsm_Error(&c->a, "a C result in memory, which the call has no place for");
        return -1;
    }
    uint32_t area = _PyJitCodegen_CallArea(sig, layout);
    if (area > c->out_bytes) {
        _PyJitAsm_Error(&c->a, "a call needs %u bytes of the outgoing area, which has %u",
                        area, c->out_bytes);
        return -1;
    }
    /* The outgoing area first: storing it reads the arguments' sources and
     * writes no register but the target's scratch */
    _PyJitLoc staged[_PyTRACE_MAX_C_PARTS];
    uint32_t next_stage = layout->nslots;
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        const _PyTraceCallArg *a = &args[p->arg];
        if (sig->args[p->arg].kind == _PyTRACE_C_AGG) {
            /* A struct's words, from its address */
            assert(a->kind == _PyTRACE_SRC_VALUE);
            uint32_t slot;
            if (p->by_ref) {
                slot = next_stage;
                next_stage += p->words;
            }
            else if (p->at.where == _PyJIT_LOC_ARG) {
                slot = p->at.spill;
            }
            else {
                slot = next_stage++;
            }
            _PyJitTarget_CopyWords(c, slot, a->loc, p->word, p->words);
            staged[i] = (_PyJitLoc){_PyJIT_LOC_ARG, 0, (uint16_t)slot};
            if (p->by_ref && p->at.where == _PyJIT_LOC_ARG) {
                _PyJitTarget_StackWord(c, p->at, 8 * (int32_t)slot, 1);
            }
        }
        else if (p->at.where == _PyJIT_LOC_ARG) {
            place_arg(c, p->at, p->cls, a);
        }
    }
    /* The register arguments that are values: one parallel move */
    _PyJitMove moves[_PyTRACE_MAX_C_PARTS];
    int n = 0;
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        const _PyTraceCallArg *a = &args[p->arg];
        if (p->at.where != _PyJIT_LOC_ARG && sig->args[p->arg].kind != _PyTRACE_C_AGG &&
            a->kind == _PyTRACE_SRC_VALUE) {
            moves[n++] = (_PyJitMove){p->at, a->loc, p->cls};
        }
    }
    _PyJitAlloc_ParallelMove(c, moves, n);
    /* Then the register arguments that read no register: a memory result's
     * address, immediates, the frame's words, and the staged eightbytes of
     * structs */
    if (layout->result_in_memory) {
        place_arg(c, _PyJitLoc_Reg(_PyJIT_GPR, _PyJitTarget_CAbi.sret_reg),
                  _PyJIT_GPR, result);
    }
    for (int i = 0; i < layout->nparts; i++) {
        const _PyTraceCPart *p = &layout->args[i];
        const _PyTraceCallArg *a = &args[p->arg];
        if (p->at.where == _PyJIT_LOC_ARG) {
            continue;
        }
        if (sig->args[p->arg].kind == _PyTRACE_C_AGG) {
            if (p->by_ref) {
                _PyJitTarget_StackWord(c, p->at, 8 * (int32_t)staged[i].spill, 1);
            }
            else {
                _PyJitTarget_Move(c, p->at, staged[i], p->cls);
            }
        }
        else if (a->kind != _PyTRACE_SRC_VALUE) {
            place_arg(c, p->at, p->cls, a);
        }
    }
    _PyJitTarget_Call(c, fn);
    _PyJitAsm_InvalidateCache(&c->a);
    return c->a.failed ? -1 : 0;
}

static int
cvalue_nargs(int op)
{
    switch (op) {
        case _PyJIT_OP_call_CValue0: return 0;
        case _PyJIT_OP_call_CValue1: return 1;
        case _PyJIT_OP_call_CValue2: return 2;
        case _PyJIT_OP_call_CValue3: return 3;
        case _PyJIT_OP_call_CValue4: return 4;
        default: return -1;
    }
}

/* PyValue (*_PyCFunctionValue)(PyValueBorrow self, const PyValue *args,
 *                              Py_ssize_t nargs, PyObject *kwnames) */
static const _PyTraceCSig CVALUE_SIG = {
    4, 1, {_PyTRACE_CS_INT(8, 0)},
    {_PyTRACE_CS_INT(8, 0), _PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 1), _PyTRACE_CS_PTR},
};

int
_PyJitCodegen_CallCValueArea(int op)
{
    int n = cvalue_nargs(op);
    if (n < 0) {
        return -1;
    }
    return n == 0 ? 0 : (int)_Py_SIZE_ROUND_UP(8u * (uint32_t)n,
                                                _PyJitTarget_CAbi.stack_align);
}

int
_PyJitCodegen_CallCValue(_PyJitCodegen *c, int op, const _PyJitRef *operands,
                         _PyTraceCallLayout *layout)
{
    int n = cvalue_nargs(op);
    assert(n >= 0 && n <= 4);
    if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, &CVALUE_SIG, layout) < 0) {
        _PyJitAsm_Error(&c->a, "a CValue signature the convention cannot pass");
        return -1;
    }
    assert(!layout->result_in_memory && layout->nslots == 0 && layout->nparts == 4);
    uint32_t area = (uint32_t)_PyJitCodegen_CallCValueArea(op);
    if (area > c->out_bytes) {
        _PyJitAsm_Error(&c->a, "CValue call needs %u bytes of outgoing area, have %u",
                        area, c->out_bytes);
        return -1;
    }
    /* Stage positional arguments a0..a{n-1} directly into [sp + 0..8*(n-1)]
     * before placing register arguments; place_arg only uses target scratch
     * registers so operands[0] (meth) and operands[1] (self) remain intact. */
    for (int i = 0; i < n; i++) {
        _PyTraceCallArg a = {_PyTRACE_SRC_VALUE, c->loc[operands[2 + i]], 0};
        place_arg(c, (_PyJitLoc){_PyJIT_LOC_ARG, 0, (uint16_t)i}, _PyJIT_GPR, &a);
    }
    int meth_is_const = c->ir->ins[operands[0]].op == _PyJIT_OP_core_Const;
    _PyJitMove moves[2];
    int nm = 0;
    moves[nm++] = (_PyJitMove){layout->args[0].at, c->loc[operands[1]], _PyJIT_GPR};
    if (!meth_is_const) {
        moves[nm++] = (_PyJitMove){
            _PyJitLoc_Reg(_PyJIT_GPR, _PyJitTarget_CAbi.indirect_call_reg),
            c->loc[operands[0]], _PyJIT_GPR};
    }
    _PyJitAlloc_ParallelMove(c, moves, nm);
    _PyTraceCallArg arg_ptr = n > 0
        ? (_PyTraceCallArg){_PyTRACE_SRC_STACK_ADDR, {0}, 0}
        : (_PyTraceCallArg){_PyTRACE_SRC_IMM, {0}, 0};
    _PyTraceCallArg arg_n = {_PyTRACE_SRC_IMM, {0}, (int64_t)n};
    _PyTraceCallArg arg_kw = {_PyTRACE_SRC_IMM, {0}, 0};
    place_arg(c, layout->args[1].at, _PyJIT_GPR, &arg_ptr);
    place_arg(c, layout->args[2].at, _PyJIT_GPR, &arg_n);
    place_arg(c, layout->args[3].at, _PyJIT_GPR, &arg_kw);
    if (meth_is_const) {
        const void *target =
            (const void *)(uintptr_t)_PyJitV_core_Const_of(c->ir, operands[0]).value;
        _PyJitTarget_CallDirectOrIndirect(c, target);
    }
    else {
        _PyJitTarget_CallIndirect(c);
    }
    _PyJitAsm_InvalidateCache(&c->a);
    return c->a.failed ? -1 : 0;
}

/* void _PyTrace_DropCall(uint64_t r0, uint64_t r1, const uint64_t *area,
 *                        uint32_t op, uint32_t owned) */
static const _PyTraceCSig DROP_CALL_SIG = {
    5, 0, {{0}},
    {_PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_PTR, _PyTRACE_CS_INT(4, 0),
     _PyTRACE_CS_INT(4, 0)}};

/* The address of the result area, as an argument */
static _PyTraceCallArg
area_arg(_PyJitCodegen *c)
{
    return (_PyTraceCallArg){_PyTRACE_SRC_STACK_ADDR, {0}, (int64_t)c->area_off};
}

/* A call of a row's C function under its own signature: its operands, one
 * per argument (a struct by value from its slot), then the out parameter,
 * the result area's address where it is not the op's out slot (the
 * slot is the last operand); the tests of the case it follows; then its
 * payload, the part that case names */
static void
lower_call(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
    /* Every row alike: its operands in order, whatever their names */
    const _PyJitRef *operands = _PyJitIR_Operands(c->ir, ins);
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    const _PyTraceCSig *sig = &info->csig;
    int to_area = info->out == _PyTRACE_OUT_AREA;
    if (sig->nargs != ins->nargs + to_area || info->outcomes == NULL) {
        _PyTRACE_FAIL(c, "%%%u: %s's operands are not its C function's arguments", k,
                      info->name);
    }
    _PyTraceCallArg args[_PyTRACE_MAX_C_ARGS];
    for (int i = 0; i < ins->nargs; i++) {
        int cls = _PyJitCodegen_Class(c->ir, operands[i]);
        uint8_t kind = sig->args[i].kind;
        if (cls != (kind == _PyTRACE_C_F64 ? _PyJIT_FPR : _PyJIT_GPR)) {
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
        e = _PyJitCodegen_NewExit(c, ins->snap);
        if (c->a.failed) {
            return;
        }
        _PyJitTarget_StressCheck(c, e);
    }
    /* The out slot's address is the slot operand, whose register the call
     * may clobber where the operand dies at it: such an address is kept in
     * the result area's first word, which a row that writes its slot does
     * not otherwise use */
    _PyJitLoc slot = {_PyJIT_LOC_NONE, 0, 0};
    if (info->out == _PyTRACE_OUT_SLOT) {
        slot = c->loc[operands[ins->nargs - 1]];
        if (slot.where == _PyJIT_LOC_GPR &&
            !(_PyJitTarget_CAbi.preserved[_PyJIT_GPR] & (1u << slot.reg))) {
            assert(info->area == 0);
            _PyJitLoc kept = _PyJitCodegen_AreaLoc(c, 0);
            _PyJitTarget_Move(c, kept, slot, _PyJIT_GPR);
            slot = kept;
        }
    }
    _PyJitCodegen_EmitHonestyEnter(c, info);
    _PyTraceCallLayout layout;
    if (_PyJitCodegen_CallCValueArea(ins->op) >= 0) {
        if (_PyJitCodegen_CallCValue(c, ins->op, operands, &layout) < 0) {
            return;
        }
    }
    else {
        _PyTraceCallArg result = area_arg(c);
        if (_PyJitCodegen_Call(c, info->call, sig, args, &result, &layout) < 0) {
            return;
        }
    }
    _PyJitCodegen_EmitHonestyLeave(c, info);
    /* Where each part the call left is */
    _PyJitLoc parts[_PyTRACE_NPARTS];
    for (int p = 0; p < _PyTRACE_NPARTS; p++) {
        parts[p] = (_PyJitLoc){_PyJIT_LOC_NONE, 0, 0};
    }
    for (int r = 0; r < 2 && r < layout.nresult && !layout.result_in_memory; r++) {
        parts[_PyTRACE_PART_R0 + r] = layout.result[r].at;
    }
    for (uint32_t w = 0; w < 3 && 8 * w < info->area; w++) {
        parts[_PyTRACE_PART_M0 + w] = _PyJitCodegen_AreaLoc(c, (int)w);
    }
    parts[_PyTRACE_PART_SLOT] = slot;
    int64_t ncase = info->ncases > 1 ? _PyJitIR_Case(ins) : 0;
    const _PyTraceCOutcome *o = &info->outcomes[ncase];
    if (e >= 0) {
        int exit = c->exits[e].label;
        /* Another case's payload may be an owner, which the exit drops; a
         * continuation exit decodes the case and payload from the parts
         * itself */
        uint32_t others = info->owned & ~(1u << ncase);
        if (_PyJitCodegen_ReturnedCont(c->ir, ins->snap)) {
            others = 0;
            c->exits[e].call_op = ins->op;
            memcpy(c->exits[e].parts, parts, sizeof(parts));
        }
        if (others == 0) {
            for (int t = 0; t < o->ntests; t++) {
                _PyJitTarget_Test(c, &o->tests[t], parts[o->tests[t].part], (int)ncase, 0,
                                    exit);
            }
        }
        else {
            /* The tests but the last go to the drop when they fail, the
             * last over it when it holds */
            JitLabel hit = _PyJitAsm_NewLabel(&c->a);
            JitLabel miss = _PyJitAsm_NewLabel(&c->a);
            for (int t = 0; t < o->ntests; t++) {
                int last = t == o->ntests - 1;
                _PyJitTarget_Test(c, &o->tests[t], parts[o->tests[t].part], (int)ncase,
                                    last, (last ? hit : miss).id);
            }
            _PyJitAsm_BindLabel(&c->a, miss);
            _PyJitLoc r0 = parts[_PyTRACE_PART_R0], r1 = parts[_PyTRACE_PART_R1];
            _PyTraceCallArg drop[5] = {
                {_PyTRACE_SRC_IMM, {0}, 0},
                {_PyTRACE_SRC_IMM, {0}, 0},
                area_arg(c),
                {_PyTRACE_SRC_IMM, {0}, (int64_t)ins->op},
                {_PyTRACE_SRC_IMM, {0}, (int64_t)others},
            };
            if (r0.where == _PyJIT_LOC_GPR) {
                drop[0] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, r0, 0};
            }
            if (r1.where == _PyJIT_LOC_GPR) {
                drop[1] = (_PyTraceCallArg){_PyTRACE_SRC_VALUE, r1, 0};
            }
            _PyTraceCallLayout drop_layout;
            if (_PyJitCodegen_Call(c, (const void *)_PyTrace_DropCall, &DROP_CALL_SIG,
                                     drop, NULL, &drop_layout) < 0) {
                return;
            }
            _PyJitTarget_Jump(c, exit);
            _PyJitAsm_BindLabel(&c->a, hit);
        }
    }
    if (!_PyJitCodegen_HasResult(ins)) {
        return;
    }
    if (o->payload == _PyTRACE_PART_NONE || parts[o->payload].where == _PyJIT_LOC_NONE) {
        _PyTRACE_FAIL(c, "%%%u: case %d of %s has no payload part", k, (int)ncase, info->name);
    }
    _PyJitTarget_MovePart(c, c->cur[k], parts[o->payload], _PyJitCodegen_Class(c->ir, k),
                            o->width, o->is_signed);
    _PyJitCodegen_Define(c, k);
}

/* The registers a MACHINE op's lowering wrote are its result's, the
 * target's scratch registers and what its row declares
 * (externs-and-call-backend.md 4.1) */
static inline void
check_writes(_PyJitCodegen *c, _PyJitRef k, const _PyJitIns *ins)
{
#ifndef NDEBUG
    const _PyJitMachineRow *con = &_PyJit_Machine[ins->op];
    if (con->flags & _PyJIT_CON_LEAVES) {
        return;
    }
    uint32_t allowed[_PyJIT_NCLASSES];
    for (int cls = 0; cls < _PyJIT_NCLASSES; cls++) {
        allowed[cls] = _PyJitTarget_Regs[cls].scratch |
                       _PyJitTarget_Rows[ins->op].clobbers[cls];
        if (con->flags & _PyJIT_CON_CALL) {
            allowed[cls] |= ~_PyJitTarget_CAbi.preserved[cls];
        }
    }
    _PyJitLoc l = c->cur[k];
    if (_PyJitCodegen_HasResult(ins) &&
        (l.where == _PyJIT_LOC_GPR || l.where == _PyJIT_LOC_FPR)) {
        allowed[_PyJitCodegen_Class(c->ir, k)] |= 1u << l.reg;
    }
    if (con->flags & _PyJIT_CON_PHIS) {
        for (uint32_t p = k + 1; p < c->ir->nins && c->ir->ins[p].op == _PyJIT_OP_core_Phi;
             p++) {
            _PyJitLoc pl = c->loc[p];
            if (pl.where == _PyJIT_LOC_GPR || pl.where == _PyJIT_LOC_FPR) {
                allowed[_PyJitCodegen_Class(c->ir, (_PyJitRef)p)] |= 1u << pl.reg;
            }
        }
        allowed[_PyJIT_GPR] |= c->loop_const_mask;
    }
    for (int cls = 0; cls < _PyJIT_NCLASSES; cls++) {
        uint32_t extra = c->a.written[cls] & ~allowed[cls];
        if (extra) {
            _PyTRACE_FAIL(c, "%%%u: %s writes %s register %d, which its row does not declare",
                          k, _PyJit_Ops[ins->op].name, cls == _PyJIT_FPR ? "FPR" : "GPR",
                          __builtin_ctz(extra));
        }
    }
#else
    (void)c;
    (void)k;
    (void)ins;
#endif
}

static inline int
verify_before_compile(const _PyJitIR *ir, char *msg, size_t size)
{
#ifndef NDEBUG
    /* Release builds trust the verifier the passes ran (assert builds run it
     * after each pass in trace/passes/pass.c); backend tests call it directly */
    if (_PyJitIR_Verify(ir, msg, size) < 0) {
        PyErr_Format(PyExc_ValueError, "trace does not verify: %s", msg);
        return -1;
    }
#else
    (void)ir;
    (void)msg;
    (void)size;
#endif
    return 0;
}

int
_PyJitCodegen_SlotZeroMask(const _PyJitIR *ir, _PyJitRef slot_ref,
                           int64_t size, uint64_t *needs_zero_out)
{
    if (size <= 0) {
        *needs_zero_out = 0;
        return 1;
    }
    if (size > 512) {
        return 0;
    }
    uint8_t written[512];
    memset(written, 0, (size_t)size);
    for (uint32_t j = (uint32_t)slot_ref + 1; j < ir->nins; j++) {
        const _PyJitIns *ins = &ir->ins[j];
        uint16_t op = ins->op;
        if (op == _PyJIT_OP_trace_Loop ||
            (_PyJit_Machine[op].flags & _PyJIT_CON_LEAVES) != 0 ||
            ins->snap != _PyJIT_NO_SNAP ||
            _PyJit_Ops[op].lowering == _PyJIT_LOWER_CALL)
        {
            break;
        }
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)j, &ma)) {
            if (ma.base == slot_ref && ma.index == _PyJIT_NO_REF &&
                ma.value != slot_ref &&
                (ma.role == _PyJIT_MEM_INIT || ma.role == _PyJIT_MEM_STORE) &&
                !_PyJitCodegen_HasResult(ins) &&
                (ma.kind == _PyJIT_MEMKIND_RAW ||
                 _PyJit_Fields[ma.field].shape != _PyJIT_SHAPE_POINTED))
            {
                if (ma.offset >= 0 && ma.width > 0 &&
                    ma.offset + ma.width <= size)
                {
                    memset(written + ma.offset, 1, (size_t)ma.width);
                }
                continue;
            }
            if (ma.base == slot_ref || ma.index == slot_ref ||
                ma.value == slot_ref)
            {
                break;
            }
            continue;
        }
        const _PyJitRef *args = _PyJitIR_Operands(ir, ins);
        int uses_slot = 0;
        for (int a = 0; a < ins->nargs; a++) {
            if (args[a] == slot_ref) {
                uses_slot = 1;
                break;
            }
        }
        if (uses_slot) {
            break;
        }
    }
    uint64_t mask = 0;
    for (int64_t w = 0; w * 8 < size; w++) {
        int64_t end = (w * 8 + 8 < size) ? (w * 8 + 8) : size;
        for (int64_t b = w * 8; b < end; b++) {
            if (!written[b]) {
                mask |= (uint64_t)1 << (uint32_t)w;
                break;
            }
        }
    }
    *needs_zero_out = mask;
    return 1;
}

void
_PyJitCodegen_Lower(_PyJitCodegen *c, _PyJitRef k)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->lowering == _PyJIT_LOWER_CALL) {
        _PyJitInlineCallKind kind =
            (_PyJitInlineCallKind)_PyJit_OpInlineCall[ins->op];
        if (kind != _PyJIT_INLINE_CALL_NONE &&
            _PyJitTarget_TryLowerCall(c, k, ins, kind)) {
            return;
        }
        lower_call(c, k, ins);
        return;
    }
    if (info->lowering != _PyJIT_LOWER_MACHINE) {
        _PyTRACE_FAIL(c, "%%%u: %s is not lowered", k, info->name);
    }
    _PyJitAsm_ClearWritten(&c->a);
    _PyJitTarget_Lower(c, k);
    check_writes(c, k, ins);
}

/* The outgoing area: the largest that a called row's layout needs.  The
 * backend's own calls take no stack arguments. */
static uint32_t
outgoing_area(_PyJitCodegen *c)
{
    const _PyJitIR *ir = c->ir;
    uint32_t area = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (info->lowering != _PyJIT_LOWER_CALL || _PyJit_OpInlineNoCall[op]) {
            continue;
        }
        _PyTraceCallLayout layout;
        if (_PyJitAbi_Classify(&_PyJitTarget_CAbi, &info->csig, &layout) < 0) {
            _PyJitAsm_Error(&c->a, "%%%u: %s has a C signature the convention cannot pass",
                            k, info->name);
            return 0;
        }
        uint32_t need = _PyJitCodegen_CallArea(&info->csig, &layout);
        int cv_need = _PyJitCodegen_CallCValueArea(ir->ins[k].op);
        if (cv_need > 0 && (uint32_t)cv_need > need) {
            need = (uint32_t)cv_need;
        }
        area = need > area ? need : area;
    }
    return area;
}

/* The exits' stubs, then the handler they go to */
static void
emit_exits(_PyJitCodegen *c)
{
    JitLabel handler = _PyJitAsm_NewLabel(&c->a);
    for (int e = 0; e < c->nexits; e++) {
        _PyJitAsm_BindLabel(&c->a, jit_label_from_raw(c->exits[e].label));
        _PyJitTarget_ExitStub(c, e, handler);
    }
    _PyJitAsm_BindLabel(&c->a, handler);
    _PyJitTarget_ExitHandler(c);
}

/* ---- The compiled trace ---- */

/* The next n items of size bytes in the trace's block, zeroed, or NULL if
 * the block is full (it holds what trace_block_size() counted) */
static void *
take(_PyJitCodegen *c, size_t n, size_t size, size_t align)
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
 * in trace/exit.c): what a side trace from the exit knows of the home at its
 * start.  A double's word is an inline float where it is not NaN; a NaN is
 * boxed as a heap float object (or immortal fallback on OOM), so a double
 * that may be NaN gives no kind.  An immortal kind includes NULL. */
static uint8_t
written_kind(const _PyJitCodegen *c, _PyJitRef v, uint32_t at)
{
    switch (c->ir->ins[v].rep) {
        case _PyJIT_REP_SCALED:
            return _PyJIT_KIND_INT;
        case _PyJIT_REP_F64:
            return (c->has_facts &&
                    _PyJitFacts_Has(c->facts, v, _PyJIT_FACT_BIT(_PyJIT_FACT_NOT_NAN), at))
                   ? _PyJIT_KIND_FLOAT : _PyJIT_KIND_ANY;
        case _PyJIT_REP_SIZE:
            return _PyJIT_KIND_INDEX;
        case _PyJIT_REP_BOOL:
            return _PyJIT_KIND_OBJECT;
        case _PyJIT_REP_WORD: {
            uint8_t kind = c->has_facts ? (uint8_t)_PyJitFacts_Kind(c->facts, v, at)
                                        : _PyJIT_KIND_ANY;
            return kind == _PyJIT_KIND_IMMORTAL ? _PyJIT_KIND_ANY : kind;
        }
    }
    return _PyJIT_KIND_ANY;
}

/* Whether lowering instruction k can emit an exit site */
static int
emits_exit(const _PyJitCodegen *c, uint32_t k)
{
    const _PyJitIns *ins = &c->ir->ins[k];
    if (ins->snap == _PyJIT_NO_SNAP || ins->op == _PyJIT_OP_trace_Flush) {
        return 0;
    }
    if (ins->op == _PyJIT_OP_own_Close) {
        _PyJitRef v = _PyJitV_own_Close_of(c->ir, k).value;
        int is_uncounted = c->has_facts ? _PyJitFacts_Uncounted(c->facts, v, k)
                                        : (c->ir->ins[v].rep != _PyJIT_REP_WORD);
        if (is_uncounted) {
            return 0;
        }
    }
    const _PyJitOpInfo *info = &_PyJit_Ops[ins->op];
    if (info->lowering == _PyJIT_LOWER_CALL && info->ncases <= 1) {
        return 0;
    }
    return 1;
}

static uint32_t
count_dirty_homes(const _PyJitIR *ir, const _PyJitSnap *s)
{
    uint32_t nh = 0;
    for (uint32_t h = 0; h < s->nhomes; h++) {
        if (ir->homes[s->homes + h].restore != _PyJIT_RESTORE_KEEP) {
            nh++;
        }
    }
    return nh;
}

/* Fill dst[0..s->nframes-1] with zeroed padding so memcmp is exact */
static void
fill_exit_frames(const _PyJitCodegen *c, const _PyJitSnap *s, _PyTraceExitFrame *dst)
{
    const _PyJitIR *ir = c->ir;
    memset(dst, 0, (size_t)s->nframes * sizeof(_PyTraceExitFrame));
    /* The root's pointer is the trace's frame, which the exit has; a
     * virtual frame has none, and the exit builds it from its logical
     * frame */
    for (uint32_t i = 1; i < s->nframes; i++) {
        const _PyJitSnapFrame *f = &ir->frames[s->frames + i];
        const _PyTraceLFrame *lf = &ir->lframes[f->lframe];
        if (f->frame != _PyJIT_NO_REF) {
            dst[i].frame = c->loc[f->frame];
            dst[i].call_word = lf->call_word;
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
fill_exit_homes(const _PyJitCodegen *c, const _PyJitSnap *s, uint32_t at,
                _PyTraceExitHome *dst)
{
    const _PyJitIR *ir = c->ir;
    uint32_t nh = count_dirty_homes(ir, s);
    if (nh == 0) {
        return 0;
    }
    memset(dst, 0, (size_t)nh * sizeof(_PyTraceExitHome));
    uint32_t out = 0;
    for (uint32_t h = 0; h < s->nhomes; h++) {
        const _PyJitHome *home = &ir->homes[s->homes + h];
        if (home->restore == _PyJIT_RESTORE_KEEP) {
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
fill_exit_releases(const _PyJitCodegen *c, const _PyJitSnap *s, _PyJitLoc *dst)
{
    static_assert(sizeof(_PyJitLoc) == 4, "_PyJitLoc must have no padding");
    const _PyJitIR *ir = c->ir;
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
slice_set_add(_PyJitCodegen *c, exit_slice_set *set, const void *data, size_t bytes,
              uint64_t hash)
{
    if (_PyJitAsm_Grow(&c->a, (void **)&set->items, &set->cap, set->n,
                       sizeof(exit_slice)) < 0) {
        return -1;
    }
    set->items[set->n++] = (exit_slice){data, bytes, hash};
    return 0;
}

/* Record a deduplicated slice during exits_size(): returns 1 if the slice is
 * new (and the caller should account for its pool bytes), 0 if already seen,
 * or -1 on zone/vector OOM. */
static int
size_exit_slice(_PyJitCodegen *c, exit_slice_set *set, const void *src,
                size_t bytes)
{
    uint64_t hash = slice_hash(src, bytes);
    if (slice_set_find(set, src, bytes, hash) != NULL) {
        return 0;
    }
    void *copy = _PyJitZone_Alloc(c->ir->zone, bytes);
    if (copy == NULL) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return -1;
    }
    memcpy(copy, src, bytes);
    if (slice_set_add(c, set, copy, bytes, hash) < 0) {
        return -1;
    }
    return 1;
}

/* Intern an alignment-preserving slice into the trace's exit pool: returns
 * the existing slice pointer if identical bytes were already interned in set,
 * otherwise allocates from the pool via take(), copies src, and inserts it. */
static void *
intern_exit_slice(_PyJitCodegen *c, exit_slice_set *set, const void *src,
                  size_t count, size_t elem_size, size_t align)
{
    size_t bytes = count * elem_size;
    uint64_t hash = slice_hash(src, bytes);
    const void *existing = slice_set_find(set, src, bytes, hash);
    if (existing != NULL) {
        return (void *)existing;
    }
    void *dst = take(c, count, elem_size, align);
    if (dst == NULL) {
        return NULL;
    }
    memcpy(dst, src, bytes);
    if (slice_set_add(c, set, dst, bytes, hash) < 0) {
        return NULL;
    }
    return dst;
}
#define INTERN_SLICE(c, set, src, count, T) \
    ((T *)intern_exit_slice((c), (set), (src), (count), sizeof(T), _Alignof(T)))

typedef struct {
    uint32_t word;
    uint32_t nframes;
    uint8_t used;
} steady_exit_key;

static inline uint32_t
steady_exit_hash(uint32_t word, uint32_t nframes)
{
    uint64_t k = ((uint64_t)word << 32) | (uint64_t)nframes;
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)k;
}

static inline int
is_eligible_steady_exit(const _PyTraceExitInfo *x)
{
    return !x->peeled &&
           x->kind != _PyJIT_SNAP_RAISE &&
           x->kind != _PyJIT_SNAP_COMPLETE &&
           x->kind != _PyJIT_SNAP_CONT;
}

/* Mark each peeled exit whose (word, nframes) also appears on an eligible
 * steady-state loop exit (excluding raise, complete, and continuation
 * snapshots). Trace policy uses peeled_dup as a profitability heuristic so
 * peeled duplicates do not skew anchor/side-exit admission ratios (not a test
 * of full snapshot equivalence). Runs in O(P + S) expected time via a
 * zone-backed open-addressed set of steady-state keys. */
static int
classify_peeled_exit_dups(_PyJitCodegen *c, _PyTraceExitInfo *exits)
{
    uint32_t n_steady = 0;
    uint32_t n_peeled = 0;
    for (int i = 0; i < c->nexits; i++) {
        if (exits[i].peeled) {
            n_peeled++;
        }
        else if (is_eligible_steady_exit(&exits[i])) {
            n_steady++;
        }
    }
    if (n_peeled == 0 || n_steady == 0) {
        return 0;
    }
    uint32_t cap = 16;
    while (cap < n_steady * 2) {
        cap *= 2;
    }
    steady_exit_key *tab = _PyJitZone_Alloc(
        c->ir->zone, (size_t)cap * sizeof(steady_exit_key));
    if (tab == NULL) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return -1;
    }
    uint32_t mask = cap - 1;
    for (int i = 0; i < c->nexits; i++) {
        if (!is_eligible_steady_exit(&exits[i])) {
            continue;
        }
        uint32_t word = exits[i].word;
        uint32_t nframes = exits[i].nframes;
        uint32_t slot = steady_exit_hash(word, nframes) & mask;
        while (tab[slot].used) {
            if (tab[slot].word == word && tab[slot].nframes == nframes) {
                break;
            }
            slot = (slot + 1) & mask;
        }
        if (!tab[slot].used) {
            tab[slot] = (steady_exit_key){word, nframes, 1};
        }
    }
    for (int i = 0; i < c->nexits; i++) {
        if (!exits[i].peeled) {
            continue;
        }
        uint32_t word = exits[i].word;
        uint32_t nframes = exits[i].nframes;
        uint32_t slot = steady_exit_hash(word, nframes) & mask;
        while (tab[slot].used) {
            if (tab[slot].word == word && tab[slot].nframes == nframes) {
                exits[i].peeled_dup = 1;
                break;
            }
            slot = (slot + 1) & mask;
        }
    }
    return 0;
}

static int
alloc_exit_scratch(_PyJitCodegen *c, _PyTraceExitFrame **fbuf, _PyTraceExitHome **hbuf,
                   _PyJitLoc **rbuf)
{
    const _PyJitIR *ir = c->ir;
    uint32_t max_frames = 0, max_homes = 0, max_releases = 0;
    for (uint32_t i = 0; i < ir->nsnaps; i++) {
        const _PyJitSnap *s = &ir->snaps[i];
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
    *fbuf = max_frames ? _PyJitZone_Alloc(ir->zone, (size_t)max_frames * sizeof(_PyTraceExitFrame))
                       : NULL;
    *hbuf = max_homes ? _PyJitZone_Alloc(ir->zone, (size_t)max_homes * sizeof(_PyTraceExitHome))
                      : NULL;
    *rbuf = max_releases ? _PyJitZone_Alloc(ir->zone, (size_t)max_releases * sizeof(_PyJitLoc))
                         : NULL;
    if ((max_frames && *fbuf == NULL) || (max_homes && *hbuf == NULL) ||
        (max_releases && *rbuf == NULL)) {
        _PyJitAsm_Error(&c->a, "out of memory");
        return -1;
    }
    return 0;
}

/* What the exits of c need in the trace's pool, in bytes, after filtering
 * _PyJIT_RESTORE_KEEP homes and deduplicating identical frames, homes and
 * releases slices across exits.  Called after register allocation so all
 * locations and c->nconsts are known. */
static size_t
exits_size(_PyJitCodegen *c, int *max_exits)
{
    const _PyJitIR *ir = c->ir;
    size_t bytes = 0;
    int n = 0;
    _PyTraceExitFrame *fbuf = NULL;
    _PyTraceExitHome *hbuf = NULL;
    _PyJitLoc *rbuf = NULL;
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
        const _PyJitSnap *s = &ir->snaps[ir->ins[k].snap];
        n++;
        if (s->nframes != 0) {
            fill_exit_frames(c, s, fbuf);
            int added = size_exit_slice(c, &frame_set, fbuf,
                                        (size_t)s->nframes * sizeof(_PyTraceExitFrame));
            if (added < 0) {
                *max_exits = 0;
                return 0;
            }
            if (added > 0) {
                NEED(s->nframes, _PyTraceExitFrame);
            }
        }
        uint32_t nh = fill_exit_homes(c, s, k, hbuf);
        if (nh != 0) {
            int added = size_exit_slice(c, &home_set, hbuf,
                                        (size_t)nh * sizeof(_PyTraceExitHome));
            if (added < 0) {
                *max_exits = 0;
                return 0;
            }
            if (added > 0) {
                NEED(nh, _PyTraceExitHome);
            }
        }
        if (s->nreleases != 0) {
            fill_exit_releases(c, s, rbuf);
            int added = size_exit_slice(c, &rel_set, rbuf,
                                        (size_t)s->nreleases * sizeof(_PyJitLoc));
            if (added < 0) {
                *max_exits = 0;
                return 0;
            }
            if (added > 0) {
                NEED(s->nreleases, _PyJitLoc);
            }
        }
        if (s->kind == _PyJIT_SNAP_CONT) {
            NEED(1, _PyTraceExitCont);
            uint32_t nv = ir->conts[s->cont].nvalues;
            if (nv != 0) {
                NEED(nv, _PyJitLoc);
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
exit_cont(_PyJitCodegen *c, const _PyTraceExitSite *site, const _PyJitSnap *s,
          _PyTraceExitInfo *x)
{
    if (s->kind != _PyJIT_SNAP_CONT) {
        return 0;
    }
    const _PyJitIR *ir = c->ir;
    const _PyTraceCont *cont = &ir->conts[s->cont];
    _PyTraceExitCont *xc = TAKE(c, 1, _PyTraceExitCont);
    if (xc == NULL) {
        return -1;
    }
    x->cont = xc;
    *xc = (_PyTraceExitCont){cont->handler, cont->block, cont->op, cont->start, cont->ncase};
    if (cont->payload != _PyJIT_NO_REF) {
        xc->payload = c->loc[cont->payload];
    }
    if (cont->out != _PyJIT_NO_REF) {
        xc->out = c->loc[cont->out];
    }
    if (cont->start == _PyTRACE_CONT_RETURNED) {
        /* The parts the call left: registers, which the exit handler saved,
         * and words of the frame */
        xc->call_op = site->call_op;
        memcpy(xc->parts, site->parts, sizeof(xc->parts));
        if (xc->out.where != _PyJIT_LOC_NONE) {
            xc->parts[_PyTRACE_PART_SLOT] = xc->out;
        }
    }
    if (cont->nvalues != 0) {
        xc->values = TAKE(c, cont->nvalues, _PyJitLoc);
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
exit_infos(_PyJitCodegen *c, uint32_t peel_inv_end)
{
    const _PyJitIR *ir = c->ir;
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
    _PyJitLoc *rbuf = NULL;
    if (alloc_exit_scratch(c, &fbuf, &hbuf, &rbuf) < 0) {
        return -1;
    }
    uint32_t first_enum_step = UINT32_MAX;
    if (c->trace->enum_sync_slot >= 0) {
        for (uint32_t k = 0; k < ir->nins; k++) {
            if (ir->ins[k].op == _PyJIT_OP_obj_StoreField &&
                ir->ins[k].field == _PyJIT_FIELD_Enumerate_index)
            {
                first_enum_step = k;
                break;
            }
        }
    }
    exit_slice_set frame_set = {0}, home_set = {0}, rel_set = {0};
    for (int e = 0; e < c->nexits; e++) {
        const _PyJitSnap *s = &ir->snaps[c->exits[e].snap];
        _PyTraceExitInfo *x = &exits[e];
        x->kind = s->kind;
        x->npre_releases = s->npre_releases;
        x->word = s->word;
        x->raise_entry = s->raise_entry;
        x->nreleases = s->nreleases;
        assert(x->npre_releases <= x->nreleases);
        x->end = c->exits[e].end;
        x->peeled = (c->loop != UINT32_MAX && c->exits[e].at < c->loop) ? 1 : 0;
        x->peel_incomplete = (x->peeled && c->exits[e].at < peel_inv_end) ? 1 : 0;
        x->sync_enum = (first_enum_step != UINT32_MAX &&
                        c->exits[e].at > first_enum_step) ? 1 : 0;
        x->nframes = s->nframes;
        if (s->nframes != 0) {
            fill_exit_frames(c, s, fbuf);
            x->frames = INTERN_SLICE(c, &frame_set, fbuf, s->nframes,
                                     _PyTraceExitFrame);
            if (x->frames == NULL) {
                return -1;
            }
        }
        uint32_t nh = fill_exit_homes(c, s, c->exits[e].at, hbuf);
        x->nhomes = nh;
        if (nh != 0) {
            x->homes = INTERN_SLICE(c, &home_set, hbuf, nh, _PyTraceExitHome);
            if (x->homes == NULL) {
                return -1;
            }
        }
        if (s->nreleases != 0) {
            fill_exit_releases(c, s, rbuf);
            x->releases = INTERN_SLICE(c, &rel_set, rbuf, s->nreleases,
                                       _PyJitLoc);
            if (x->releases == NULL) {
                return -1;
            }
        }
        if (exit_cont(c, &c->exits[e], s, x) < 0) {
            return -1;
        }
    }
    if (c->loop != UINT32_MAX && classify_peeled_exit_dups(c, exits) < 0) {
        return -1;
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
    if (trace->code.start != NULL || trace->cold_code.start != NULL) {
        /* The unwinder reads the frame to forget it: deregister first */
        _PyJitUnwind_Deregister(&trace->unwind);
        _PyJitMemory_Free(&trace->code);
        _PyJitMemory_Free(&trace->cold_code);
    }
    if (trace->iterations != NULL) {
        _PyTrace_SlotFree(_PyInterpreterState_GET(), trace->iterations);
    }
    for (uint32_t i = 0; i < trace->ninlined; i++) {
        Py_DECREF(trace->inlined[i]);
    }
    _PyJitAnnot_Free(trace->annot);
    _PyTraceOwned_Free(trace->callees);
    PyMem_RawFree(trace);
}

PyObject *
_PyTrace_UnitAnnotations(const _PyCompiledTrace *trace)
{
    if (trace == NULL || trace->annot == NULL) {
        Py_RETURN_NONE;
    }
    return _PyJitAnnot_ToPyDict(trace->annot,
                                (uintptr_t)trace->code.start,
                                (uintptr_t)trace->cold_code.start);
}

static void
free_base(_PyTrace *base)
{
    _PyCompiledTrace_Free((_PyCompiledTrace *)base);
}

/* The trace's name for gdb and the perf map */
static void
trace_name(char *name, size_t size, const _PyJitIR *ir, PyCodeObject *root, uint32_t anchor)
{
    if (root == NULL) {
        PyOS_snprintf(name, size, "py::trace:kernel");
        return;
    }
    int has_loop = 0, has_link = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        uint16_t op = ir->ins[k].op;
        if (op == _PyJIT_OP_trace_Loop) {
            has_loop = 1;
            break;
        }
        if (op == _PyJIT_OP_trace_Link) {
            has_link = 1;
        }
    }
    const char *prefix = has_loop ? "py::trace:root"
                         : has_link ? "py::trace:side"
                         : "py::trace";
    _PyJitLog_FormatCodeSymbol(name, size, prefix, root, 1, anchor);
}

/* ---- Secondary loop-reentry entry point for peeled roots ---- */

#define REENTRY_MAX_PHIS 64

typedef struct {
    int eligible;
    int nphis;
    uint16_t phi_slots[REENTRY_MAX_PHIS];
    uint8_t phi_rep[REENTRY_MAX_PHIS];
    uint8_t phi_own[REENTRY_MAX_PHIS];
    uint64_t phi_facts[REENTRY_MAX_PHIS];
    uint8_t *need;          // need[0..loop-1]: invariant slice to recompute
    uint64_t peel_deps[_PyJIT_FIELD_WORDS];
    uint64_t peel_slot_reads;
    uint32_t peel_inv_end;
} reentry_plan;

static void
set_field_bit(uint64_t mask[_PyJIT_FIELD_WORDS], uint32_t field)
{
    uint32_t w = field / 64;
    if (w < _PyJIT_FIELD_WORDS) {
        mask[w] |= (uint64_t)1 << (field % 64);
    }
}

static void
side_writes_record_mem(const _PyJitIR *ir, uint32_t k, const _PyJitMemAccess *ma,
                       uint64_t *wmask, uint64_t *swrites)
{
    const _PyJitIns *ins = &ir->ins[k];
    if (ma->kind == _PyJIT_MEMKIND_FIELD) {
        /* Fresh-allocation initialization (obj.InitField / frame.InitHdr)
         * on an unescaped allocation created in this side trace cannot
         * alias any pre-existing peeled dependency from the root loop. */
        if (ma->role == _PyJIT_MEM_INIT && _PyJitIR_IsFreshRoot(ir, ma->base)) {
            return;
        }
        set_field_bit(wmask, ma->field);
        if (!_PyJitOp_IsFrameSlotWrite(ins->op)) {
            return;
        }
        if (ma->index == _PyJIT_NO_REF && ins->imm >= 0 && ins->imm < 64) {
            *swrites |= (uint64_t)1 << (uint32_t)ins->imm;
        }
        else {
            *swrites = ~(uint64_t)0;
        }
        return;
    }
    /* Raw mem.Store*: match _PyTraceWrites_Add / ir/analysis.c alias
     * classification so side-trace reentry checks never miss raw stores. */
    _PyJitRef root = _PyJitIR_ObjectRoot(ir, ma->base);
    if (root < ir->nins && ir->ins[root].op == _PyJIT_OP_core_Slot) {
        return;
    }
    if (_PyJitIR_ClassifyRawAccess(ir, ma, k) == _PyJIT_RAWMEM_DATA_BUF) {
        set_field_bit(wmask, _PyJIT_FIELD_ByteArray_start);
        set_field_bit(wmask, _PyJIT_FIELD_MemoryView_buf);
        return;
    }
    int may_be_frame = _PyJitIR_RawStoreMayTouchFrameSlots(ir, ins);
    for (uint16_t f = 0; f < _PyJIT_FIELD_COUNT; f++) {
        if (_PyJitField_IsImmutable(f) ||
            (f == _PyJIT_FIELD_Frame_slots && !may_be_frame))
        {
            continue;
        }
        set_field_bit(wmask, f);
    }
    if (may_be_frame) {
        *swrites = ~(uint64_t)0;
    }
}

static void
compute_side_writes(const _PyJitIR *ir, _PyCompiledTrace *t)
{
    uint64_t wmask[_PyJIT_FIELD_WORDS] = {0};
    uint64_t swrites = 0;
    for (uint32_t k = 0; k < ir->nins; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        uint16_t op = ins->op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        _PyJitMemAccess ma;
        if (_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma) && ma.role >= _PyJIT_MEM_STORE) {
            side_writes_record_mem(ir, k, &ma, wmask, &swrites);
        }
        else {
            for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
                wmask[w] |= info->writes[w];
            }
        }
        if (op != _PyJIT_OP_trace_PollGuard &&
            op != _PyJIT_OP_own_DrainFence &&
            ((info->effects & _PyJIT_EFFECT_runs_python) ||
             _PyJitOp_MayRunPython(info))) {
            for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
                wmask[w] = ~(uint64_t)0;
            }
            swrites = ~(uint64_t)0;
        }
        if ((op == _PyJIT_OP_trace_Link || op == _PyJIT_OP_trace_Flush) &&
            ins->snap != _PyJIT_NO_SNAP) {
            const _PyJitSnap *s = &ir->snaps[ins->snap];
            if (op == _PyJIT_OP_trace_Link && s->nframes != 1) {
                swrites = ~(uint64_t)0;
            }
            else {
                for (uint32_t h = 0; h < s->nhomes; h++) {
                    const _PyJitHome *hm = &ir->homes[s->homes + h];
                    if (hm->frame != 0 || hm->restore == _PyJIT_RESTORE_KEEP) {
                        continue;
                    }
                    if (hm->slot < 64) {
                        swrites |= (uint64_t)1 << hm->slot;
                    }
                    else {
                        swrites = ~(uint64_t)0;
                    }
                }
            }
        }
    }
    for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
        t->base.writes_mask[w] = wmask[w];
    }
    t->base.slot_writes = swrites;
}

static int
plan_has_phi_slot(const reentry_plan *plan, uint16_t slot)
{
    for (int i = 0; i < plan->nphis; i++) {
        if (plan->phi_slots[i] == slot) {
            return 1;
        }
    }
    return 0;
}

static int
phi_facts_supported(uint8_t rep, uint8_t own, uint64_t facts)
{
    if (rep == _PyJIT_REP_SCALED || rep == _PyJIT_REP_F64 || rep == _PyJIT_REP_SIZE) {
        return 1;
    }
    if (rep != _PyJIT_REP_WORD) {
        return 0;
    }
    if (own != _PyJIT_OWN_OWNED && own != _PyJIT_OWN_UNCOUNTED) {
        return 0;
    }
    const uint64_t allowed =
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_NUMBER) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_IMMORTAL) |
        _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED);
    return (facts & ~allowed) == 0;
}

static int
collect_reentry_peel_deps(const _PyJitIR *ir, uint32_t loop,
                          reentry_plan *plan, uint8_t *variant)
{
    uint32_t peel_inv_end = 0;
    for (uint32_t k = 0; k < loop; k++) {
        const _PyJitIns *ins = &ir->ins[k];
        uint16_t op = ins->op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        int is_var = 0;
        if (op == _PyJIT_OP_frame_LoadSlot) {
            _PyJitV_frame_LoadSlot lf = _PyJitV_frame_LoadSlot_in(ir, ins);
            if (lf.index == _PyJIT_NO_REF && lf.slot >= 0 && lf.slot < 0xFFFF &&
                ir->ins[lf.frame].op == _PyJIT_OP_core_Frame &&
                plan_has_phi_slot(plan, (uint16_t)lf.slot)) {
                is_var = 1;
            }
        }
        else if (op == _PyJIT_OP_obj_LoadField) {
            if (ins->field == _PyJIT_FIELD_RangeIter_start ||
                ins->field == _PyJIT_FIELD_RangeIter_len) {
                is_var = 1;
            }
        }
        else if ((info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_allocates |
                                  _PyJIT_EFFECT_raises | _PyJIT_EFFECT_releases)) != 0 ||
                 op == _PyJIT_OP_trace_Flush || op == _PyJIT_OP_trace_PollGuard ||
                 op == _PyJIT_OP_own_DrainFence) {
            is_var = 1;
        }
        if (!is_var) {
            const _PyJitRef *operands = _PyJitIR_Operands(ir, ins);
            for (int i = 0; i < ins->nargs; i++) {
                if (operands[i] < loop && variant[operands[i]]) {
                    is_var = 1;
                    break;
                }
            }
        }
        variant[k] = (uint8_t)is_var;
        if (is_var) {
            continue;
        }
        if (ins->snap != _PyJIT_NO_SNAP || (info->aspects & _PyJIT_ASPECT_GUARD)) {
            peel_inv_end = k + 1;
        }
        if (op == _PyJIT_OP_frame_LoadSlot) {
            _PyJitV_frame_LoadSlot lf = _PyJitV_frame_LoadSlot_in(ir, ins);
            if (lf.index != _PyJIT_NO_REF || lf.slot < 0 || lf.slot >= 64 ||
                ir->ins[lf.frame].op != _PyJIT_OP_core_Frame) {
                return 0;
            }
            plan->peel_slot_reads |= (uint64_t)1 << (uint32_t)lf.slot;
        }
        else if (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op)) {
            set_field_bit(plan->peel_deps, ins->field);
        }
        else if (info->effects & _PyJIT_EFFECT_reads) {
            if (op == _PyJIT_OP_obj_ExactRangeIter || op == _PyJIT_OP_call_CalleeBound) {
                set_field_bit(plan->peel_deps, _PyJIT_FIELD_Object_type);
            }
            else {
                for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
                    plan->peel_deps[w] = ~(uint64_t)0;
                }
            }
        }
    }
    plan->peel_inv_end = peel_inv_end;
    return 1;
}

static void
build_reentry_plan(_PyJitCodegen *c, uint32_t anchor, reentry_plan *plan)
{
    memset(plan, 0, sizeof(*plan));
    const _PyJitIR *ir = c->ir;
    if (!ir->peeled || c->loop == UINT32_MAX || c->kernel || !c->has_facts) {
        return;
    }
    uint32_t loop = c->loop;
    uint32_t n = ir->nins;

    /* Count consecutive trace.Phi instructions immediately following trace.Loop. */
    int nphis = 0;
    for (uint32_t k = loop + 1; k < n && ir->ins[k].op == _PyJIT_OP_core_Phi; k++) {
        if (nphis >= REENTRY_MAX_PHIS) {
            return;
        }
        nphis++;
    }
    uint32_t body_start = loop + 1 + (uint32_t)nphis;

    /* Locate the loop header's initial BEFORE snapshot to map every phi to its
     * exact root-frame slot and verify non-phi dirty homes. */
    const _PyJitSnap *hdr_snap = NULL;
    for (uint32_t k = body_start; k < n; k++) {
        if (ir->ins[k].snap != _PyJIT_NO_SNAP) {
            const _PyJitSnap *s = &ir->snaps[ir->ins[k].snap];
            if (s->kind == _PyJIT_SNAP_BEFORE && s->word == anchor && s->nframes == 1) {
                hdr_snap = s;
            }
            break;
        }
    }
    if (hdr_snap == NULL) {
        return;
    }
    for (int i = 0; i < nphis; i++) {
        uint32_t p = loop + 1 + (uint32_t)i;
        int found = -1;
        uint8_t found_restore = 0;
        for (uint32_t h = 0; h < hdr_snap->nhomes; h++) {
            const _PyJitHome *hm = &ir->homes[hdr_snap->homes + h];
            if (hm->frame == 0 && hm->value == (_PyJitRef)p) {
                if (found >= 0) {
                    return;
                }
                found = (int)hm->slot;
                found_restore = hm->restore;
            }
        }
        if (found < 0 || found >= 0xFFFF) {
            return;
        }
        uint8_t rep = ir->ins[p].rep;
        uint8_t own = ir->ins[p].own;
        if (own == _PyJIT_OWN_OWNED && found_restore != _PyJIT_RESTORE_STORE) {
            return;
        }
        uint64_t facts = (uint64_t)_PyJitFacts_MaskAt(c->facts, (_PyJitRef)p, p + 1);
        if (!phi_facts_supported(rep, own, facts)) {
            return;
        }
        plan->phi_slots[i] = (uint16_t)found;
        plan->phi_rep[i] = rep;
        plan->phi_own[i] = own;
        plan->phi_facts[i] = facts;
    }
    plan->nphis = nphis;
    int nlocalsplus = -1;
    if (ir->ncodes > 0 && ir->codes[0] != NULL) {
        nlocalsplus = ((PyCodeObject *)ir->codes[0])->co_nlocalsplus;
    }
    for (uint32_t h = 0; h < hdr_snap->nhomes; h++) {
        const _PyJitHome *hm = &ir->homes[hdr_snap->homes + h];
        if (hm->frame != 0 || hm->restore == _PyJIT_RESTORE_KEEP) {
            continue;
        }
        if (hm->value > loop && hm->value < body_start) {
            continue;
        }
        /* A dead temp cleared to NULL (Const #0 with RESTORE_STORE) is
         * already NULL at the header; any other non-phi dirty home must not
         * be written by a side trace that re-enters at the loop header. */
        if (hm->restore == _PyJIT_RESTORE_STORE &&
            nlocalsplus >= 0 && (int)hm->slot >= nlocalsplus &&
            ir->ins[hm->value].op == _PyJIT_OP_core_Const &&
            ir->ins[hm->value].rep == _PyJIT_REP_WORD &&
            _PyJitV_core_Const_of(ir, hm->value).value == 0) {
            continue;
        }
        if (hm->slot >= 64) {
            return;
        }
        plan->peel_slot_reads |= (uint64_t)1 << hm->slot;
    }

    uint8_t *need = _PyJitZone_Alloc(ir->zone, loop);
    uint8_t *variant = _PyJitZone_Alloc(ir->zone, loop);
    if (need == NULL || variant == NULL) {
        return;
    }

    /* Seed need[] unconditionally for trace.Thread / trace.Frame so pinned
     * thread/frame locations are always initialized before steady-state
     * reentry, plus every non-constant value defined before trace.Loop that
     * is used inside the steady-state loop body (operands, keepers, snapshots,
     * and phi back-edge values). */
    for (uint32_t k = 0; k < loop; k++) {
        if ((_PyJit_Ops[ir->ins[k].op].aspects & _PyJIT_ASPECT_PINNED) != 0) {
            need[k] = 1;
        }
    }
    for (int i = 0; i < nphis; i++) {
        _PyJitV_core_Phi phi = _PyJitV_core_Phi_of(ir, loop + 1 + (uint32_t)i);
        if (phi.back < loop && ir->ins[phi.back].op != _PyJIT_OP_core_Const) {
            need[phi.back] = 1;
        }
    }
    for (uint32_t k = body_start; k < n; k++) {
        _PyTraceUses it;
        _PyTraceUse u;
        _PyTraceUses_Ins(&it, ir, k, _PyTRACE_USES_ALL);
        while (_PyTraceUses_Next(&it, &u)) {
            _PyJitRef v = u.value;
            if (v < loop && ir->ins[v].op != _PyJIT_OP_core_Const) {
                need[v] = 1;
            }
        }
    }

    /* Backward dependency closure of need[] inside [0..loop-1].  Every needed
     * op must be a side-effect-free machine op (pure or read-only LoadField). */
    for (uint32_t k = loop; k-- > 0;) {
        if (!need[k]) {
            continue;
        }
        const _PyJitIns *ins = &ir->ins[k];
        uint16_t op = ins->op;
        const _PyJitOpInfo *info = &_PyJit_Ops[op];
        if (info->lowering != _PyJIT_LOWER_MACHINE ||
            ins->snap != _PyJIT_NO_SNAP ||
            (info->effects & (_PyJIT_EFFECT_writes | _PyJIT_EFFECT_allocates |
                             _PyJIT_EFFECT_raises | _PyJIT_EFFECT_releases)) != 0 ||
            op == _PyJIT_OP_own_Dup || op == _PyJIT_OP_own_Close ||
            op == _PyJIT_OP_trace_Flush || op == _PyJIT_OP_core_Slot ||
            op == _PyJIT_OP_core_Guard || op == _PyJIT_OP_trace_PollGuard ||
            op == _PyJIT_OP_own_DrainFence ||
            op == _PyJIT_OP_trace_Exit || op == _PyJIT_OP_trace_Link) {
            return;
        }
        if (c->loc[k].where == _PyJIT_LOC_NONE) {
            return;
        }
        if (op == _PyJIT_OP_frame_LoadSlot) {
            _PyJitV_frame_LoadSlot lf = _PyJitV_frame_LoadSlot_in(ir, ins);
            if (lf.index != _PyJIT_NO_REF ||
                lf.slot < 0 || lf.slot >= 64 ||
                ir->ins[lf.frame].op != _PyJIT_OP_core_Frame ||
                plan_has_phi_slot(plan, (uint16_t)lf.slot)) {
                return;
            }
            plan->peel_slot_reads |= (uint64_t)1 << (uint32_t)lf.slot;
        }
        else if (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op)) {
            set_field_bit(plan->peel_deps, ins->field);
        }
        else if (info->effects & _PyJIT_EFFECT_reads) {
            /* Only allow non-LoadField reads whose domain is known immutable. */
            if (op == _PyJIT_OP_obj_ExactRangeIter || op == _PyJIT_OP_call_CalleeBound) {
                set_field_bit(plan->peel_deps, _PyJIT_FIELD_Object_type);
            }
            else {
                return;
            }
        }
        const _PyJitRef *operands = _PyJitIR_Operands(ir, ins);
        for (int i = 0; i < ins->nargs; i++) {
            _PyJitRef u = operands[i];
            if (u < loop && ir->ins[u].op != _PyJIT_OP_core_Const) {
                need[u] = 1;
            }
        }
    }

    if (!collect_reentry_peel_deps(ir, loop, plan, variant)) {
        return;
    }
    plan->need = need;
    plan->eligible = 1;
}

static void
emit_loop_reentry(_PyJitCodegen *c, const reentry_plan *plan,
                  JitLabel after_prologue_label, JitLabel *reentry_label_out)
{
    assert(plan->eligible);
    JitLabel label = _PyJitAsm_NewLabel(&c->a);
    _PyJitAsm_BindLabel(&c->a, label);
    _PyTraceTarget_ReentryPrologue(c);
    _PyJitAsm_InvalidateCache(&c->a);
    _PyJitCodegen_ClearScratchCache(c);

    /* Recompute live-across-loop invariant values directly into their c->loc[]. */
    memcpy(c->cur, c->loc, c->ir->nins * sizeof(_PyJitLoc));
    c->linear_fuse = 0;
    c->fused_value = _PyJIT_NO_REF;
    c->fuse_want = _PyJIT_NO_REF;
    for (uint32_t k = 0; k < c->loop && !c->a.failed; k++) {
        if (!plan->need[k]) {
            continue;
        }
        assert(c->loc[k].where != _PyJIT_LOC_NONE);
        c->at = k;
        _PyJitCodegen_Lower(c, (_PyJitRef)k);
    }

    /* Reload and type-guard every trace.Phi from frame->slots into c->loc[phi].
     * On any guard mismatch, fall back to the peeled prefix right after the
     * shared prologue (identical stack frame, zero side effects). */
    for (int i = 0; i < plan->nphis && !c->a.failed; i++) {
        uint32_t p = c->loop + 1 + (uint32_t)i;
        _PyTraceTarget_LoadReentryPhi(c, plan->phi_slots[i], c->loc[p],
                                      plan->phi_rep[i], plan->phi_own[i],
                                      plan->phi_facts[i], after_prologue_label);
    }
    if (!c->a.failed) {
        _PyJitCodegen_EmitLoopConsts(c);
        _PyJitTarget_Jump(c, c->loop_label.id);
        *reentry_label_out = label;
    }
}

/* Place the hot and cold code into separate pools, resolve jumps, and
 * register heap .eh_frame unwind metadata */
static int
place(_PyJitCodegen *c, JitLabel reentry_label)
{
    _PyCompiledTrace *t = c->trace;
    _PyJitPlaceOpts opts = {
        .pool = _PyJIT_MEM_HOT,
        .with_unwind = 1,
    };
    if (_PyJitAsm_PlaceSplit(&c->a, &opts, &t->code, &t->cold_code,
                             &t->unwind) < 0) {
        return -1;
    }
    uint8_t *base = t->code.start;
    if (!c->kernel) {
        for (int e = 0; e < c->nexits; e++) {
            t->exits[e].stub = _PyJitAsm_LabelAddr(
                &c->a, jit_label_from_raw(c->exits[e].label),
                t->code.start, t->cold_code.start);
        }
    }
    t->code_len = c->a.len;
    t->base.entry = base;
    if (jit_label_is_valid(reentry_label)) {
        t->base.loop_reentry = _PyJitAsm_LabelAddr(
            &c->a, reentry_label, t->code.start, t->cold_code.start);
    }
    _PyJitUnwind_Register(&t->unwind, &t->code, &t->cold_code, t->name);
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyJit_PerfMapEnabled(interp)) {
        if (t->code.start != NULL && t->code.size > 0) {
            PyUnstable_WritePerfMapEntry(t->code.start,
                                         (unsigned int)t->code.size, t->name);
        }
        if (t->cold_code.start != NULL && t->cold_code.size > 0) {
            char cold_name[520];
            PyOS_snprintf(cold_name, sizeof(cold_name), "%s.cold", t->name);
            PyUnstable_WritePerfMapEntry(t->cold_code.start,
                                         (unsigned int)t->cold_code.size,
                                         cold_name);
        }
    }
    return 0;
}

static void
init_trace_pinned_regs(_PyJitCodegen *c)
{
    if (c->kernel) {
        return;
    }
    int pin_tstate = _PyJitTarget_PinnedThreadReg();
    int pin_frame = _PyJitTarget_PinnedFrameReg();
    if (pin_tstate >= 0 && pin_frame >= 0) {
        c->pinned_thread = (uint8_t)(pin_tstate + 1);
        c->pinned_frame = (uint8_t)(pin_frame + 1);
        c->reserved_gprs = (1u << pin_tstate) | (1u << pin_frame);
    }
}

static void
emit_trace_body_and_cold(_PyJitCodegen *c, const _PyJitIR *ir,
                         const reentry_plan *rplan, JitAnnotBuilder *annot,
                         JitLabel *out_reentry_label)
{
    uint32_t n = ir->nins;
    uint32_t pro_off0 = annot != NULL ? _PyJitAsm_SectionLen(&c->a) : 0;
    _PyJitTarget_Prologue(c);
    if (annot != NULL) {
        _PyJitAnnot_PushSpan(annot, -1, pro_off0, _PyJitAsm_SectionLen(&c->a),
                             JIT_LOC_NONE, UINT16_MAX, -1,
                             (uint8_t)JIT_SPAN_PROLOGUE);
    }
    JitLabel after_prologue = _PyJitAsm_NewLabel(&c->a);
    if (rplan->eligible) {
        _PyJitAsm_BindLabel(&c->a, after_prologue);
    }
    for (uint32_t k = 0; k < n && !c->a.failed; k++) {
        uint32_t off0 = annot != NULL ? _PyJitAsm_SectionLen(&c->a) : 0;
        c->at = k;
        _PyJitAlloc_Enter(c, k);
        _PyJitCodegen_Lower(c, (_PyJitRef)k);
        if (annot != NULL) {
            uint32_t off1 = _PyJitAsm_SectionLen(&c->a);
            if (off1 > off0) {
                int16_t slot = -1;
                uint8_t role = _PyJitAnnot_ClassifyIns(ir, k, &slot);
                JitLocId loc = ir->locs != NULL ? ir->locs[k] : JIT_LOC_NONE;
                _PyJitAnnot_PushSpan(annot, (int32_t)k, off0, off1,
                                     loc, ir->ins[k].op, slot, role);
            }
        }
    }
    c->at = n;
    if (!c->a.failed && c->loop != UINT32_MAX) {
        uint32_t edge_off0 = annot != NULL ? _PyJitAsm_SectionLen(&c->a) : 0;
        _PyJitCodegen_MovesToPhis(c, 1);
        _PyJitTarget_Jump(c, c->loop_label.id);
        if (annot != NULL) {
            JitLocId edge_loc = (ir->locs != NULL && n > 0)
                ? ir->locs[n - 1] : JIT_LOC_NONE;
            _PyJitAnnot_PushSpan(annot, -1, edge_off0, _PyJitAsm_SectionLen(&c->a),
                                 edge_loc, UINT16_MAX, -1,
                                 (uint8_t)JIT_SPAN_LOOP_EDGE);
        }
        if (rplan->eligible) {
            uint32_t re_off0 = annot != NULL ? _PyJitAsm_SectionLen(&c->a) : 0;
            emit_loop_reentry(c, rplan, after_prologue, out_reentry_label);
            if (annot != NULL) {
                _PyJitAnnot_PushSpan(annot, -1, re_off0, _PyJitAsm_SectionLen(&c->a),
                                     JIT_LOC_NONE, UINT16_MAX, -1,
                                     (uint8_t)JIT_SPAN_PROLOGUE);
            }
        }
    }
    _PyJitAsm_BeginCold(&c->a);
    if (annot != NULL) {
        _PyJitAnnot_BeginCold(annot, c->a.hot_len);
    }
    _PyJitTarget_BeginCold(c);
    for (int i = 0; i < c->ncolds && !c->a.failed; i++) {
        uint32_t cold_off0 = annot != NULL ? _PyJitAsm_SectionLen(&c->a) : 0;
        _PyJitTarget_ColdClose(c, &c->colds[i]);
        if (annot != NULL) {
            _PyJitAnnot_PushSpan(annot, -1, cold_off0, _PyJitAsm_SectionLen(&c->a),
                                 JIT_LOC_NONE, _PyJIT_OP_own_Close, -1,
                                 (uint8_t)JIT_SPAN_COLD_CLOSE);
        }
    }
    if (!c->a.failed) {
        uint32_t ex_off0 = annot != NULL ? _PyJitAsm_SectionLen(&c->a) : 0;
        emit_exits(c);
        if (annot != NULL) {
            _PyJitAnnot_PushSpan(annot, -1, ex_off0, _PyJitAsm_SectionLen(&c->a),
                                 JIT_LOC_NONE, UINT16_MAX, -1,
                                 (uint8_t)JIT_SPAN_EXIT_STUB);
        }
        _PyJitTarget_Constants(c);
    }
}

_PyCompiledTrace *
_PyTrace_Compile(const _PyJitIR *ir, PyCodeObject *root, uint32_t anchor)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    int track_time = (!ir->kernel && interp != NULL && interp->ceval.trace != NULL);
    PyTime_t compile_t0 = 0;
    if (track_time) {
        (void)PyTime_MonotonicRaw(&compile_t0);
    }
    char msg[256] = "";
    if (verify_before_compile(ir, msg, sizeof(msg)) < 0) {
        return NULL;
    }
    if (_PyJitMemory_Init() < 0) {
        PyErr_SetString(PyExc_RuntimeError, "no code memory for traces");
        return NULL;
    }
    char name[512];
    trace_name(name, sizeof(name), ir, root, anchor);
    size_t name_size = strlen(name) + 1;
    uint32_t n = ir->nins;
    uint8_t stress = (ir->kernel || interp == NULL)
                     ? _PyTRACE_OFF : (uint8_t)interp->ceval.jit_config.trace_mode;
    _PyJitCodegen c = {
        .a = {.zone = ir->zone, .msg = msg, .msg_size = sizeof(msg)},
        .ir = ir, .kernel = ir->kernel, .stress = stress,
        .owned_mask_label = -1,
        .loop = UINT32_MAX,
        .loop_label = JIT_LABEL_NONE,
        .fused_value = _PyJIT_NO_REF, .fuse_want = _PyJIT_NO_REF,
        .linear_fuse = 1,
    };
    init_trace_pinned_regs(&c);
    c.loc = _PyJitZone_Alloc(ir->zone, n * sizeof(_PyJitLoc));
    c.end = _PyJitZone_Alloc(ir->zone, n * sizeof(uint32_t));
    c.uses = _PyJitZone_Alloc(ir->zone, n * sizeof(uint16_t));
    c.facts = NULL;
    if (c.loc == NULL || c.end == NULL || c.uses == NULL ||
        (c.facts = _PyJitFacts_BuildNew(ir)) == NULL) {
        _PyJitAsm_Error(&c.a, "out of memory");
    }
    else {
        c.has_facts = 1;
    }
    if (!c.a.failed) {
        _PyJitAlloc_Intervals(&c);
        _PyJitAlloc_Allocate(&c);
    }
    if (!c.a.failed) {
        c.out_bytes = outgoing_area(&c);
        uint32_t fixed = (uint32_t)_PyJitCodegen_SpillDisp(&c, c.nspills);
        c.area_off = _Py_SIZE_ROUND_UP(fixed, 16);
        for (uint32_t k = 0; k < n; k++) {
            const _PyJitOpInfo *info = &_PyJit_Ops[ir->ins[k].op];
            if (info->lowering != _PyJIT_LOWER_CALL) {
                continue;
            }
            /* A row that writes its out slot may keep the slot's address in
             * the area's first word (lower_call) */
            uint32_t need = info->out == _PyTRACE_OUT_SLOT ? 8 : info->area;
            uint32_t honesty_need = _PyJitCodegen_HonestyAreaBytes(info);
            if (honesty_need > need) {
                need = honesty_need;
            }
            if (need > c.area_size) {
                c.area_size = need;
            }
        }
        c.area_size = _Py_SIZE_ROUND_UP(c.area_size, 16);
        c.slots_off = c.area_off + c.area_size;
        for (uint32_t k = 0; k < n; k++) {
            if (ir->ins[k].op == _PyJIT_OP_core_Slot) {
                c.slots_size += (uint32_t)_Py_SIZE_ROUND_UP(
                    _PyJitV_core_Slot_of(ir, k).size, 16);
            }
        }
        c.state_off = c.slots_off + c.slots_size;
        uint32_t fsize = c.state_off + (uint32_t)sizeof(_PyTraceExitState);
        /* The registers the entry's convention preserves, which the
         * prologue saves */
        c.npushes = _Py_popcount32(_PyJitTarget_SavedRegs(_PyJitCodegen_EntryAbi(&c)));
        uint32_t above = _PyJIT_TARGET_ENTRY_BYTES + 8 * (uint32_t)c.npushes;
        /* The stack pointer is aligned for a call after the reservation */
        uint32_t align = _PyJitTarget_CAbi.stack_align;
        fsize = _Py_SIZE_ROUND_UP(above + fsize, align) - above;
        c.frame_size = fsize;
        if (above + fsize > MAX_FRAME) {
            c.frame_too_large = 1;
            _PyJitAsm_Error(&c.a, "the frame is %u bytes, over %d", above + fsize,
                            MAX_FRAME);
        }
        c.loop_label = _PyJitAsm_NewLabel(&c.a);
    }
    int max_exits = 0;
    size_t exits_bytes = 0;
    if (!c.a.failed) {
        exits_bytes = exits_size(&c, &max_exits);
    }
    if (c.a.failed) {
        if (track_time) {
            PyTime_t compile_t1 = 0;
            if (PyTime_MonotonicRaw(&compile_t1) == 0 && compile_t1 > compile_t0) {
                _PyTrace_AccountCompileNs(interp, (uint64_t)(compile_t1 - compile_t0));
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
    t->enum_sync_slot = (int16_t)_PyJitIR_EnumSyncSlot(ir);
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
            _PyJitAsm_Error(&c.a, "no counter slot for the trace");
        }
        else {
            t->iterations->count = 0;
        }
    }
    reentry_plan rplan = {0};
    JitLabel reentry_label = JIT_LABEL_NONE;
    if (!c.a.failed) {
        if (c.loop != UINT32_MAX) {
            build_reentry_plan(&c, anchor, &rplan);
            if (rplan.eligible) {
                for (int w = 0; w < _PyJIT_FIELD_WORDS; w++) {
                    t->base.peel_deps[w] = rplan.peel_deps[w];
                }
                t->base.peel_slot_reads = rplan.peel_slot_reads;
            }
        }
        else if (!ir->kernel) {
            compute_side_writes(ir, t);
        }
    }
    JitAnnotBuilder annot_storage;
    JitAnnotBuilder *annot = NULL;
    if (!c.a.failed && !ir->kernel && _PyJitAnnot_Enabled()) {
        _PyJitAnnot_Init(&annot_storage);
        annot = &annot_storage;
    }
    if (!c.a.failed) {
        emit_trace_body_and_cold(&c, ir, &rplan, annot, &reentry_label);
    }
    if (!c.a.failed) {
        uint32_t peel_inv_end = rplan.eligible ? rplan.peel_inv_end : UINT32_MAX;
        if (exit_infos(&c, peel_inv_end) < 0) {
            _PyJitAsm_Error(&c.a, "the exits do not fit the trace's block");
        }
        else {
            t->nexits = (uint32_t)c.nexits;
        }
    }
    if (!c.a.failed) {
        t->out_bytes = c.out_bytes;
        t->frame_size = c.frame_size;
        t->nspills = c.nspills;
        place(&c, reentry_label);
    }
    if (track_time) {
        PyTime_t compile_t1 = 0;
        if (PyTime_MonotonicRaw(&compile_t1) == 0 && compile_t1 > compile_t0) {
            _PyTrace_AccountCompileNs(interp, (uint64_t)(compile_t1 - compile_t0));
        }
    }
    if (c.a.failed) {
        _PyJitAnnot_Abort(annot);
        _PyCompiledTrace_Free(t);
        /* The one refusal the recorder counts apart (_PyTrace_ABORT_FRAME) */
        PyErr_Format(c.frame_too_large ? PyExc_OverflowError : PyExc_ValueError,
                     "trace does not compile: %s", msg);
        return NULL;
    }
    if (annot != NULL) {
        t->annot = _PyJitAnnot_Finish(annot, ir->loctab,
                                      c.a.hot_len, c.a.len - c.a.hot_len,
                                      (uint8_t)JIT_ANNOT_TIER_TRACE);
    }
    if (ir->callees != NULL) {
        _PyJitZone_Disown(ir->zone, ir->callees);
        t->callees = ir->callees;
    }
    return t;
}

/* ---- Shared target utilities & lowering planners ---- */

uint8_t
_PyJitTarget_DwarfReg(uint8_t cls, uint8_t reg)
{
    assert(cls < _PyJIT_NCLASSES);
    assert(reg < _PyJitTarget_Regs[cls].nregs);
    return _PyJitTarget_Regs[cls].dwarf[reg];
}

uint32_t
_PyJitCodegen_CallerSavedBytes(void)
{
    const _PyJitRegFile *regs = _PyJitTarget_Regs;
    const uint32_t *preserved = _PyJitTarget_CAbi.preserved;
    uint32_t ngpr = (uint32_t)_Py_popcount32(
        regs[_PyJIT_GPR].allocatable & ~preserved[_PyJIT_GPR]);
    uint32_t nfpr = (uint32_t)_Py_popcount32(
        regs[_PyJIT_FPR].allocatable & ~preserved[_PyJIT_FPR]);
    return 8u * (ngpr + nfpr);
}

int
_PyJitCodegen_PushColdEntry(_PyJitCodegen *c, const _PyJitColdClose *entry)
{
    if (_PyJitAsm_Grow(&c->a, (void **)&c->colds, &c->colds_cap, c->ncolds,
                       sizeof(_PyJitColdClose)) < 0)
    {
        return -1;
    }
    c->colds[c->ncolds++] = *entry;
    return 0;
}

void
_PyJitCodegen_PushColdCall1(_PyJitCodegen *c, int cold, int done, int arg_reg,
                            const void *fn, int fail_label)
{
    _PyJitColdClose entry = {
        .label = cold,
        .back = done,
        .reg = (uint8_t)arg_reg,
        .kind = _PyJIT_COLD_CALL1,
        .exit = fail_label,
        .close_mode = JIT_CLOSE_DRAINING,
        .typed_hint = 0,
        .ip_word = -1,
        .fn = fn,
    };
    (void)_PyJitCodegen_PushColdEntry(c, &entry);
}

int
_PyJitCodegen_CaseExit(_PyJitCodegen *c, _PyJitRef k, int64_t ncase)
{
    if (ncase != 0) {
        _PyJitAsm_Error(&c->a, "%%%u: %s follows a cold case", k,
                        _PyJit_Ops[c->ir->ins[k].op].name);
        return -1;
    }
    int e = _PyJitCodegen_NewExit(c, c->ir->ins[k].snap);
    if (c->a.failed) {
        return -1;
    }
    _PyJitTarget_StressCheck(c, e);
    return c->exits[e].label;
}

/* ---- Zero-run coalescing & frame.Allocate slot-zeroing planner ---- */

int
_PyJitCodegen_PlanBitmaskRuns(uint64_t mask, int nslots,
                              _PyJitZeroRun *runs, int max_runs)
{
    int nruns = 0;
    int s = 0;
    while (s < nslots && s < 64) {
        if ((mask & (1ULL << (unsigned)s)) == 0) {
            s++;
            continue;
        }
        int start = s;
        while (s < nslots && s < 64 && (mask & (1ULL << (unsigned)s)) != 0) {
            s++;
        }
        if (nruns < max_runs) {
            runs[nruns++] = (_PyJitZeroRun){
                .start_slot = (uint32_t)start,
                .count = (uint32_t)(s - start),
            };
        }
    }
    return nruns;
}

static int
mj_frame_alloc_written_prefix(const _PyJitIR *ir, _PyJitRef alloc_ref, int nslots)
{
    uint64_t written = 0;
    const int64_t slots_off = (int64_t)offsetof(_PyInterpreterFrame, slots);
    for (uint32_t j = alloc_ref + 1; j < ir->nins; j++) {
        const _PyJitIns *ji = &ir->ins[j];
        const _PyJitOpInfo *info = &_PyJit_Ops[ji->op];
        if (ji->snap != _PyJIT_NO_SNAP ||
            info->lowering == _PyJIT_LOWER_CALL ||
            ji->op == _PyJIT_OP_own_Close ||
            (info->effects & (_PyJIT_EFFECT_runs_python |
                              _PyJIT_EFFECT_switches_frame |
                              _PyJIT_EFFECT_allocates |
                              _PyJIT_EFFECT_polls)) != 0)
        {
            break;
        }
        if (ji->op == _PyJIT_OP_thread_Write &&
            ji->field == _PyJIT_FIELD_Thread_current_frame) {
            break;
        }
        const _PyJitRef *ja = _PyJitIR_Operands(ir, ji);
        if (ji->op == _PyJIT_OP_frame_WriteSlot &&
            ji->nargs == 2 && ja[0] == alloc_ref &&
            ji->imm >= 0 && ji->imm < 64)
        {
            written |= 1ULL << (uint64_t)ji->imm;
        }
        else if (ji->op == _PyJIT_OP_mem_Store64 && ji->nargs == 2 &&
                 ja[0] == alloc_ref && ji->imm >= slots_off)
        {
            int64_t rel = ji->imm - slots_off;
            if ((rel & 7) == 0 && (rel >> 3) < 64) {
                written |= 1ULL << (uint64_t)(rel >> 3);
            }
        }
    }
    int first = 0;
    while (first < nslots && first < 64 && (written & (1ULL << (uint64_t)first))) {
        first++;
    }
    return first;
}

static inline int
zero_range_store_count(int n)
{
    if (n <= 0) {
        return 0;
    }
    return (n == 1) ? 1 : ((n + 1) >> 1);
}

int
_PyMethodTarget_PlanFrameAllocZeros(const _PyJitIR *ir, _PyJitRef alloc_ref,
                                    int *nslots_out, _PyJitZeroRun runs[2])
{
    const _PyJitIns *ins = &ir->ins[alloc_ref];
    if (ins->nargs != 2) {
        return -1;
    }
    const _PyJitRef *a = _PyJitIR_Operands(ir, ins);
    if (a[1] >= ir->nins || ir->ins[a[1]].op != _PyJIT_OP_core_Const) {
        return -1;
    }
    int64_t nslots64 = ir->ins[a[1]].imm;
    if (nslots64 < 0 || nslots64 > 4096) {
        return -1;
    }
    int nslots = (int)nslots64;
    if (nslots_out != NULL) {
        *nslots_out = nslots;
    }
    int skip = (int)((uint64_t)ins->imm & 0xFFFFu);
    int hole_start = (int)(((uint64_t)ins->imm >> 16) & 0xFFFFu);
    int hole_end = (int)(((uint64_t)ins->imm >> 32) & 0xFFFFu);
    int first = mj_frame_alloc_written_prefix(ir, alloc_ref, nslots);
    if (skip > first && skip <= nslots) {
        first = skip;
    }
    if (hole_end > hole_start && hole_end <= nslots) {
        if (hole_end <= first) {
            /* Entire hole already covered by caller-written prefix. */
        }
        else if (hole_start <= first) {
            first = hole_end;
        }
        else {
            int merged = zero_range_store_count(nslots - first);
            int split = zero_range_store_count(hole_start - first) +
                        zero_range_store_count(nslots - hole_end);
            if (split < merged) {
                int nruns = 0;
                if (hole_start > first) {
                    runs[nruns++] = (_PyJitZeroRun){
                        .start_slot = (uint32_t)first,
                        .count = (uint32_t)(hole_start - first),
                    };
                }
                if (nslots > hole_end) {
                    runs[nruns++] = (_PyJitZeroRun){
                        .start_slot = (uint32_t)hole_end,
                        .count = (uint32_t)(nslots - hole_end),
                    };
                }
                return nruns;
            }
        }
    }
    if (first >= nslots) {
        return 0;
    }
    runs[0] = (_PyJitZeroRun){
        .start_slot = (uint32_t)first,
        .count = (uint32_t)(nslots - first),
    };
    return 1;
}

/* ---- Compare canonicalization, And-zero matcher & value classifiers ---- */

_PyJitCmpOp
_PyJitCodegen_ReverseCmp(_PyJitCmpOp op)
{
    switch (op) {
        case _PyJIT_CMP_EQ:  return _PyJIT_CMP_EQ;
        case _PyJIT_CMP_NE:  return _PyJIT_CMP_NE;
        case _PyJIT_CMP_LT:  return _PyJIT_CMP_GT;
        case _PyJIT_CMP_LE:  return _PyJIT_CMP_GE;
        case _PyJIT_CMP_GT:  return _PyJIT_CMP_LT;
        case _PyJIT_CMP_GE:  return _PyJIT_CMP_LE;
        case _PyJIT_CMP_LTU: return _PyJIT_CMP_GTU;
        case _PyJIT_CMP_LEU: return _PyJIT_CMP_GEU;
        case _PyJIT_CMP_GTU: return _PyJIT_CMP_LTU;
        case _PyJIT_CMP_GEU: return _PyJIT_CMP_LEU;
    }
    Py_UNREACHABLE();
}

static int
const_in_range(const _PyJitCodegen *c, _PyJitRef v,
               int64_t min_imm, int64_t max_imm)
{
    if (c->ir->ins[v].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t imm = _PyJitV_core_Const_of(c->ir, v).value;
    return imm >= min_imm && imm <= max_imm;
}

void
_PyJitCodegen_CanonicalizeCmp(const _PyJitCodegen *c,
                              _PyJitRef *a, _PyJitRef *b,
                              _PyJitCmpOp *op,
                              int64_t min_imm, int64_t max_imm)
{
    if (const_in_range(c, *a, min_imm, max_imm) &&
        !const_in_range(c, *b, min_imm, max_imm))
    {
        _PyJitRef tmp = *a;
        *a = *b;
        *b = tmp;
        *op = _PyJitCodegen_ReverseCmp(*op);
    }
}

int
_PyJitCodegen_MatchAndZeroTest(const _PyJitCodegen *c,
                               _PyJitRef p, int require_imm32,
                               _PyJitRef *out_src, uint64_t *out_mask)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyJIT_OP_arith_And ||
        c->uses[p] != 1 || c->end[p] >= ir->nins)
    {
        return 0;
    }
    _PyJitV_arith_And va = _PyJitV_arith_And_of(ir, p);
    uint64_t mask = 0;
    if (require_imm32) {
        int32_t imm = 0;
        if (!_PyJitCodegen_ConstImm32(c, va.b, &imm)) {
            return 0;
        }
        mask = (uint64_t)(int64_t)imm;
    }
    else {
        if (ir->ins[va.b].op != _PyJIT_OP_core_Const) {
            return 0;
        }
        mask = (uint64_t)_PyJitV_core_Const_of(ir, va.b).value;
    }
    uint32_t k = _PyJitCodegen_NextNonConst(ir, p);
    if (k != c->end[p] || k >= ir->nins ||
        _PyJitCodegen_HasHoldBetween(c, p, k))
    {
        return 0;
    }
    uint16_t kop = ir->ins[k].op;
    if (kop != _PyJIT_OP_arith_Eq && kop != _PyJIT_OP_arith_Ne) {
        return 0;
    }
    _PyJitRef ka = (kop == _PyJIT_OP_arith_Eq)
        ? _PyJitV_arith_Eq_of(ir, (_PyJitRef)k).a
        : _PyJitV_arith_Ne_of(ir, (_PyJitRef)k).a;
    _PyJitRef kb = (kop == _PyJIT_OP_arith_Eq)
        ? _PyJitV_arith_Eq_of(ir, (_PyJitRef)k).b
        : _PyJitV_arith_Ne_of(ir, (_PyJitRef)k).b;
    int32_t zero = 0;
    if (!((ka == p && _PyJitCodegen_ConstImm32(c, kb, &zero) && zero == 0) ||
          (kb == p && _PyJitCodegen_ConstImm32(c, ka, &zero) && zero == 0)))
    {
        return 0;
    }
    if (out_src != NULL) {
        *out_src = va.a;
    }
    if (out_mask != NULL) {
        *out_mask = mask;
    }
    return 1;
}

_PyJitSameStrategy
_PyJitCodegen_ClassifyValSame(const _PyJitCodegen *c, _PyJitRef k,
                              _PyJitRef a, _PyJitRef b, uint64_t ptr_limit)
{
    const _PyJitIR *ir = c->ir;
    if (c->has_facts && _PyJitFacts_IsReady(c->facts)) {
        const _PyJitFactSet obj_bit = _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT);
        if (_PyJitFacts_Has(c->facts, a, obj_bit, k) ||
            _PyJitFacts_Has(c->facts, b, obj_bit, k))
        {
            return _PyJIT_SAME_PTR_MASK;
        }
        const _PyJitFactSet nonptr_mask =
            _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT) |
            _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT) |
            _PyJIT_FACT_BIT(_PyJIT_FACT_TAGGED_INDEX);
        if (_PyJitFacts_Has(c->facts, a, nonptr_mask, k) ||
            _PyJitFacts_Has(c->facts, b, nonptr_mask, k))
        {
            return _PyJIT_SAME_EXACT;
        }
    }
    if (ir->ins[a].op == _PyJIT_OP_core_Const) {
        uint64_t ca = (uint64_t)_PyJitV_core_Const_of(ir, a).value;
        return ca < ptr_limit ? _PyJIT_SAME_PTR_MASK : _PyJIT_SAME_EXACT;
    }
    if (ir->ins[b].op == _PyJIT_OP_core_Const) {
        uint64_t cb = (uint64_t)_PyJitV_core_Const_of(ir, b).value;
        return cb < ptr_limit ? _PyJIT_SAME_PTR_MASK : _PyJIT_SAME_EXACT;
    }
    return _PyJIT_SAME_GENERIC;
}

_PyJitCountTest
_PyJitCodegen_CountTestOf(const _PyJitCodegen *c, _PyJitRef v)
{
    if (_PyJitCodegen_Uncounted(c, v)) {
        return _PyJIT_COUNT_NONE;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_COUNTED))) {
        return _PyJIT_COUNT_BARE;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_OBJECT))) {
        return _PyJIT_COUNT_TAG;
    }
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_PRESENT))) {
        return _PyJIT_COUNT_PRESENT;
    }
    return _PyJIT_COUNT_ANY;
}

int
_PyJitCodegen_MatchScaledPow2(const _PyJitCodegen *c, _PyJitRef v,
                              int int_shift, int *shift_out)
{
    const _PyJitIR *ir = c->ir;
    if (ir->ins[v].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t bimm = _PyJitV_core_Const_of(ir, v).value;
    int64_t low_mask = ((int64_t)1 << int_shift) - 1;
    int64_t b_un = bimm >> int_shift;
    if ((bimm & low_mask) != 0 || b_un <= 0 ||
        ((uint64_t)b_un & ((uint64_t)b_un - 1u)) != 0)
    {
        return 0;
    }
    if (shift_out != NULL) {
        *shift_out = __builtin_ctzll((unsigned long long)b_un);
    }
    return 1;
}

int
_PyJitCodegen_MatchScaledShiftCount(const _PyJitCodegen *c, _PyJitRef v,
                                    int int_shift, int64_t *cnt_out)
{
    const _PyJitIR *ir = c->ir;
    if (ir->ins[v].op != _PyJIT_OP_core_Const) {
        return 0;
    }
    int64_t bimm = _PyJitV_core_Const_of(ir, v).value;
    int64_t low_mask = ((int64_t)1 << int_shift) - 1;
    int64_t cnt = bimm >> int_shift;
    if ((bimm & low_mask) != 0 || cnt < 0) {
        return 0;
    }
    if (cnt_out != NULL) {
        *cnt_out = cnt;
    }
    return 1;
}

static int
is_known_inline_float(const _PyJitCodegen *c, _PyJitRef v,
                      uint64_t double_offset, uint64_t int_base)
{
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_FLOAT))) {
        return 1;
    }
    if (c->ir->ins[v].op == _PyJIT_OP_core_Const) {
        uint64_t bits = (uint64_t)_PyJitV_core_Const_of(c->ir, v).value;
        return bits >= double_offset && bits < int_base;
    }
    return 0;
}

static int
is_known_inline_int(const _PyJitCodegen *c, _PyJitRef v, uint64_t int_base)
{
    if (_PyJitCodegen_FactHas(c, v, _PyJIT_FACT_BIT(_PyJIT_FACT_INLINE_INT))) {
        return 1;
    }
    if (c->ir->ins[v].op == _PyJIT_OP_core_Const) {
        uint64_t bits = (uint64_t)_PyJitV_core_Const_of(c->ir, v).value;
        return bits >= int_base;
    }
    return 0;
}

_PyJitFloatOperandsPlan
_PyJitCodegen_PlanFloatOperands(const _PyJitCodegen *c, _PyJitRef a, _PyJitRef b,
                                uint64_t double_offset, uint64_t int_base)
{
    int a_fl = is_known_inline_float(c, a, double_offset, int_base);
    int b_fl = is_known_inline_float(c, b, double_offset, int_base);
    int a_in = a_fl ? 0 : is_known_inline_int(c, a, int_base);
    int b_in = b_fl ? 0 : is_known_inline_int(c, b, int_base);
    if ((a_fl && (b_fl || b_in)) || (b_fl && a_in)) {
        return _PyJIT_FLOPS_ALWAYS_TRUE;
    }
    if (a_fl) {
        return _PyJIT_FLOPS_CHECK_B_NUM;
    }
    if (b_fl) {
        return _PyJIT_FLOPS_CHECK_A_NUM;
    }
    if (a_in) {
        return _PyJIT_FLOPS_CHECK_B_FLOAT;
    }
    if (b_in) {
        return _PyJIT_FLOPS_CHECK_A_FLOAT;
    }
    return _PyJIT_FLOPS_GENERIC;
}

/* ---- Address-folding IR analysis ---- */

static int
is_mem_consumer_of(const _PyJitCodegen *c, _PyJitRef p, uint32_t k,
                   int64_t extra_disp, const _PyJitAddrCaps *caps)
{
    const _PyJitIR *ir = c->ir;
    if (k >= ir->nins) {
        return 0;
    }
    _PyJitMemAccess ma;
    if (!_PyJitIR_MemAccess(ir, (_PyJitRef)k, &ma)) {
        return 0;
    }
    if (ma.base != p || ma.index != _PyJIT_NO_REF || ma.value == p) {
        return 0;
    }
    if (ma.kind == _PyJIT_MEMKIND_FIELD &&
        _PyJit_Fields[ma.field].shape == _PyJIT_SHAPE_POINTED)
    {
        return 0;
    }
    int64_t total = ma.offset + extra_disp;
    return total >= (int64_t)caps->min_disp && total <= (int64_t)caps->max_disp;
}

int
_PyJitCodegen_IsFoldedInlineMember(const _PyJitCodegen *c, _PyJitRef p,
                                   const _PyJitAddrCaps *caps)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        c->uses[p] != 1 || c->end[p] >= ir->nins)
    {
        return 0;
    }
    uint16_t op = ir->ins[p].op;
    int64_t off;
    if (op == _PyJIT_OP_frame_SlotAddr) {
        off = (int64_t)_PyJit_Fields[_PyJIT_FIELD_Frame_slots].offset;
    }
    else if (_PyJitOp_IsFieldOp(op) && _PyJitOp_IsLoad(op)) {
        _PyTraceAccess acc = _PyJitIR_Access(ir, p);
        const _PyJitFieldInfo *f = &_PyJit_Fields[acc.field];
        if (f->shape != _PyJIT_SHAPE_INLINE || acc.index != _PyJIT_NO_REF || acc.at >= 0) {
            return 0;
        }
        off = (int64_t)f->offset;
    }
    else {
        return 0;
    }
    uint32_t k = _PyJitCodegen_NextNonConst(ir, p);
    if (k != c->end[p] || _PyJitCodegen_HasHoldBetween(c, p, k)) {
        return 0;
    }
    return is_mem_consumer_of(c, p, k, off, caps);
}

int
_PyJitCodegen_IsFoldedAddrOffsetAlu(const _PyJitCodegen *c, _PyJitRef p,
                                    const _PyJitAddrCaps *caps,
                                    int64_t *delta_out)
{
    const _PyJitIR *ir = c->ir;
    if (!caps->allow_scaled_index || c->uses == NULL || p >= ir->nins ||
        c->uses[p] != 1 || c->end[p] >= ir->nins)
    {
        return 0;
    }
    uint16_t op = ir->ins[p].op;
    if (op != _PyJIT_OP_arith_Add && op != _PyJIT_OP_arith_Sub) {
        return 0;
    }
    _PyJitRef b = (op == _PyJIT_OP_arith_Add)
        ? _PyJitV_arith_Add_of(ir, p).b
        : _PyJitV_arith_Sub_of(ir, p).b;
    int32_t imm = 0;
    if (!_PyJitCodegen_ConstImm32(c, b, &imm)) {
        return 0;
    }
    int64_t delta = (op == _PyJIT_OP_arith_Sub) ? -(int64_t)imm : (int64_t)imm;
    uint32_t p2 = _PyJitCodegen_NextNonConst(ir, p);
    if (p2 != c->end[p] || p2 >= ir->nins ||
        ir->ins[p2].op != _PyJIT_OP_obj_AddressAt ||
        c->uses[p2] != 1 || c->end[p2] >= ir->nins)
    {
        return 0;
    }
    _PyJitV_obj_AddressAt v2 = _PyJitV_obj_AddressAt_of(ir, (_PyJitRef)p2);
    if (v2.offset != p || v2.obj == p) {
        return 0;
    }
    uint32_t k = _PyJitCodegen_NextNonConst(ir, p2);
    if (k != c->end[p2] || _PyJitCodegen_HasHoldBetween(c, p, k)) {
        return 0;
    }
    if (!is_mem_consumer_of(c, (_PyJitRef)p2, k, delta, caps)) {
        return 0;
    }
    if (delta_out != NULL) {
        *delta_out = delta;
    }
    return 1;
}

int
_PyJitCodegen_IsFoldedAddressAt(const _PyJitCodegen *c, _PyJitRef p,
                                const _PyJitAddrCaps *caps)
{
    const _PyJitIR *ir = c->ir;
    if (c->uses == NULL || p >= ir->nins ||
        ir->ins[p].op != _PyJIT_OP_obj_AddressAt ||
        c->uses[p] != 1 || c->end[p] >= ir->nins)
    {
        return 0;
    }
    _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, p);
    int64_t extra = 0;
    int32_t imm = 0;
    int off_is_const = _PyJitCodegen_ConstImm32(c, v.offset, &imm);
    if (off_is_const) {
        extra = (int64_t)imm;
    }
    else if (_PyJitCodegen_IsFoldedAddrOffsetAlu(c, v.offset, caps, &extra)) {
        return 1;
    }
    else if (!caps->allow_scaled_index) {
        return 0;
    }
    uint32_t k = _PyJitCodegen_NextNonConst(ir, p);
    if (k != c->end[p] || _PyJitCodegen_HasHoldBetween(c, p, k)) {
        return 0;
    }
    if (is_mem_consumer_of(c, p, k, extra, caps)) {
        return 1;
    }
    /* Two-level chain: AddressAt(base, off1) -> AddressAt(prev, imm2) -> Mem */
    if (k < ir->nins && ir->ins[k].op == _PyJIT_OP_obj_AddressAt &&
        c->uses[k] == 1 && c->end[k] < ir->nins)
    {
        _PyJitV_obj_AddressAt v2 = _PyJitV_obj_AddressAt_of(ir, (_PyJitRef)k);
        int32_t imm2 = 0;
        if (v2.obj == p && v2.offset != p &&
            _PyJitCodegen_ConstImm32(c, v2.offset, &imm2))
        {
            uint32_t k2 = _PyJitCodegen_NextNonConst(ir, k);
            if (k2 == c->end[k] && !_PyJitCodegen_HasHoldBetween(c, p, k2) &&
                is_mem_consumer_of(c, (_PyJitRef)k, k2,
                                   extra + (int64_t)imm2, caps))
            {
                return 1;
            }
        }
    }
    return 0;
}

int
_PyJitCodegen_TryFoldConstIndex(const _PyJitCodegen *c,
                                _PyJitRef idx_ref, int scale,
                                int32_t *disp_io,
                                const _PyJitAddrCaps *caps)
{
    if (idx_ref == _PyJIT_NO_REF ||
        c->ir->ins[idx_ref].op != _PyJIT_OP_core_Const)
    {
        return 0;
    }
    int64_t idx = _PyJitV_core_Const_of(c->ir, idx_ref).value;
    int64_t scaled = 0;
    int64_t total = 0;
    if (__builtin_mul_overflow(idx, (int64_t)scale, &scaled) ||
        __builtin_add_overflow((int64_t)*disp_io, scaled, &total) ||
        total < (int64_t)caps->min_disp || total > (int64_t)caps->max_disp)
    {
        return 0;
    }
    *disp_io = (int32_t)total;
    return 1;
}

void
_PyJitCodegen_FoldAddrBase(const _PyJitCodegen *c, _PyJitRef addr,
                           _PyJitRef idx, int scale, int32_t extra_disp,
                           const _PyJitAddrCaps *caps, _PyJitAddrPlan *out)
{
    const _PyJitIR *ir = c->ir;
    _PyJitRef base_ref = addr;
    _PyJitRef idx_ref = idx;
    int32_t disp = extra_disp;
    int cur_scale = scale;

    if (idx_ref == _PyJIT_NO_REF) {
        if (_PyJitCodegen_IsFoldedInlineMember(c, base_ref, caps)) {
            if (ir->ins[base_ref].op == _PyJIT_OP_frame_SlotAddr) {
                disp += _PyJit_Fields[_PyJIT_FIELD_Frame_slots].offset;
                base_ref = _PyJitV_frame_SlotAddr_of(ir, base_ref).frame;
            }
            else {
                _PyTraceAccess inner = _PyJitIR_Access(ir, base_ref);
                disp += _PyJit_Fields[inner.field].offset;
                base_ref = inner.obj;
            }
        }
        else if (_PyJitCodegen_IsFoldedAddressAt(c, base_ref, caps)) {
            _PyJitV_obj_AddressAt v = _PyJitV_obj_AddressAt_of(ir, base_ref);
            int32_t imm = 0;
            if (_PyJitCodegen_ConstImm32(c, v.offset, &imm)) {
                disp += imm;
                base_ref = v.obj;
                if (_PyJitCodegen_IsFoldedAddressAt(c, base_ref, caps)) {
                    _PyJitV_obj_AddressAt v1 = _PyJitV_obj_AddressAt_of(ir, base_ref);
                    int32_t imm1 = 0;
                    if (_PyJitCodegen_ConstImm32(c, v1.offset, &imm1)) {
                        disp += imm1;
                        base_ref = v1.obj;
                    }
                    else {
                        base_ref = v1.obj;
                        idx_ref = v1.offset;
                        cur_scale = 1;
                    }
                }
            }
            else {
                int64_t alu_delta = 0;
                if (_PyJitCodegen_IsFoldedAddrOffsetAlu(c, v.offset, caps, &alu_delta)) {
                    disp += (int32_t)alu_delta;
                    uint16_t aop = ir->ins[v.offset].op;
                    idx_ref = (aop == _PyJIT_OP_arith_Add)
                        ? _PyJitV_arith_Add_of(ir, v.offset).a
                        : _PyJitV_arith_Sub_of(ir, v.offset).a;
                }
                else {
                    idx_ref = v.offset;
                }
                base_ref = v.obj;
                cur_scale = 1;
            }
        }
    }

    if (idx_ref != _PyJIT_NO_REF &&
        _PyJitCodegen_TryFoldConstIndex(c, idx_ref, cur_scale, &disp, caps))
    {
        idx_ref = _PyJIT_NO_REF;
        cur_scale = 1;
    }

    uint64_t const_base = 0;
    uint8_t const_base_valid = 0;
    if (caps->allow_const_base && ir->ins[base_ref].op == _PyJIT_OP_core_Const) {
        const_base = (uint64_t)_PyJitV_core_Const_of(ir, base_ref).value;
        const_base_valid = 1;
    }

    *out = (_PyJitAddrPlan){
        .base = const_base_valid ? _PyJIT_NO_REF : base_ref,
        .index = idx_ref,
        .const_base = const_base,
        .disp = disp,
        .scale = (uint8_t)cur_scale,
        .const_base_valid = const_base_valid,
    };
}

/* ---- Trace fast-link eligibility, const-home folding & method-exit check ---- */

static inline int
fast_link_gpr_ok(_PyJitLoc loc, int sp_reg)
{
    uint32_t scratch = _PyJitTarget_Regs[_PyJIT_GPR].scratch;
    return loc.where == _PyJIT_LOC_GPR &&
           loc.reg < _PyJIT_TARGET_NGPR &&
           (scratch & (1u << loc.reg)) == 0 &&
           (int)loc.reg != sp_reg;
}

int
_PyTraceCodegen_FastLinkEligible(const _PyCompiledTrace *trace,
                                 const _PyTraceExitInfo *info,
                                 int sp_reg)
{
    if (trace->kernel || trace->stress_state != NULL || info->stub == NULL ||
        info->fast_link.start != NULL || info->sync_enum)
    {
        return 0;
    }
    if (info->kind != _PyJIT_SNAP_BEFORE && info->kind != _PyJIT_SNAP_AT) {
        return 0;
    }
    if (info->nreleases != 0 || info->nframes < 1) {
        return 0;
    }
    for (uint32_t i = 1; i < info->nframes; i++) {
        if (info->frames[i].exec != NULL) {
            return 0;
        }
        _PyJitLoc fl = info->frames[i].frame;
        if (!fast_link_gpr_ok(fl, sp_reg) && fl.where != _PyJIT_LOC_SPILL) {
            return 0;
        }
    }
    uint32_t fpr_scratch = _PyJitTarget_Regs[_PyJIT_FPR].scratch;
    for (uint32_t h = 0; h < info->nhomes; h++) {
        const _PyTraceExitHome *home = &info->homes[h];
        if (home->slot == _PyTRACE_SLOT_FUNC || home->frame >= info->nframes) {
            return 0;
        }
        switch (home->restore) {
            case _PyJIT_RESTORE_STORE:
            case _PyJIT_RESTORE_INT:
            case _PyJIT_RESTORE_INDEX:
            case _PyJIT_RESTORE_BOOL:
            case _PyJIT_RESTORE_DUP:
                if (!fast_link_gpr_ok(home->loc, sp_reg) &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST)
                {
                    return 0;
                }
                break;
            case _PyJIT_RESTORE_DOUBLE:
                if (home->loc.where != _PyJIT_LOC_FPR &&
                    home->loc.where != _PyJIT_LOC_SPILL &&
                    home->loc.where != _PyJIT_LOC_CONST)
                {
                    return 0;
                }
                if (home->loc.where == _PyJIT_LOC_CONST) {
                    /* Computed NaNs allocate distinct owned floats; reject
                     * constant NaN homes so no heap pointer is embedded raw. */
                    double d;
                    uint64_t bits = trace->consts[home->loc.spill];
                    memcpy(&d, &bits, sizeof(d));
                    if (isnan(d)) {
                        return 0;
                    }
                }
                if (home->loc.where == _PyJIT_LOC_FPR &&
                    (fpr_scratch & (1u << home->loc.reg)) != 0)
                {
                    return 0;
                }
                break;
            default:
                return 0;
        }
    }
    return 1;
}

uint64_t
_PyTraceCodegen_FoldConstHome(uint64_t raw_bits, uint8_t restore)
{
    switch (restore) {
        case _PyJIT_RESTORE_STORE:
            return raw_bits;
        case _PyJIT_RESTORE_INT:
            return (uint64_t)_PyValue_Word(_PyValue_FromIntScaled((int64_t)raw_bits));
        case _PyJIT_RESTORE_INDEX:
            return (uint64_t)_PyValue_Word(PyValue_TagIndex((intptr_t)raw_bits));
        case _PyJIT_RESTORE_BOOL:
            return (uint64_t)_PyValue_Word(PyValue_FromBool(raw_bits != 0));
        case _PyJIT_RESTORE_DOUBLE: {
            double d;
            memcpy(&d, &raw_bits, sizeof(d));
            assert(!isnan(d));
            PyValue w = PyValue_FromDouble(d);
            assert(PyValue_IsInlineFloat(w));
            return (uint64_t)_PyValue_Word(w);
        }
        default:
            Py_UNREACHABLE();
    }
}

int
_PyTraceCodegen_CanLinkMethodExit(const _PyCompiledTrace *trace, uint32_t exit,
                                  const _PyCodeExec *exec, const void *target)
{
    assert(exit < trace->nexits);
    const _PyTraceExitInfo *info = &trace->exits[exit];
    return info->nframes == 1 && info->link == NULL &&
           exec != NULL && exec->jit_entries != NULL &&
           exec->jit_entries[info->word] == target;
}

/* ---- Shared Method-JIT runtime helper C signatures ---- */

const _PyTraceCSig _PyMethodTarget_DrainSig = {
    1, 0, {{0}}, {_PyTRACE_CS_PTR}
};
const _PyTraceCSig _PyMethodTarget_DeallocSig = {
    2, 0, {{0}}, {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
const _PyTraceCSig _PyMethodTarget_MaterializeSig = {
    6, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_PTR}
};
const _PyTraceCSig _PyMethodTarget_GenSuspendSig = {
    5, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0)}
};
const _PyTraceCSig _PyMethodTarget_GenReturnSig = {
    4, 1, {_PyTRACE_CS_PTR},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 1)}
};
const _PyTraceCSig _PyMethodTarget_TraceHotSig = {
    5, 1, {_PyTRACE_CS_INT(4, 1)},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_PTR, _PyTRACE_CS_PTR}
};
const _PyTraceCSig _PyMethodTarget_BoxTuple2Sig = {
    3, 1, {_PyTRACE_CS_INT(8, 0)},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_INT(8, 0), _PyTRACE_CS_INT(8, 0)}
};
const _PyTraceCSig _PyMethodTarget_FastDrainSig = {
    5, 1, {_PyTRACE_CS_INT(4, 1)},
    {_PyTRACE_CS_PTR, _PyTRACE_CS_PTR, _PyTRACE_CS_PTR,
     _PyTRACE_CS_PTR, _PyTRACE_CS_INT(4, 0)}
};

uint32_t
_PyMethodTarget_MinHelperOutBytes(void)
{
    uint32_t drain_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_DrainSig);
    uint32_t mat_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_MaterializeSig);
    uint32_t sus_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_GenSuspendSig);
    uint32_t ret_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_GenReturnSig);
    uint32_t hot_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_TraceHotSig);
    uint32_t box_t2_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_BoxTuple2Sig);
    uint32_t fast_drain_out = _PyJitCodegen_SigOutBytes(&_PyMethodTarget_FastDrainSig);
    if (drain_out == UINT32_MAX ||
        mat_out == UINT32_MAX || sus_out == UINT32_MAX ||
        ret_out == UINT32_MAX || hot_out == UINT32_MAX ||
        box_t2_out == UINT32_MAX || fast_drain_out == UINT32_MAX)
    {
        return UINT32_MAX;
    }
    uint32_t m1 = Py_MAX(drain_out, mat_out);
    uint32_t m2 = Py_MAX(sus_out, Py_MAX(ret_out, hot_out));
    uint32_t m3 = Py_MAX(box_t2_out, fast_drain_out);
    return Py_MAX(m1, Py_MAX(m2, m3));
}

#endif  /* _PY_JIT_SUPPORTED */
