"""The backend's rows for machine-lowered ops, declared in `.rop`
(Python/register_ops/lib/machine.rop and x64.rop;
pyjit/design/jit.md "Backend").

Two declarations, in two files so a second target replaces one of them:

- `machine OP (classes) -> class reads MODE [reuse] [fuses] [phis] [leaves]
  [calls(C)];` says how any target's allocator and backend treat the op.  An
  op with such a row is lowered to machine code; every other op is called or
  refused.
- `lower TARGET OP family NAME [clobbers(registers)];` says what a target
  adds: the function that encodes the op and the fixed registers it writes.

This module checks both, and writes `Python/generated_trace_machine.c.h`
(`_PyTrace_Machine`, included by Python/trace_backend.c) and, for the x86-64
target, `Python/generated_trace_x64.c.h` (`_PyTraceTarget_Rows`, included by
Python/trace_x64.c after its family functions).
"""

from __future__ import annotations

from typing import TextIO

import rop_trace_ops
from generators_common import write_header
from rop_check import Program
from rop_model import Diagnostic, LowerRow, MachineRow
from rop_trace_ops import Entry, Rep, op_id

CLASSES = ("gpr", "fpr", "any", "none")
READS = {"reg": "_PyTRACE_IN_REG", "any": "_PyTRACE_IN_ANY", "none": "_PyTRACE_IN_NONE"}
# The build conditions under which an op calls C code, and what each defines
CONDITIONS = ("Py_REF_DEBUG",)
TARGETS = ("x64",)

# The x86-64 registers (Python/trace_x64.c): the allocator's own are never
# written by name: rsp and rbp are the stack, r10, r11, xmm14 and xmm15 are
# the emitter's scratch
GPRS = ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15")
XMMS = tuple(f"xmm{i}" for i in range(16))
RESERVED = ("rsp", "rbp", "r10", "r11", "xmm14", "xmm15")


def machine_rows(program: Program) -> list[MachineRow]:
    return [d for f in program.files for d in f.decls if isinstance(d, MachineRow)]


def lower_rows(program: Program) -> list[LowerRow]:
    return [d for f in program.files for d in f.decls if isinstance(d, LowerRow)]


def rep_class(rep: Rep) -> str:
    if rep is Rep.NONE:
        return "none"
    if rep is Rep.ANY:
        return "any"
    return "fpr" if rep is Rep.F64 else "gpr"


def result_class(e: Entry) -> str:
    """The class of an op's result: the class its cases share, `any` when
    they differ, none when it has no result"""
    classes = {rep_class(r) for r in e.cases if r is not Rep.NONE}
    if not classes:
        return "none"
    return classes.pop() if len(classes) == 1 else "any"


def is_bool(e: Entry) -> bool:
    return all(r is Rep.BOOL for r in e.cases)


# Checks

def check(program: Program) -> tuple[Diagnostic, ...]:
    """The findings on the program's `machine` and `lower` declarations"""
    machines = machine_rows(program)
    lowers = lower_rows(program)
    if not machines and not lowers:
        return ()
    entries = {e.name: e for e in rop_trace_ops.table(program)[0]}
    found: list[Diagnostic] = []

    def report(row: MachineRow | LowerRow, message: str) -> None:
        found.append(Diagnostic(row.span, row.name, message))

    rows: dict[str, MachineRow] = {}
    for m in machines:
        if m.op in rows:
            report(m, f"{m.op} has a machine row at {rows[m.op].span} already")
            continue
        rows[m.op] = m
        check_machine(m, entries.get(m.op), report)
    seen: dict[tuple[str, str], LowerRow] = {}
    for lo in lowers:
        if lo.target not in TARGETS:
            report(lo, f"{lo.target} is no target ({', '.join(TARGETS)})")
            continue
        if (lo.target, lo.op) in seen:
            report(lo, f"{lo.op} has a {lo.target} row at {seen[lo.target, lo.op].span} already")
            continue
        seen[lo.target, lo.op] = lo
        if lo.op not in rows:
            report(lo, f"{lo.op} has no machine row: a target lowers only the ops that machine.rop "
                   "names")
        check_registers(lo, report)
    for target in TARGETS:
        for m in machines:
            if (target, m.op) not in seen and rows.get(m.op) is m:
                report(m, f"{m.op} has no `lower {target}` row")
    return tuple(found)


