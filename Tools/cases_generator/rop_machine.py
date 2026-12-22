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
(`_PyJit_Machine`, included by Python/trace_backend.c) and, for the x86-64
target, `Python/generated_trace_x64.c.h` (`_PyJitTarget_Rows`, included by
Python/trace_x64.c after its family functions).
"""

from __future__ import annotations

from typing import TextIO

import rop_jit_ops
from generators_common import write_header
from rop_check import Program
from rop_model import Diagnostic, LowerRow, MachineRow
from rop_jit_ops import Entry, Rep, op_id

CLASSES = ("gpr", "fpr", "any", "none")
READS = {"reg": "_PyTRACE_IN_REG", "any": "_PyTRACE_IN_ANY", "none": "_PyTRACE_IN_NONE"}
# The build conditions under which an op calls C code, and what each defines
CONDITIONS = ("Py_REF_DEBUG",)
TARGETS = ("x64", "aarch64")

# Target register files: stack/platform/emitter-scratch registers are reserved
# and never declared in `clobbers(...)`.
GPRS = ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15")
XMMS = tuple(f"xmm{i}" for i in range(16))
RESERVED = ("rsp", "rbp", "r10", "r11", "xmm14", "xmm15")

AARCH64_GPRS = tuple(f"x{i}" for i in range(31)) + ("sp",)
AARCH64_FPRS = tuple(f"d{i}" for i in range(32))
AARCH64_RESERVED = (
    "x16", "x17", "x18", "x29", "x30", "sp",
    "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15", "d30", "d31",
)

TARGET_SPECS = {
    "x64": ("x86-64", GPRS, XMMS, RESERVED),
    "aarch64": ("AArch64", AARCH64_GPRS, AARCH64_FPRS, AARCH64_RESERVED),
}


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
    entries = {e.name: e for e in rop_jit_ops.table(program)[0]}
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
    label, gprs, fprs, reserved = TARGET_SPECS[lo.target]
    seen: set[str] = set()
    for r in lo.clobbers:
        if r not in gprs and r not in fprs:
            report(lo, f"{r} is no {label} register")
        elif r in reserved:
            report(lo, f"{r} is the stack or an emitter scratch register: a lowering writes it "
                   "without a declaration")
        elif r in seen:
            report(lo, f"{r} is named twice")
        seen.add(r)


def check_arch_coverage(program: Program) -> None:
    """Build-time coverage guardrail: assert every `machine` op has exactly
    one `lower` row for every supported target in TARGETS, and every `lower`
    row names a declared `machine` op on a supported target."""
    machines = machine_rows(program)
    lowers = lower_rows(program)
    if not machines and not lowers:
        return
    machine_ops: set[str] = set()
    for m in machines:
        if m.op in machine_ops:
            raise ValueError(f"duplicate machine row for {m.op}")
        machine_ops.add(m.op)
    per_target: dict[str, set[str]] = {t: set() for t in TARGETS}
    for lo in lowers:
        if lo.target not in per_target:
            raise ValueError(f"{lo.op}: unsupported lower target {lo.target!r}")
        if lo.op not in machine_ops:
            raise ValueError(f"{lo.op}: `lower {lo.target}` has no matching `machine` row")
        if lo.op in per_target[lo.target]:
            raise ValueError(f"{lo.op}: duplicate `lower {lo.target}` row")
        per_target[lo.target].add(lo.op)
    for target in TARGETS:
        missing = sorted(machine_ops - per_target[target])
        if missing:
            raise ValueError(
                f"target {target} missing `lower` rows for {len(missing)} machine op(s): "
                f"{', '.join(missing[:5])}"
            )
        if len(per_target[target]) != len(machine_ops):
            raise ValueError(
                f"target {target} has {len(per_target[target])} lower rows, "
                f"expected {len(machine_ops)}"
            )


# Generation

def write_machine(out: TextIO, program: Program, sources: list[str]) -> None:
    check_arch_coverage(program)
    write_header(__file__, sources, out)
    out.write("/* What the backend of every target needs of each machine op "
              "(lib/machine.rop),\n * included by Python/trace_backend.c */\n\n")
    rows = {m.op: m for m in machine_rows(program)}
    for cond in CONDITIONS:
        out.write(f"#ifdef {cond}\n#  define CALLS_{cond} _PyJIT_CON_CALL\n"
                  f"#else\n#  define CALLS_{cond} 0\n#endif\n")
    out.write("\nconst _PyJitMachineRow _PyJit_Machine[_PyJIT_OP_COUNT] = {\n")
    for e in rop_jit_ops.table(program)[0]:
        m = rows.get(e.name)
        if m is None:
            continue
        flags = [flag for flag, on in (("_PyJIT_CON_FUSES", m.fuses),
                                       ("_PyJIT_CON_PHIS", m.phis),
                                       ("_PyJIT_CON_LEAVES", m.leaves)) if on]
        if m.calls:
            flags.append(f"CALLS_{m.calls}")
        out.write(f"    [{op_id(e.name)}] = {{{READS[m.reads]}, {int(m.reuse)}, "
                  f"{' | '.join(flags) or '0'}}},\n")
    out.write("};\n\n")
    for cond in CONDITIONS:
        out.write(f"#undef CALLS_{cond}\n")


def register_bit(target: str, name: str) -> tuple[str, str]:
    """The class and the bit of a target register, as C of trace_lower.c"""
    if target == "x64":
        if name in GPRS:
            return "_PyJIT_GPR", f"BIT({name.upper()})"
        return "_PyJIT_FPR", f"BIT({name[3:]})"
    if name in AARCH64_GPRS:
        return "_PyJIT_GPR", f"BIT({name[1:]})"
    return "_PyJIT_FPR", f"BIT({name[1:]})"


def _write_target(out: TextIO, program: Program, sources: list[str],
                  target: str, label: str, rop_name: str, c_path: str) -> None:
    check_arch_coverage(program)
    write_header(__file__, sources, out)
    out.write(f"/* What the {label} target adds to each machine op (lib/{rop_name}): the family\n"
              f" * function that lowers it and the fixed registers it writes, included by\n"
              f" * {c_path} after its family functions */\n\n")
    rows = {lo.op: lo for lo in lower_rows(program) if lo.target == target}
    out.write("const _PyJitTargetRow _PyJitTarget_Rows[_PyJIT_OP_COUNT] = {\n")
    for e in rop_jit_ops.table(program)[0]:
        lo = rows.get(e.name)
        if lo is None:
            continue
        masks: dict[str, list[str]] = {}
        for r in lo.clobbers:
            cls, bit = register_bit(target, r)
            masks.setdefault(cls, []).append(bit)
        clobbers = "".join(f"[{cls}] = {' | '.join(bits)}, " for cls, bits in masks.items())
        out.write(f"    [{op_id(e.name)}] = {{.clobbers = {{{clobbers.rstrip(', ')}}}, "
                  f".lower = lower_{lo.family}}},\n")
    out.write("};\n")


def write_x64(out: TextIO, program: Program, sources: list[str]) -> None:
    _write_target(out, program, sources, "x64", "x86-64", "x64.rop",
                  "Python/trace_x64.c")


def write_aarch64(out: TextIO, program: Program, sources: list[str]) -> None:
    _write_target(out, program, sources, "aarch64", "AArch64", "aarch64.rop",
                  "Python/jit/backends/aarch64/trace_lower.c")