def check_machine(m: MachineRow, e: Entry | None, report) -> None:
    if e is None:
        report(m, f"{m.op} is no op of the trace table")
        return
    for cls in (*m.operands, m.result):
        if cls not in CLASSES:
            report(m, f"{cls} is no register class ({', '.join(CLASSES)})")
            return
    if m.reads not in READS:
        report(m, f"reads {m.reads}: a lowering reads its operands from a register (reg), from "
               "a register or in place (any), or none")
    want = tuple(rep_class(r) for r in e.args)
    if m.operands != want:
        report(m, f"{m.op} takes ({', '.join(want)}), not ({', '.join(m.operands)}): the classes "
               "follow the op table's reps")
    elif m.result != result_class(e):
        report(m, f"{m.op} gives {result_class(e)}, not {m.result}: the classes follow the op "
               "table's reps")
    if m.reuse and (not m.operands or m.result == "none"):
        report(m, f"{m.op} cannot reuse operand 0's register: it has no operand or no result")
    if m.fuses and not is_bool(e):
        report(m, f"{m.op} fuses into a guard, so it gives a Bool; its result is "
               f"{', '.join(r.name.lower() for r in e.cases)}")
    if m.calls is not None and m.calls not in CONDITIONS:
        report(m, f"calls({m.calls}): {m.calls} is no build condition ({', '.join(CONDITIONS)})")


def check_registers(lo: LowerRow, report) -> None:
    seen: set[str] = set()
    for r in lo.clobbers:
        if r not in GPRS and r not in XMMS:
            report(lo, f"{r} is no x86-64 register")
        elif r in RESERVED:
            report(lo, f"{r} is the stack or an emitter scratch register: a lowering writes it "
                   "without a declaration")
        elif r in seen:
            report(lo, f"{r} is named twice")
        seen.add(r)


# Generation

def write_machine(out: TextIO, program: Program, sources: list[str]) -> None:
    write_header(__file__, sources, out)
    out.write("/* What the backend of every target needs of each machine op "
              "(lib/machine.rop),\n * included by Python/trace_backend.c */\n\n")
    rows = {m.op: m for m in machine_rows(program)}
    for cond in CONDITIONS:
        out.write(f"#ifdef {cond}\n#  define CALLS_{cond} _PyTRACE_CON_CALL\n"
                  f"#else\n#  define CALLS_{cond} 0\n#endif\n")
    out.write("\nconst _PyTraceMachineRow _PyTrace_Machine[_PyTRACE_OP_COUNT] = {\n")
    for e in rop_trace_ops.table(program)[0]:
        m = rows.get(e.name)
        if m is None:
            continue
        flags = [flag for flag, on in (("_PyTRACE_CON_FUSES", m.fuses),
                                       ("_PyTRACE_CON_PHIS", m.phis),
                                       ("_PyTRACE_CON_LEAVES", m.leaves)) if on]
        if m.calls:
            flags.append(f"CALLS_{m.calls}")
        out.write(f"    [{op_id(e.name)}] = {{{READS[m.reads]}, {int(m.reuse)}, "
                  f"{' | '.join(flags) or '0'}}},\n")
    out.write("};\n\n")
    for cond in CONDITIONS:
        out.write(f"#undef CALLS_{cond}\n")


def register_bit(name: str) -> tuple[str, str]:
    """The class and the bit of an x86-64 register, as C of trace_x64.c"""
    if name in GPRS:
        return "_PyTRACE_GPR", f"BIT({name.upper()})"
    return "_PyTRACE_FPR", f"BIT({name[3:]})"


def write_x64(out: TextIO, program: Program, sources: list[str]) -> None:
    write_header(__file__, sources, out)
    out.write("/* What the x86-64 target adds to each machine op (lib/x64.rop): the family\n"
              " * function that lowers it and the fixed registers it writes, included by\n"
              " * Python/trace_x64.c after its family functions */\n\n")
    rows = {lo.op: lo for lo in lower_rows(program) if lo.target == "x64"}
    out.write("const _PyTraceTargetRow _PyTraceTarget_Rows[_PyTRACE_OP_COUNT] = {\n")
    for e in rop_trace_ops.table(program)[0]:
        lo = rows.get(e.name)
        if lo is None:
            continue
        masks: dict[str, list[str]] = {}
        for r in lo.clobbers:
            cls, bit = register_bit(r)
            masks.setdefault(cls, []).append(bit)
        clobbers = "".join(f"[{cls}] = {' | '.join(bits)}, " for cls, bits in masks.items())
        out.write(f"    [{op_id(e.name)}] = {{.clobbers = {{{clobbers.rstrip(', ')}}}, "
                  f".lower = lower_{lo.family}}},\n")
    out.write("};\n")
