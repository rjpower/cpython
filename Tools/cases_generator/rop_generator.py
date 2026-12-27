"""Generate the C products of the register instruction definitions (F2).

From the checked `Program` of Python/register_ops/*.rop:

- the interpreter cases (one tail-calling function per arm),
- the completion arms, which `gen_return` calls, and their tables,
- the dispatch tables, which list the arms (arm_entries()),
- the metadata: family and arm numbers, the arm-to-handler table, the
  point tables.

An arm whose graph needs a row or construct that is still pending is left
out of the code and listed, with what blocks it, at the head of each file.
Its handler number is allocated and its slot in the dispatch table stays
unknown, so the assembler cannot select it.
"""

import argparse
import enum
import re
import sys
from collections.abc import Mapping
import dataclasses
from dataclasses import dataclass
from pathlib import Path
from typing import TextIO

import ir_arms
import rop_check
import rop_eval_table
import rop_machine
import rop_rules
import rop_jit_ops
import rop_record
import rop_templates
import rop_verify
import rop_layouts
from rop_layouts import Layouts
from generators_common import root_relative_path, write_header
from handler_table import first_arm, handler_ids
from rop_cgen import (ColdRegion, Lowering, Unsupported, has_build_bodies, inline_rows, lower_arm,
                      macro_functions, pending_blockers, c_signature, span_params,
                      span_wrapper, value_span, verify_outlined_region_exits)
from rop_catalog import (SELECT_DIMENSIONS, Effect, FieldKind, RowKind,
                         Handle, Select, Slot, Wrap)
from rop_check import Program, enum_c_name, select_dimension, source_files
from rop_model import Arm, Build, Call, CallTerm, Encoding, HandleType, Let, Param, WrapType
import rop_expand
from rop_print import type_text

ROOT = Path(__file__).resolve().parents[2]
ROP_DIR = ROOT / "Python" / "register_ops"

# The arms' handler ids follow the old handlers (ROP_FIRST_HANDLER is the old
# count in the generated metadata) and are dense, in definition order.  They
# are private: nothing outside the generated files names one.
HANDLER_LIMIT = 512
IR_OPERANDS_ID = handler_ids()["IR_OPERANDS"]
# The id of the switch word (IR_H_SWITCH in Include/internal/pycore_ir.h):
# the last id the handler field holds, which no arm or word kind takes
IR_SWITCH_ID = ir_arms.IR_LIMIT - 1


class GenerateError(Exception):
    pass


def c_name(arm: str) -> str:
    return arm.replace(".", "_")


def number_arms(program: Program) -> dict[str, int]:
    """Each arm's index among the arms, in definition order"""
    return {name: i for i, name in enumerate(program.arms)}


def handler(name: str) -> str:
    """The C name of an arm's handler id"""
    return f"ROP_HANDLER_{c_name(name)}"


@dataclass(frozen=True)
class Products:
    program: Program
    numbers: Mapping[str, int]
    points: Mapping[str, int]
    lowered: Mapping[str, Lowering]
    left_out: Mapping[str, str]       # arm -> what blocks it
    generic: Mapping[str, str | None]  # family -> its generic arm, if emitted
    # The completion arms, which compile to functions only
    completions: Mapping[str, Lowering] = dataclasses.field(default_factory=dict)
    # The free-threaded lowering of each arm that expands a macro with a
    # body for each build (rop_cgen.has_build_bodies); `lowered` has its GIL
    # lowering
    lowered_ft: Mapping[str, Lowering] = dataclasses.field(default_factory=dict)


def point_numbers(program: Program) -> dict[str, int]:
    """Error checkpoint numbers, from 1, by point name"""
    return {name: i + 1 for i, name in enumerate(sorted(program.points))}


def is_generic(program: Program, arm: Arm) -> bool:
    generic = program.families[arm.family].generic
    return generic is not None and arm.name == f"{arm.family}.{generic}"


def lower_all(program: Program, numbers: Mapping[str, int]) -> Products:
    points = point_numbers(program)
    if len(points) > 255:
        raise GenerateError("more than 255 checkpoints: the entry has 8 bits")
    check_observer_layouts(program)
    lowered: dict[str, Lowering] = {}
    left_out: dict[str, str] = {}
    # The family's miss adapter is its generic arm (`generic(Arm)`), when
    # that arm is emitted; one that does not lower leaves its family without
    generic: dict[str, str | None] = {f: None for f in program.families}
    generic_arms: dict[str, str | None] = {f: None for f in program.families}
    ordered = sorted(program.arms.values(), key=lambda a: not is_generic(program, a))
    lowered_ft: dict[str, Lowering] = {}
    for arm in ordered:
        try:
            lowered[arm.name] = lower_arm(program, arm, numbers, points, generic)
            if has_build_bodies(program, arm):
                lowered_ft[arm.name] = lower_arm(program, arm, numbers, points, generic,
                                                 build=Build.free_threaded)
        except Unsupported as e:
            lowered.pop(arm.name, None)
            pending = pending_blockers(program, arm)
            left_out[arm.name] = (f"pending: {', '.join(pending)}" if pending
                                  else str(e))
            continue
        if is_generic(program, arm):
            generic[arm.family] = c_name(arm.name)
            generic_arms[arm.family] = arm.name
    # An arm lowered per build keeps its regions: its builds' regions differ
    share_cold_regions(program, {n: low for n, low in lowered.items() if n not in lowered_ft})
    completions: dict[str, Lowering] = {}
    for arm in program.completions.values():
        if has_build_bodies(program, arm):
            raise GenerateError(f"{arm.name}: a completion expands a macro with a body "
                                "for each build")
        try:
            completions[arm.name] = lower_arm(program, arm, numbers, points, generic,
                                              outline_cold=False)
        except Unsupported as e:
            pending = pending_blockers(program, arm)
            left_out[arm.name] = (f"pending: {', '.join(pending)}" if pending
                                  else str(e))
    return Products(program, numbers, points, lowered, left_out,
                    generic_arms, completions, lowered_ft)


# Interpreter cases

PROLOGUE = """\
int opcode = {handler};
(void)opcode;
_PyIRWord *const this_instr = next_instr;
(void)this_instr;
{save_ip}next_instr += {advance};
INSTRUCTION_STATS({handler});"""


def advance_text(arm: Arm, low: Lowering) -> str:
    advance = str(1 + low.words) if low.payload is None else f"{1 + low.words} + {low.payload}"
    if low.spans is not None:
        # A span instruction's length depends on its counts
        assert low.payload is None, arm.name
        advance = low.spans
    return advance


def save_ip_text(arm: Arm, low: Lowering) -> str:
    """The pc on entry: a trailing arm belongs to the word before it; an arm
    that publishes at its escape points (rule HT-R1,
    rop_cgen.ArmLowerer.resolve_publish) stores it on entry only in the
    observing evaluator, whose LINE events compare with the word that ran
    last (IR_PUBLISH_IP_ENTRY, Python/ceval_macros.h)"""
    if arm.trailing:
        return ""
    if low.publish_entry:
        return "frame->instr_ptr = next_instr;\n"
    return "IR_PUBLISH_IP_ENTRY();\n"


def handler_text(arm: Arm, low: Lowering, indent: str) -> list[str]:
    lines = [f"// {arm.name} ({arm.region.name})"]
    lines += PROLOGUE.format(
        handler=handler(arm.name), advance=advance_text(arm, low),
        save_ip=save_ip_text(arm, low)).splitlines()
    lines += low.decls
    lines += low.body
    return [indent + line if line else line for line in lines]


def cold_region_inputs(c: ColdRegion) -> list[str]:
    """The type of an outlined region's inputs, which every unit sees"""
    if not c.live:
        return []
    out = ["typedef struct __attribute__((__may_alias__)) {"]
    out += [f"    {t} {n};" for t, n in c.live]
    out.append(f"}} rop_in_{c.name};")
    out.append(f"static_assert(sizeof(rop_in_{c.name}) <= IR_OUTLINE_IN_SIZE, "
               '"the activation holds a region\'s inputs");')
    return out


def cold_region_text(arm: Arm, low: Lowering, c: ColdRegion,
                     decls: list[str] | None = None) -> list[str]:
    """An outlined region of an arm (rop_cgen.ArmLowerer.outline_cold): the
    arm tail-calls it with this_instr as next_instr.  A declared region's
    function is compiled with IR_SHARED_REGION set, so its frame switch
    counts as compiled code's own (Python/ceval_macros.h)."""
    out: list[str] = []
    if c.hot:
        out += ["#undef IR_SHARED_REGION", "#define IR_SHARED_REGION 1"]
    out.append(f"IR_OUTLINED_FN({c.name}) {{")
    body = [f"// {arm.name}: the {'' if c.hot else 'cold '}region from {c.head}"]
    body += PROLOGUE.format(handler=handler(arm.name), advance=advance_text(arm, low),
                            save_ip="").splitlines()[:-1]
    body += low.decls if decls is None else decls
    if c.live:
        body.append(f"{{ const rop_in_{c.name} *ir_in = IR_OUTLINE_IN(rop_in_{c.name});")
        body += [f"  {n} = ir_in->{n};" for _, n in c.live]
        body.append("}")
    verify_outlined_region_exits(c.name, c.body)
    body += c.body
    out += ["    " + line if line else line for line in body]
    out.append("}")
    if c.hot:
        out += ["#undef IR_SHARED_REGION", "#define IR_SHARED_REGION 0"]
    return out


DECLARED = re.compile(r"(\w+)(?: = [^;]*)?;$")


def region_decls(decls: list[str], c: ColdRegion) -> list[str]:
    """The arm's declarations that a region uses: the others do not change
    what the region does, so arms that differ only there share it"""
    words = set(re.findall(r"\w+", "\n".join(c.body))) | {n for _, n in c.live}
    out = []
    for line in decls:
        m = DECLARED.search(line)
        if m is None or m.group(1) in words:
            out.append(line)
    return out


def share_cold_regions(program: Program, lowered: Mapping[str, Lowering]) -> None:
    """Arms whose outlined regions are the same text, but for the arm's
    labels and handler id (which nothing in a region reads before it sets
    it), share one function: the first, in the order the cases are printed"""
    first: dict[str, str] = {}
    for name, low in lowered.items():
        arm = program.arms[name]
        own = f"rop_{c_name(name)}_"
        kept, renames = [], {}
        for c in low.cold:
            text = cold_region_inputs(c) + cold_region_text(
                arm, low, c, region_decls(low.decls, c))
            key = "\n".join(line.replace(c.name, "NAME").replace(own, "rop_ARM_")
                            for line in text if "int opcode = " not in line
                            and "// " not in line)
            shared = first.setdefault(key, c.name)
            if shared == c.name:
                kept.append(c)
            else:
                renames[c.name] = shared
        if not renames:
            continue
        low.cold = kept

        def rename(lines: list[str]) -> list[str]:
            for old, new in renames.items():
                lines = [line.replace(f"rop_in_{old} ", f"rop_in_{new} ")
                             .replace(f"rop_in_{old})", f"rop_in_{new})")
                             .replace(f"GOTO({old})", f"GOTO({new})")
                         for line in lines]
            return lines
        low.body = rename(low.body)
        for c in kept:
            c.body = rename(c.body)


def indented(lines: list[str], by: str) -> list[str]:
    return [by + line for line in lines]


def write_left_out(out: TextIO, p: Products) -> None:
    out.write("//\n// Arms left out, and what blocks each:\n")
    for name, why in sorted(p.left_out.items()):
        out.write(f"//   {name}: {why}\n")
    if not p.left_out:
        out.write("//   none\n")
    out.write("\n")


def _low_has_log_case(low: Lowering) -> bool:
    return (any("IR_LOG_CASE" in ln for ln in low.body) or
            any("IR_LOG_CASE" in ln for c in low.cold for ln in c.body))


_FB_CACHE_TOKENS = ("_PyFb", "AttrRecipe", "GlobalRecipe", "CallEntry", "IR_FB")


def _low_reads_feedback(low: Lowering) -> bool:
    return (any(tok in ln for ln in low.body for tok in _FB_CACHE_TOKENS) or
            any(tok in ln for c in low.cold for ln in c.body for tok in _FB_CACHE_TOKENS))


def observing_collapse_map(p: Products) -> dict[str, str]:
    """Map c_name(arm) -> c_name(target) for arms that collapse in the
    observing evaluator (`IR_OBSERVING`):
      1. Observer-gated non-observer arms (already routed to their observer
         in `IR_OBSERVING_TARGETS`, so their own `ir_observe_*` clone is dead).
      2. Slot-class variants (`arm.locals` set), which are semantically
         identical to their base arm (transitively resolved if the base arm
         also collapses).
      3. Specialized miss arms (`miss` in exits, not `observes`, not
         `in_place`, not `inlines`, no `IR_LOG_CASE`) whose family has an
         emitted generic arm: `IR_OBSERVING_TARGETS` dispatches directly to
         the family's generic arm instead of duplicating ~200 cold clones.
    """
    by_arm = emitted_arm_ids(p)
    by_cname = {entry.name: entry for entry in by_arm.values()}
    direct: dict[str, str] = {}
    for arm_key, low in p.lowered.items():
        arm = p.program.arms[arm_key]
        cname = c_name(arm_key)
        entry = by_cname.get(cname)
        if arm.observes:
            continue
        if entry is not None and entry.observer and entry.observer_gates:
            direct[cname] = entry.observer
            continue
        if arm.locals:
            suffix = "_" + arm.locals
            if arm_key.endswith(suffix):
                base_key = arm_key[:-len(suffix)]
                if base_key in p.lowered:
                    direct[cname] = c_name(base_key)
                    continue
        gen_key = p.generic.get(arm.family)
        if gen_key is None or arm_key == gen_key:
            continue
        gen_low = p.lowered.get(gen_key)
        gen_ft = p.lowered_ft.get(gen_key)
        if gen_low is None or _low_has_log_case(gen_low) or (
                gen_ft is not None and _low_has_log_case(gen_ft)):
            continue
        ft = p.lowered_ft.get(arm_key)
        has_log = _low_has_log_case(low) or (ft is not None and _low_has_log_case(ft))
        reads_fb = _low_reads_feedback(low) or (ft is not None and _low_reads_feedback(ft))
        if ("miss" in arm.contract.exits and
                Effect.runs_python in arm.contract.effect_set and
                not arm.in_place and
                not arm.inlines and
                not arm.poly and
                not has_log and
                not reads_fb):
            direct[cname] = c_name(gen_key)
    # Transitively resolve chains (e.g. Add_Int_TLL -> Add_Int -> Add_Generic).
    resolved: dict[str, str] = {}
    for src, dst in direct.items():
        cur = dst
        seen = {src}
        while cur in direct and cur not in seen:
            seen.add(cur)
            cur = direct[cur]
        resolved[src] = cur
    return resolved


_OUTLINE_REF_RE = re.compile(r"IR_OUTLINE(?:_HOT)?_GOTO\(([^)]+)\)")


def observing_needed_regions(p: Products, collapsed: Container[str]) -> set[str]:
    """All outlined region names (`Cold_*` / `Out_*`) transitively referenced
    by arms that remain emitted when `IR_OBSERVING` is set."""
    all_regions: dict[str, list[ColdRegion]] = {}
    for low_map in (p.lowered, p.lowered_ft):
        for low in low_map.values():
            for c in low.cold:
                all_regions.setdefault(c.name, []).append(c)

    needed: set[str] = set()
    work: list[str] = []

    def add_refs(lines: Sequence[str]) -> None:
        for ln in lines:
            for ref in _OUTLINE_REF_RE.findall(ln):
                if ref not in needed:
                    needed.add(ref)
                    work.append(ref)

    for arm_key, low in p.lowered.items():
        if c_name(arm_key) in collapsed:
            continue
        add_refs(low.body)
        ft = p.lowered_ft.get(arm_key)
        if ft is not None:
            add_refs(ft.body)

    while work:
        rname = work.pop()
        for c in all_regions.get(rname, ()):
            add_refs(c.body)
    return needed


def write_cases(out: TextIO, p: Products, sources: list[str]) -> None:
    write_header(__file__, sources, out)
    write_left_out(out, p)
    out.write(MISS_MACRO)
    collapsed = set(observing_collapse_map(p))
    obs_regions = observing_needed_regions(p, collapsed)
    for name, low in p.lowered.items():
        arm = p.program.arms[name]
        ft = p.lowered_ft.get(name)
        arm_collapsed = c_name(name) in collapsed
        if ft is None:
            write_arm(out, arm, low, arm_collapsed, obs_regions)
            continue
        # One lowering per build, each with its own regions (jit.md §3.7)
        out.write("\n#ifdef Py_GIL_DISABLED\n")
        write_arm(out, arm, ft, arm_collapsed, obs_regions)
        out.write("\n#else\n")
        write_arm(out, arm, low, arm_collapsed, obs_regions)
        out.write("\n#endif\n")


def write_arm(out: TextIO, arm: Arm, low: Lowering,
              arm_collapsed: bool = False,
              obs_regions: Container[str] = ()) -> None:
    # The inputs and declarations first: a region may tail-call another
    for c in low.cold:
        text = cold_region_inputs(c) + [f"IR_OUTLINED_FN({c.name});"]
        if c.name not in obs_regions:
            out.write("\n#if !IR_OBSERVING\n" + "\n".join(text) + "\n#endif\n")
        else:
            out.write("\n" + "\n".join(text) + "\n")
    for c in low.cold:
        body = "\n".join(cold_region_text(arm, low, c))
        if c.name not in obs_regions:
            out.write("\n#if !IR_OBSERVING\n" + body + "\n#endif\n")
        else:
            out.write("\n" + body + "\n")
    text = handler_text(arm, low, "            ")
    if arm_collapsed:
        out.write(f"\n#if !IR_OBSERVING\n        TARGET({c_name(arm.name)}) {{\n")
        out.write("\n".join(text) + "\n        }\n#endif\n")
    else:
        out.write(f"\n        TARGET({c_name(arm.name)}) {{\n")
        out.write("\n".join(text) + "\n        }\n")


MISS_MACRO = """\
/* A family with no generic arm cannot miss: no word selects its arms yet. */
#ifndef ROP_NO_GENERIC
#define ROP_NO_GENERIC(FAMILY) \\
    Py_FatalError("register instruction family " #FAMILY " has no generic arm")
#endif
"""


def write_layout_checks(out: TextIO, layouts: Layouts) -> None:
    """Each declared layout field binds its C member (rop_layouts.
    layout_checks): the structs stay hand-written, and the build fails when
    one drifts from its declaration"""
    out.write("/* The C binding of the declared layouts (Python/register_ops/lib/"
              "layouts.rop) */\n")
    for line in rop_layouts.layout_checks(layouts):
        out.write(line + "\n")


def write_constant_checks(out: TextIO, program: Program) -> None:
    """Each `const` with a value in every build equals its C expression"""
    out.write("\n/* The constants with one value in every build (`const ... = N`) */\n")
    for x in program.externs.values():
        if x.kind is RowKind.constant and x.c is not None and x.c.value is not None:
            out.write(f"static_assert(({x.c.symbol}) == {x.c.value},\n"
                      f"              \"const {x.name}: {x.c.symbol} is not "
                      f"{x.c.value}\");\n")


def write_inline_declarations(out: TextIO, p: Products, sources: list[str]) -> None:
    """The declaration of each row declared `inline`, which the C body,
    defined once in the runtime (Python/ceval_call.h, ceval_leaves.h), must match: clang
    takes always_inline only from a declaration before the definition, so
    the definition carries Py_ALWAYS_INLINE and this redeclaration checks
    it (an attribute that comes too late fails the clang build).  Every
    translation unit that runs the arms includes this file, so that each
    inlines the row."""
    write_header(__file__, sources, out)
    out.write("\n")
    write_layout_checks(out, p.program.layouts)
    write_constant_checks(out, p.program)
    out.write("\n/* Rows declared inline: always inlined into every arm that calls them.\n"
              " * Each definition carries Py_ALWAYS_INLINE: clang ignores the attribute\n"
              " * when it only follows the definition, which is an error here. */\n"
              "#ifdef __clang__\n"
              "#pragma clang diagnostic push\n"
              "#pragma clang diagnostic error \"-Wignored-attributes\"\n"
              "#endif\n")
    for x in inline_rows(p.program):
        assert x.c is not None
        try:
            ret, params = c_signature(x, p.program.layouts)
        except Unsupported as e:
            raise GenerateError(str(e)) from e
        sep = "" if ret.endswith("*") else " "
        param_str = ", ".join(params) if params else "void"
        decl = f"static Py_ALWAYS_INLINE {ret}{sep}{x.c.symbol}({param_str});\n"
        if x.build is Build.free_threaded:
            decl = f"#ifdef Py_GIL_DISABLED\n{decl}#endif\n"
        out.write(decl)
    out.write("#ifdef __clang__\n#pragma clang diagnostic pop\n#endif\n")
    write_prototype_checks(out, p.program)


def write_prototype_checks(out: TextIO, program: Program) -> None:
    """For every extern that is not inline, the prototype that the generator
    prints from its declaration, asserted to be the type of its C symbol.  The
    C compiler thus refuses a body whose parameters, qualifiers or result
    differ from the declaration.  An extern whose symbol is a macro, or whose
    signature has no C type, is listed instead."""
    out.write("\n/* The prototype of each extern's C symbol, from its declaration */\n")
    unchecked = []
    for x in program.externs.values():
        if x.kind is RowKind.constant or x.c is None or x.c.inline:
            continue
        if x.c.symbol in rop_eval_table.MACRO_PICKS or x.c.symbol.isupper():
            unchecked.append(f"{x.name}: {x.c.symbol} is a macro")
            continue
        try:
            ret, params = c_signature(x, program.layouts)
        except Unsupported as e:
            unchecked.append(str(e))
            continue
        check = (f"static_assert(__builtin_types_compatible_p(__typeof__(&{x.c.symbol}), "
                 f"{ret} (*)({', '.join(params) or 'void'})),\n"
                 f"              \"extern {x.name}: {x.c.symbol} has another prototype\");\n")
        if x.build is Build.free_threaded:
            check = f"#ifdef Py_GIL_DISABLED\n{check}#endif\n"
        out.write(check)
    if unchecked:
        out.write("/* Externs with no prototype check:\n"
                  + "".join(f" * {u}\n" for u in unchecked) + " */\n")


# The headers that declare the C types of the macros runtime C calls
MACRO_INCLUDES = ("pycore_attr_recipe.h", "pycore_global_recipe.h", "pycore_honesty.h",
                  "pycore_rop_rows.h")


def write_macros(out: TextIO, p: Products, sources: list[str]) -> None:
    """The macros declared `c SYMBOL` as C functions, for the runtime C that
    calls them (the classifiers); the arms expand the macros themselves"""
    write_header(__file__, sources, out)
    out.write("\n#ifndef Py_INTERNAL_ROP_MACROS_H\n#define Py_INTERNAL_ROP_MACROS_H\n\n"
              "#ifndef Py_BUILD_CORE\n#  error \"this header requires Py_BUILD_CORE "
              "define\"\n#endif\n\n")
    for h in MACRO_INCLUDES:
        out.write(f'#include "{h}"\n')
    out.write("\n")
    try:
        lines = macro_functions(p.program)
    except Unsupported as e:
        raise GenerateError(str(e)) from e
    for line in lines:
        out.write(line + "\n")
    out.write("#endif /* !Py_INTERNAL_ROP_MACROS_H */\n")


def binding_modules(p: Products) -> list[str]:
    """The modules that bind functions, in program order"""
    return list(dict.fromkeys(b.module for b in p.program.bound))


def write_bindings(out: TextIO, p: Products, sources: list[str], module: str) -> None:
    """The table of module's bindings (pycore_rop_bind.h), which the module
    registers: a function's name, arity, binding id and adapter, the binding
    macro's C function in pycore_rop_macros.h.  Each module has its own
    header, so that a module's C file includes only its own table."""
    write_header(__file__, sources, out)
    out.write('\n#include "pycore_rop_bind.h"\n#include "pycore_rop_macros.h"\n')
    bound = [b for b in p.program.bound if b.module == module]
    out.write(f"\nstatic _PyRopBinding _PyRop_Bindings_{module}[] = {{\n")
    for b in bound:
        out.write(f'    {{.name = "{b.bind.function}", .arity = {b.arity}, .id = {b.index}, '
                  f".adapter = {{.a{b.arity} = {b.adapter}}}}},\n")
    out.write("};\n")


def write_spans(out: TextIO, p: Products, sources: list[str]) -> None:
    """The wrapper of each extern that takes a value span: the arm passes the
    word's span descriptor, the wrapper gathers the values into an array of
    its own C frame (an arm with one could not tail-call) and calls the extern
    with the array and its count.  Declared for the arms; defined where
    ROP_SPAN_DEFINITIONS is set, in ceval_leaves.c."""
    write_header(__file__, sources, out)
    leaves = [x for x in p.program.externs.values()
              if x.c is not None and span_params(x)]
    declarations, definitions = [], []
    for x in leaves:
        if len(span_params(x)) != 1:
            raise GenerateError(f"{x.name}: an extern takes one value span")
        ret, params = c_signature(x, p.program.layouts, "void *", wrapper=True)
        sig = f"{span_wrapper(x)}({', '.join(f'{t} a{i}' for i, t in enumerate(params))})"
        names = [f"a{i}" for i in range(len(params))]
        kind = value_span(span_params(x)[0].type)
        k = next(i for i, t in enumerate(params) if t == "const _PyRopSpan *")
        count = f"a{k}->count"
        gather = ("_PyEval_rop_take_items" if kind is Handle.O else "_PyEval_rop_borrow_items")
        vals_t = "PyValue" if kind is Handle.O else "PyValueBorrow"
        args = [*names[:k], "vals", f"(Py_ssize_t){count}",
                *names[k + 1:]]
        declarations.append(f"PyAPI_FUNC({ret}) {sig};")
        definitions.append("\n".join([
            f"Py_NO_INLINE {ret}", f"{sig}", "{",
            f"    {vals_t} vals[{count} + 1];", f"    {gather}(a{k}, vals);",
            f"    return {x.c.symbol}({', '.join(args)});", "}"]))
    out.write("\n#ifndef ROP_SPAN_DEFINITIONS\n" + "\n".join(declarations)
              + "\n#else\n\n" + "\n\n".join(definitions) + "\n#endif\n")


def emitted_arm_ids(p: Products) -> dict[int, ir_arms.ArmEntry]:
    "The arms that have a case and a form, by handler id"
    first = first_arm()
    return {first + arm.index: arm for arm in arm_entries(p) if arm.emitted}


def target_name(i: int, by_arm: Mapping[int, ir_arms.ArmEntry], observing: bool,
                collapse_map: Mapping[str, str] = ()) -> str:
    """The function that dispatch of handler id i tail-calls: in the
    observing table an arm of a family whose observer gates runs the
    observer, and collapsed slot-class / specialized miss arms share their
    base or generic observing handler.  An observer that does not gate runs
    where the word's location is observed (_PyIR_ObservingHandler,
    Python/ceval_evaluator.h)."""
    if i in by_arm:
        arm = by_arm[i]
        if observing:
            if arm.observer and arm.observer_gates:
                return arm.observer
            if arm.name in collapse_map:
                return collapse_map[arm.name]
        return arm.name
    if i == IR_OPERANDS_ID:
        return "operand_words"
    if i == IR_SWITCH_ID:
        return "switch_loop"
    return "UNKNOWN_OPCODE"


def layout_order(p: Products, skip: Container[str] = ()) -> list[str]:
    """The arms in the order the evaluator's functions are laid out (the
    functions of a section follow the order of their first declaration,
    Python/ceval_evaluator.h): the arms of the families declared `hot`, less
    their generic arms, which a miss reaches, first; each group in source
    order.  An arm's declared regions (`outline`) follow it: its words run
    them every time."""
    def is_hot(name: str) -> bool:
        fam = p.program.families[p.program.arms[name].family]
        return fam.hot and name != f"{fam.name}.{fam.generic}"

    def with_regions(name: str) -> list[str]:
        return [c_name(name)] + [c.name for c in p.lowered[name].cold if c.hot]
    names = [n for n in p.lowered if c_name(n) not in skip]
    return [f for n in names if is_hot(n) for f in with_regions(n)] + \
           [f for n in names if not is_hot(n) for f in with_regions(n)]


def write_targets(out: TextIO, p: Products, sources: list[str]) -> None:
    """The dispatch targets of the two tables of the tail-calling
    interpreter (Python/ceval_evaluator.h), X(ID, NAME) for every handler
    id: IR_TARGETS(X), the normal table, and IR_OBSERVING_TARGETS(X), the
    observing one (IR_OBSERVING), which sends the words of each family whose
    observer gates to the observer and collapses duplicate specialized arms.
    Dispatch masks the word with IR_HANDLER_MASK, so a table covers every id
    the mask yields."""
    write_header(__file__, sources, out)
    by_arm = emitted_arm_ids(p)
    collapse = observing_collapse_map(p)
    out.write(f"\n#define IR_TARGETS_COUNT {ir_arms.IR_LIMIT}\n")
    out.write("static_assert(IR_TARGETS_COUNT == IR_HANDLER_MASK + 1,\n"
              '              "dispatch covers every id that IR_HANDLER yields");\n')
    for macro, observing in (("IR_TARGETS", False), ("IR_OBSERVING_TARGETS", True)):
        out.write(f"\n#define {macro}(X) \\\n")
        for i in range(ir_arms.IR_LIMIT):
            out.write(f"    X({i}, {target_name(i, by_arm, observing, collapse)}) \\\n")
        out.write("\n")
    out.write("\n#define IR_TARGET_LAYOUT(X) \\\n")
    for name in layout_order(p):
        out.write(f"    X({name}) \\\n")
    out.write("\n")
    out.write("\n#define IR_OBSERVING_TARGET_LAYOUT(X) \\\n")
    for name in layout_order(p, skip=collapse):
        out.write(f"    X({name}) \\\n")
    out.write("\n")
    out.write("\n#define IR_OBSERVING_COLLAPSED_GENERIC(X) \\\n")
    cname_to_key = {c_name(k): k for k in p.program.arms}
    for i in range(ir_arms.IR_LIMIT):
        if i in by_arm and by_arm[i].name in collapse:
            # Record only arms collapsed to their family's generic arm (not
            # observer-gated arms or slot-class variants sharing a specialized
            # base arm).
            arm = by_arm[i]
            if arm.observer and arm.observer_gates:
                continue
            gen_key = p.generic.get(p.program.arms[cname_to_key[arm.name]].family)
            if gen_key is not None and collapse[arm.name] == c_name(gen_key):
                out.write(f"    X({i}, {handler(gen_key)}) \\\n")
    out.write("\n")


def completion_name(arm: str) -> str:
    return f"_PyRop_Complete_{c_name(arm)}"


def write_completions(out: TextIO, p: Products, sources: list[str]) -> None:
    """Each completion arm as a function returning a status (_PyIR_RAISED,
    _PyIR_BRANCH or _PyIR_REDIRECT, bound in Python/ceval_steps.c), which the
    gen_return routine calls in the consumer's frame with the child's value,
    and the tables from every handler of a family that has one to its
    completion, the normal evaluator's and the observing evaluator's,
    which runs the family's observed completion.  The
    consumer word's handler is read when the child returns, so a word
    respecialized or instrumented meanwhile completes as it now is."""
    write_header(__file__, sources, out)
    if not p.completions:
        return
    for name, low in p.completions.items():
        arm = p.program.completions[name]
        (param,) = arm.graph.blocks[0].params
        out.write(f"\nstatic Py_NO_INLINE int\n{completion_name(name)}(\n"
                  "    PyThreadState *tstate, _PyInterpreterFrame *frame, _PyIRWord *site,\n"
                  "    PyValue ir_value)\n{\n"
                  "    _PyIRWord ir_word = *site;\n")
        lines = [f"// {name} (completion at {arm.completion})",
                 "int opcode = IR_HANDLER(ir_word);", "(void)opcode;",
                 "_PyIRWord *const this_instr = site;", "(void)this_instr;",
                 *low.decls, f"{param.name} = ir_value;", *low.body]
        out.write("\n".join("    " + line if line else line for line in lines) + "\n}\n")
    out.write("\ntypedef int (*_PyRopCompletion)(PyThreadState *, _PyInterpreterFrame *,\n"
              "                                 _PyIRWord *, PyValue);\n\n"
              "const _PyRopCompletion _PyRop_Completions[ROP_NUM_HANDLERS] = {\n")
    for handler_name, arm in completion_table(p, observing=False):
        out.write(f"    [{handler_name} - ROP_FIRST_HANDLER] = {completion_name(arm)},\n")
    out.write("};\n\n/* The completions of the observing evaluator */\n"
              "const _PyRopCompletion _PyRop_ObservingCompletions[ROP_NUM_HANDLERS] = {\n")
    for handler_name, arm in completion_table(p, observing=True):
        out.write(f"    [{handler_name} - ROP_FIRST_HANDLER] = {completion_name(arm)},\n")
    out.write("};\n")


def completion_table(p: Products, observing: bool) -> list[tuple[str, str]]:
    """(handler, completion arm) for every handler of a family with an
    emitted completion: in the observing evaluator, the family's observed
    completion where it has one"""
    prog = p.program
    table = []
    for name, arm in prog.arms.items():
        plain = rop_check.completion_of(prog, arm.family)
        if plain is None or plain.name not in p.completions:
            continue
        observed = rop_check.completion_of(prog, arm.family, observes=True)
        if observed is None or observed.name not in p.completions:
            observed = plain
        runs_observer = arm.observes or (observing and observed_by(prog, name) is not None)
        table.append((handler(name), (observed if runs_observer else plain).name))
    return table


HEAD_FIELDS = {Slot.A: 0, Slot.B: 1, Slot.C: 2, Slot.D: 3}
EFFECT_FLAGS = {
    Effect.runs_python: ("_PyIR_ESCAPES", "_PyIR_RUNS_PYTHON"),
    Effect.polls: ("_PyIR_POLLS",),
    Effect.switches_frame: ("_PyIR_PUSHES_FRAME",),
}
EFFECT_ORDER = ("_PyIR_RAISES", "_PyIR_ESCAPES", "_PyIR_RUNS_PYTHON", "_PyIR_DEOPTS",
                "_PyIR_PUSHES_FRAME", "_PyIR_POLLS", "_PyIR_SPECIALIZES")
LOC_NAMES = {Slot.A: "_PyIR_LOC_A", Slot.B: "_PyIR_LOC_B", Slot.C: "_PyIR_LOC_C",
             Slot.D: "_PyIR_LOC_D"}


# The layout of an argument descriptor (Args) by family: a CallKw word's last
# operand is the constant tuple of the names, a CallEx word has no self
# operand
ARGS_OPERANDS = {"CallKw": "_PyIR_OPERANDS_KW",
                 "CallEx": "_PyIR_OPERANDS_EX"}


def arm_format(program: Program, arm: Arm) -> ir_arms.ArmFormat:
    """The fields of the arm's _PyIRFormat row.  Which homes a word reads and
    defines come from the family's derived encoding: a Src operand is an
    input and a Dst operand the destination.  The format says nothing of
    stack positions; the translator derives its row of the arm from it
    (Python/regcfg.c, _PyRegCfg_ArmFormat)."""
    fam = program.families[arm.family]
    enc = program.encodings[arm.family]
    params = {x.name: x for x in fam.params}
    # A Local operand that one of the family's points defines is the word's
    # written home, as a Dst is (DELETE_FAST publishes null into its local)
    defined = {d for pt in program.points.values() if pt.family == arm.family
               for d in pt.defs}
    roles = ["_PyIR_ROLE_NONE"] * 4
    imm = fb = "_PyIR_LOC_NONE"
    fb_schema = None
    # ninputs counts the homes the word reads, nsrc its SRC fields
    ninputs = nsrc = writes = 0
    # A home group (a loop's pair, a delegation's window) takes one GROUP
    # field.  A word that defines the group (Out<G>) has GROUP_OUT; one that
    # keeps the receiver steps the group in place; else it spends the parts
    pair_writes = 0
    group_out = False
    window = False
    send_window = False
    has_target = has_args = has_span = False
    target = "_PyIR_LOC_NONE"
    for slot in enc.elements:
        roles[HEAD_FIELDS[slot]] = "_PyIR_ROLE_ELEMENT"
    for pl in enc.placements:
        if pl.kind is FieldKind.flag:
            # A flag of the handler field: no field of the format
            continue
        param = params[pl.operand]
        inner = param.type.arg if isinstance(param.type, WrapType) else param.type
        is_args = isinstance(inner, HandleType) and inner.handle is Handle.Args
        has_args |= is_args
        if pl.kind is FieldKind.vector and is_args:
            # An argument vector's count field is an immediate of the head
            if pl.slots and pl.slots[0] in HEAD_FIELDS:
                roles[HEAD_FIELDS[pl.slots[0]]] = "_PyIR_ROLE_IMM"
                if imm == "_PyIR_LOC_NONE":
                    imm = LOC_NAMES[pl.slots[0]]
            continue
        in_head = bool(pl.slots) and pl.slots[0] in HEAD_FIELDS
        role = "_PyIR_ROLE_IMM"
        if pl.kind is FieldKind.vector:
            role = "_PyIR_ROLE_COUNT"
            has_span = True
        elif pl.kind is FieldKind.home:
            kind, _ = operand_role(param)
            if kind == "SRC":
                role = f"_PyIR_ROLE_SRC + {nsrc}"
                nsrc += 1
                ninputs += 1
            elif kind == "DST" or (kind == "LOCAL" and pl.operand in defined):
                role = "_PyIR_ROLE_DST"
                writes += 1
            elif kind in ("CELL", "FREE"):
                role = "_PyIR_ROLE_CELL"
            elif kind == "SENDWINDOW":
                # SEND's shape: the window (receiver, cursor, sent value) is
                # read and rewritten in place, the yielded value goes two
                # homes above its base, and the receiver passes through
                role = "_PyIR_ROLE_GROUP"
                window = True
                send_window = True
            elif kind == "ITERPAIR":
                pair = pl.operand
                role = "_PyIR_ROLE_GROUP"
                if rop_check.is_out(param.type):
                    group_out = True
                    pair_writes = 2
                elif any(f"{pair}.receiver" in pt.keep
                         for pt in program.points.values()
                         if pt.family == arm.family):
                    window = True
                else:
                    ninputs += 2
            else:
                role = "_PyIR_ROLE_NONE"
        elif pl.kind is FieldKind.feedback:
            role = "_PyIR_ROLE_FB"
            fb_schema = param.type.schema.value
            if fb_schema in ("Truth", "Unpack", "Super"):
                # Truth, unpack and super sites share the unary entry
                fb_schema = "Unary"
            elif fb_schema == "Item":
                # The item families keep the entry of BINARY_OP and STORE_SUBSCR
                fb_schema = "Binary"
            elif fb_schema == "Iter":
                fb_schema = "Unary"
        elif pl.kind is FieldKind.target:
            has_target = True
            target = ("_PyIR_LOC_ABC" if len(pl.slots) == 3 else
                      "_PyIR_LOC_AB" if len(pl.slots) == 2 else
                      LOC_NAMES[pl.slots[0]])
        if not in_head:
            continue
        first = pl.slots[0]
        roles[HEAD_FIELDS[first]] = role
        if pl.kind is FieldKind.target:
            for slot in pl.slots:
                roles[HEAD_FIELDS[slot]] = role
            # The assembler writes the distance into the target's fields
            continue
        if pl.kind is FieldKind.feedback:
            fb = LOC_NAMES[first]
        elif role == "_PyIR_ROLE_IMM" and imm == "_PyIR_LOC_NONE":
            both = [s.name for s in pl.slots]
            imm = ("_PyIR_LOC_CD" if both == ["C", "D"] else
                   "_PyIR_LOC_BC" if both == ["B", "C"] else
                   "_PyIR_LOC_AB" if both == ["A", "B"] else LOC_NAMES.get(first, imm))
    branch_events = bool({"BRANCH_LEFT", "BRANCH_RIGHT", "JUMP"} & {e.value for e in fam.events})
    exits = set(rop_check.arm_exits(arm))
    effects = {"_PyIR_RAISES"} if exits & {"raise", "unwind"} else set()
    for e in arm.contract.effect_set:
        effects.update(EFFECT_FLAGS.get(e, ()))
    if "miss" in exits:
        effects.add("_PyIR_DEOPTS")
    if "enter" in exits:
        effects.add("_PyIR_PUSHES_FRAME")
    if "yield" in exits:
        # A yield suspends this frame; unlike a call it leaves no child
        # frame in the scratch tail above its window, so the jump analysis
        # must not treat that tail as overwritten
        effects.discard("_PyIR_PUSHES_FRAME")
    if is_generic(program, arm) and "again" in fam.exits:
        effects.add("_PyIR_SPECIALIZES")
    flags = ["_PyIR_VALID"]
    if group_out:
        flags.append("_PyIR_GROUP_OUT")
    if any(p.name in fam.vacant and (isinstance(p.type, WrapType) and p.type.wrap == Wrap.Span) for p in fam.params):
        flags.append("_PyIR_VACANT_SPAN")
    if "_PyIR_RUNS_PYTHON" in effects:
        flags.append("_PyIR_RUNS_CODE")
    if has_target:
        flags.append("_PyIR_FORWARD")
        if not exits & {"next", "branch"}:
            flags.append("_PyIR_JUMP_ALWAYS")
        if not set(fam.exits) & {"branch", "jump"}:
            # No exit of the family goes to the target: the word names it for
            # sys.monitoring
            flags.append("_PyIR_NAMES_TARGET")
    # The edges that publish before their callbacks: a loop step's two (its
    # item is the body's input, its exhaustion completes), a delegation's
    # completion, and both edges of a branch that fires branch events
    committed = (0b10 if send_window else
                 0b11 if window or branch_events else 0)
    homes = word_homes(program, arm.family, enc, params)
    touches_homes = bool(writes or pair_writes or window or
                         {e.name for e in arm.contract.effect_set} & HOME_EFFECTS)
    return ir_arms.ArmFormat(
        flags=tuple(flags), effects=tuple(e for e in EFFECT_ORDER if e in effects),
        roles=tuple(roles), imm=imm, fb=fb, fb_schema=fb_schema,
        operands=(ARGS_OPERANDS.get(fam.name, "_PyIR_OPERANDS_CALL") if has_args else
                  "_PyIR_OPERANDS_SPANS" if has_span else "_PyIR_OPERANDS_NONE"),
        fixed_words=0 if has_args else enc.words,
        transfer=arm_transfer(exits, ninputs, arm.family, touches_homes),
        target=target, committed=committed, **homes)


# The exits that end the word abnormally: they carry no normal-edge contract
ABNORMAL_EXITS = frozenset({"raise", "unwind", "redirect"})


# Effects of an arm that may change what its homes hold
HOME_EFFECTS = frozenset({"writes", "releases", "allocates"})


def arm_transfer(exits: set[str], ninputs: int, family: str, touches_homes: bool) -> str:
    """The normal-edge ownership contract (_PyIR_TRANSFER_*) that an arm's
    declared exits give.  An arm whose every normal exit leaves the frame
    (return, exit) takes its one input with it: EXIT.  The other contracts
    name homes that exits alone do not, and stay UNKNOWN."""
    normal = exits - ABNORMAL_EXITS
    if normal and normal <= {"return", "exit"} and ninputs == 1:
        return "_PyIR_TRANSFER_EXIT"
    # A word with no operand that touches no home leaves every owner as it was
    if not ninputs and not touches_homes and normal <= {"next", "jump"}:
        return "_PyIR_TRANSFER_PRESERVE"
    # BranchNone tests its value and retires it on both edges
    if family == "BranchNone":
        return "_PyIR_TRANSFER_RETIRE"
    # Start writes the frame's image, the constant and free-variable slots
    # below the temporaries: every temporary stays as it was
    if family == "Start" and normal <= {"next", "jump"}:
        return "_PyIR_TRANSFER_PRESERVE"
    return "_PyIR_TRANSFER_UNKNOWN"


# Home states: what a family's word leaves in each of its homes on each
# normal edge, from the points its arms publish there

# Home h of a word: field h (A..D) for h < 4, part h - 3 of its group after
HOME_FIELDS = 4
HOME_CODES = {"PRESERVE": 0, "VACATE": 1, "DEFINE": 2, "UNKNOWN": 3}

class HomeState(enum.Enum):
    """A home after a normal edge (_PyIR_HOME_*)"""
    PRESERVE = "PRESERVE"   # untouched, or read and kept with its owner
    VACATE = "VACATE"       # its owner retired; the home is left empty
    DEFINE = "DEFINE"       # holds a value the word published
    UNKNOWN = "UNKNOWN"     # the arms leave it differently


@dataclass(frozen=True, slots=True)
class FamilyHomes:
    """The homes a family's word names, in declaration order with a home
    group as its projections; those it reads, those that may be vacant when
    it starts, the group's width and whether it is Out<G>, and the state of
    each home after the fall-through (edges[0]) and taken (edges[1]) edges"""
    homes: tuple[str, ...]
    read: frozenset[str]
    vacant: frozenset[str]
    group: int
    out: bool
    edges: tuple[Mapping[str, HomeState], Mapping[str, HomeState]]
    # bit e: an arm, observed wrapper or completion of the family takes edge e
    normal: int = 0


def point_states(program: Program, operands: Mapping[str, object],
                 homes: tuple[str, ...], name: str | None) -> dict[str, HomeState]:
    """The homes as point `name` leaves them: a def is defined (spent or
    not), a spent source vacated, the rest preserved.  No point: no publish,
    every home preserved."""
    p = program.points.get(name or "")
    if p is None:
        return {h: HomeState.PRESERVE for h in homes}
    defs = {h for n in p.defs for h in rop_check.expand_group(n, operands)}
    spent = {h for n in p.spent for h in rop_check.expand_group(n, operands)}
    return {h: HomeState.DEFINE if h in defs else
            HomeState.VACATE if h in spent else HomeState.PRESERVE for h in homes}


def family_homes(program: Program, family: str) -> FamilyHomes:
    """The family's homes and their states on each edge: the meet, over
    its arms, observed wrapper and completions, of the point in force at
    each normal exit (rop_verify records them and checks the homes against
    them).  Arms that agree give their state; arms that differ, UNKNOWN.
    An edge no arm takes leaves every home preserved."""
    fam = program.families[family]
    operands = {p.name: p.type for p in fam.params}
    homes: list[str] = []
    read: set[str] = set()
    group, out = 0, False
    for p in fam.params:
        parts = rop_check.group_parts(p.type)
        if parts:
            names = rop_check.expand_group(p.name, operands)
            group, out = len(parts), rop_check.is_out(p.type)
            homes += names
            if not out:
                read.update(names)
        elif rop_check.field_kind(p.type) is FieldKind.home:
            homes.append(p.name)
            if rop_check.is_source(p.type):
                read.add(p.name)
    arms = [a.name for a in (*program.arms.values(), *program.completions.values())
            if a.family == family]
    edges = []
    normal = 0
    for edge in (rop_verify.EDGE_NEXT, rop_verify.EDGE_TAKEN):
        if any(e == edge for a in arms for e, _ in program.exit_points.get(a, ())):
            normal |= 1 << edge
        seen: dict[str, set[HomeState]] = {h: set() for h in homes}
        for name in sorted({pt for a in arms for e, pt in program.exit_points.get(a, ())
                            if e == edge}, key=lambda n: n or ""):
            for h, s in point_states(program, operands, tuple(homes), name).items():
                seen[h].add(s)
        edges.append({h: (next(iter(s)) if len(s) == 1 else
                          HomeState.PRESERVE if not s else HomeState.UNKNOWN)
                      for h, s in seen.items()})
    return FamilyHomes(tuple(homes), frozenset(read),
                       frozenset(rop_check.vacant_homes(fam)), group, out,
                       (edges[0], edges[1]), normal)


def word_homes(program: Program, family: str, enc: Encoding,
               params: Mapping[str, Param]) -> dict[str, int]:
    """The ArmFormat home fields of the family's words: family_homes laid
    out by the fields its encoding gives each home operand"""
    fh = family_homes(program, family)
    index: dict[str, int] = {}
    for pl in enc.placements:
        if pl.kind is not FieldKind.home:
            continue
        if not pl.slots or pl.slots[0] not in HEAD_FIELDS:
            raise GenerateError(f"{family}: home operand {pl.operand} is not in a "
                                "field of the head")
        field = HEAD_FIELDS[pl.slots[0]]
        parts = rop_check.group_parts(params[pl.operand].type)
        if parts:
            names = rop_check.expand_group(pl.operand, {pl.operand: params[pl.operand].type})
            index[names[0]] = field
            for i, name in enumerate(names[1:]):
                index[name] = HOME_FIELDS + i
        else:
            index[pl.operand] = field
    assert set(index) == set(fh.homes), (family, index, fh.homes)
    edges = sum(HOME_CODES[state.value] << 2 * (6 * e + index[h])
                for e, states in enumerate(fh.edges) for h, state in states.items())
    return {"group": fh.group, "normal": fh.normal,
            "vacant": sum(1 << index[h] for h in fh.vacant), "edges": edges}


def observer(program: Program, family: str) -> str | None:
    """The family's observer arm (the arm that `observes`), if it has one:
    the observing evaluator runs it for every word of the family."""
    arm = rop_check.observer_of(program.arms.values(), family)
    return None if arm is None else arm.name


def observed_by(program: Program, name: str) -> str | None:
    """The arm that the observing evaluator runs for the words of arm
    `name`: its family's observer, or None for the arm itself (an arm of a
    family without events, a trailing jump, an arm of the evaluator's entry
    frame, which runs no code, or the observer).  The observer runs where
    the word's location is observed, or for every word if it gates."""
    arm = program.arms[name]
    if (not program.families[arm.family].events or arm.trailing
            or Select.entry_frame in arm.select):
        return None
    runs = observer(program, arm.family)
    return None if runs == name else runs


# The ArmFormat fields that say where a word's operands are: an observer
# reads the word of any arm of its family with its own view of them
LAYOUT_FIELDS = ("roles", "imm", "fb", "fb_schema", "operands", "fixed_words",
                 "target", "group", "vacant")


def check_observer_layouts(program: Program) -> None:
    """Every arm that its family's observer runs for has the observer's
    operand layout: the observer decodes the word as its own."""
    for name in program.arms:
        runs = observed_by(program, name)
        if runs is None:
            continue
        mine = arm_format(program, program.arms[name])
        theirs = arm_format(program, program.arms[runs])
        diff = [f for f in LAYOUT_FIELDS if getattr(mine, f) != getattr(theirs, f)]
        if diff:
            raise GenerateError(f"{name}: the observer {runs} reads its words with "
                                f"another layout ({', '.join(diff)})")


def arm_entries(p: Products) -> list[ir_arms.ArmEntry]:
    """Every arm, in handler order, for the per-handler tables.  The
    targets list the emitted ones after the word kinds."""
    entries = []
    for name, arm in p.program.arms.items():
        fam = p.program.families[arm.family]
        runs = observed_by(p.program, name)
        entries.append(ir_arms.ArmEntry(
            c_name(name), p.numbers[name],
            name,
            () if arm.trailing else tuple(e.value for e in fam.events),
            "again" in fam.exits, is_generic(p.program, arm),
            arm_format(p.program, arm), None if runs is None else c_name(runs),
            name in p.lowered, arm.trailing,
            runs is not None and p.program.arms[runs].gates,
            c_name(name[:-len(arm.locals) - 1]) if arm.locals is not None else None,
            (tuple(c_name(n) for n in p.program.locals_sets[name].row())
             if name in p.program.locals_sets else None)))
    return entries


def load_arm_entries(paths: list[Path] | None = None) -> list[ir_arms.ArmEntry]:
    program = rop_verify.load(paths or source_files())
    if program.diagnostics:
        raise GenerateError("\n".join(str(d) for d in program.diagnostics))
    return arm_entries(lower_all(program, number_arms(program)))


# Metadata

HOME_ROLES = {Handle.Src: "SRC", Handle.Dst: "DST", Handle.Local: "LOCAL",
              Handle.Cell: "CELL", Handle.Free: "FREE", Handle.IterPair: "ITERPAIR",
              Handle.SendWindow: "SENDWINDOW"}


def operand_role(param: Param) -> tuple[str, bool]:
    """The role of a home operand and whether it is optional"""
    t, optional = param.type, False
    if isinstance(t, WrapType):
        # Out<G> is the group, defined rather than read; not optional
        t, optional = t.arg, t.wrap is not Wrap.Out
    if isinstance(t, HandleType):
        return HOME_ROLES.get(t.handle, "NONE"), optional
    return "NONE", optional


def write_encodings(out: TextIO, p: Products) -> None:
    prog = p.program
    families = sorted(prog.families)
    for f in families:
        enc = prog.encodings[f]
        params = {x.name: x for x in prog.families[f].params}
        for pl in enc.placements:
            if pl.shared:
                # The translator builds the word's immediate with these
                out.write(f"#define ROP_PACK_{f}_{pl.operand}(v) "
                          f"((uint32_t)(v) << {pl.shift})\n")
        out.write(f"static const _PyRopOperand _PyRop_Operands_{f}[] = {{\n")
        for pl in enc.placements:
            role, optional = operand_role(params[pl.operand])
            slots = pl.slots
            offset = slots[0].offset + pl.shift if slots else pl.shift
            flag = (f"IR_F_LOCAL_{slots[0].name}" if pl.kind is FieldKind.home
                    and slots and slots[0].word == 0 else "0")
            out.write(f'    {{"{pl.operand}", ROP_FIELD_{pl.kind.name.upper()}, '
                      f'ROP_ROLE_{role}, {int(optional)}, {pl.bits if slots else 0}, '
                      f'{offset}, {flag}}},  /* {type_text(params[pl.operand].type)} */\n')
        if not enc.placements:
            out.write("    {NULL},\n")
        out.write("};\n")
    out.write(f"\nstatic const _PyRopFamily _PyRop_Families[ROP_NUM_FAMILIES] = {{\n")
    for f in families:
        enc = prog.encodings[f]
        generic = p.generic.get(f)
        generic_h = handler(generic) if generic else "-1"
        out.write(f'    [ROP_FAMILY_{f}] = {{"{f}", {len(enc.placements)}, {enc.words}, '
                  f'{generic_h}, _PyRop_Operands_{f}}},\n')
    out.write("};\n\n")
    enums = sorted(prog.enums.values(), key=lambda e: e.name)
    out.write("/* The declared enums: each member's number is its declaration order,\n"
              " * which the words' immediates carry */\n")
    for e in enums:
        names = ", ".join(f"{enum_c_name(e.name, m)} = {i}" for i, m in enumerate(e.members))
        out.write(f"enum {{ {names} }};\n")
    for e in enums:
        members = ", ".join(f'"{m}"' for m in e.members)
        out.write(f"static const char *const _PyRop_EnumMembers_{e.name}[] = "
                  f"{{{members}, NULL}};\n")
    out.write("\nstatic const _PyRopEnum _PyRop_Enums[] = {\n")
    for e in enums:
        out.write(f'    {{"{e.name}", _PyRop_EnumMembers_{e.name}}},\n')
    out.write("    {NULL, NULL},\n};\n\n")


def operand_mask(names: tuple[str, ...], operands: list[str]) -> str:
    """The point's operand bits; a projection g.p sets its group's bit"""
    bits = dict.fromkeys(operands.index(n.partition(".")[0]) for n in names)
    return " | ".join(f"(1 << {b})" for b in bits) or "0"


def list_count_c(prog: Program, family: str, operand: str) -> str:
    """The C expression of a list operand's length in `word`: the operands
    of an Args after its self slot, or a span's count field"""
    fam = prog.families[family]
    if rop_check.is_args(next(q.type for q in fam.params if q.name == operand)):
        return "(_PyIR_CallSlotOperands(word) - _PyIR_CallHasSelf(word))"
    slots = next(q for q in prog.encodings[family].placements if q.operand == operand).slots
    if len(slots) != 1 or slots[0].word != 0:
        raise RuntimeError(f"{family}.{operand}: a span's count outside the head")
    return f"IR_{slots[0].name}(word)"


def write_admission(out: TextIO, prog: Program) -> None:
    """_PyRop_ArmAdmits: whether a word's lists have the lengths that an
    arm's signature declares (`args: [obj: Src]`).  The install row refuses
    a candidate the word does not admit, and the classifiers ask it where
    they choose between a fixed-length arm and a general one."""
    out.write("\n/* Whether word's lists have the lengths that handler's arm declares\n"
              " * (its signature); an arm that refines no list admits every word */\n"
              "static inline bool\n_PyRop_ArmAdmits(int handler, _PyIRWord word)\n{\n"
              "    switch (handler) {\n")
    cases: dict[str, list[str]] = {}
    for name, arm in prog.arms.items():
        lengths = rop_check.refined_lists(arm)
        if not lengths:
            continue
        test = " && ".join(f"{list_count_c(prog, arm.family, n)} == {k}"
                           for n, k in lengths.items())
        cases.setdefault(test, []).append(name)
    for test, names in cases.items():
        for name in names:
            out.write(f"        case {handler(name)}:\n")
        out.write(f"            return {test};\n")
    out.write("        default:\n            return true;\n    }\n}\n")


def write_metadata(out: TextIO, p: Products, sources: list[str]) -> None:
    prog = p.program
    write_header(__file__, sources, out)
    families = sorted(prog.families)
    out.write("\n#ifndef Py_INTERNAL_ROP_METADATA_H\n#define Py_INTERNAL_ROP_METADATA_H\n")
    out.write('\n#include "ir_handler_ids.h"     // IR_FIRST_ARM\n#include "pycore_ir.h"          // IR_F_LOCAL_A\n')
    out.write("\n/* The arms' handler ids follow the word kinds, in definition order */\n")
    out.write("#define ROP_FIRST_HANDLER IR_FIRST_ARM\n")
    out.write(f"#define ROP_NUM_HANDLERS {len(prog.arms)}\n")
    out.write('static_assert(ROP_FIRST_HANDLER + ROP_NUM_HANDLERS <= 512,\n'
              '              "the arms\' handler ids fit the handler field");\n')
    out.write(f"#define ROP_NUM_FAMILIES {len(families)}\n")
    out.write(f"#define ROP_NUM_ARMS {len(prog.arms)}\n")
    out.write("/* The module files' bindings (rop_bind): each has a trace template */\n")
    out.write(f"#define ROP_NUM_BINDINGS {len(prog.bound)}\n")
    out.write("/* Maximum inline span length staged on the stack when a displaced value\n"
              " * deallocates mid-publish without an immutable staging tuple\n"
              " * (_PyRop_PublishItemsSequential()). */\n")
    out.write("#define _PY_ROP_PARK 16\n")
    out.write("static_assert(ROP_FIRST_HANDLER + ROP_NUM_HANDLERS == IR_NUM_HANDLERS,\n"
              '              "the handler count is the word kinds and the arms");\n\n')
    out.write("/* Family numbers, in name order */\nenum {\n")
    for i, f in enumerate(families):
        out.write(f"    ROP_FAMILY_{f} = {i},\n")
    out.write("};\n\n/* Handler numbers of the arms */\n")
    for name in prog.arms:
        out.write(f"#define {handler(name)} (ROP_FIRST_HANDLER + {p.numbers[name]})\n")
    out.write("\n/* The translator's CFG holds stack opcodes below 256 in its ops, so an op\n"
              " * that names an arm is tagged: ROP_OP_<arm> is ROP_CFG_BASE plus the arm's\n"
              " * handler offset, and ROP_CFG_HANDLER() takes it back to the handler id */\n")
    out.write("#define ROP_CFG_BASE 1024\n")
    out.write("static_assert(ROP_CFG_BASE >= IR_HANDLER_ONLY_BASE(IR_NUM_HANDLERS),\n"
              "              \"CFG arm numbers overlap handler-only bases\");\n")
    out.write("#define ROP_CFG_IS_ARM(op) ((op) >= ROP_CFG_BASE)\n")
    out.write("#define ROP_CFG_HANDLER(op) ((op) - ROP_CFG_BASE + ROP_FIRST_HANDLER)\n")
    for name in prog.arms:
        out.write(f"#define ROP_OP_{c_name(name)} (ROP_CFG_BASE + {p.numbers[name]})\n")
    out.write("\n/* ROP_ARM(name) is the arm's handler id; the translator's CFG files\n"
              " * (regcfg*.c, ir_assemble.c) redefine it as the tagged ROP_OP_<name> */\n")
    out.write("#ifndef ROP_ARM\n#define ROP_ARM(name) ROP_HANDLER_##name\n#endif\n")
    out.write("\n/* The arm of a statically selected family that each selection admits\n"
              " * (its `select`): ROP_SELECT_<Family>_<member>... */\n")
    for name, arm in prog.arms.items():
        if arm.select:
            members = "_".join(m.value for m in arm.select)
            out.write(f"#define ROP_SELECT_{arm.family}_{members} ROP_ARM({c_name(name)})\n")
    write_member_tables(out, prog)
    write_admission(out, prog)
    out.write("\n/* Error checkpoint numbers of the points (PROCESS_ERROR_AT) */\n")
    for name, k in p.points.items():
        out.write(f"#define ROP_POINT_{c_name(name)} {k}\n")
    out.write("""
/* How a family's operands sit in its words (Program.encodings): the field
 * kind, the role of a home, the bit offset in the 64-bit-per-word image of
 * the head and operand words, the width and, for a home in the head, the
 * word flag that says it names a local.  A vector follows in the payload. */
enum { ROP_FIELD_HOME, ROP_FIELD_IMM, ROP_FIELD_NAME, ROP_FIELD_CONST,
       ROP_FIELD_FEEDBACK, ROP_FIELD_TARGET, ROP_FIELD_VECTOR,
       ROP_FIELD_FLAG };
enum { ROP_ROLE_NONE, ROP_ROLE_SRC, ROP_ROLE_DST, ROP_ROLE_LOCAL, ROP_ROLE_CELL,
       ROP_ROLE_FREE, ROP_ROLE_ITERPAIR, ROP_ROLE_SENDWINDOW };

typedef struct {
    const char *name;
    uint8_t kind, role;
    uint8_t optional;        /* Maybe<...>: a sentinel field value means absent */
    uint8_t bits;
    uint16_t offset;
    uint32_t local_flag;
} _PyRopOperand;

typedef struct {
    const char *name;
    uint8_t noperands;
    uint8_t words;           /* operand words after the head, vectors aside */
    int16_t generic;         /* handler id of the family's generic arm, or -1 */
    const _PyRopOperand *operands;
} _PyRopFamily;

/* A declared enum: its members in declaration order, which are the numbers
 * the handlers use for the enum's names */
typedef struct {
    const char *name;
    const char *const *members;     /* NULL-terminated */
} _PyRopEnum;

typedef struct {
    const char *name;
    uint16_t handler;
    uint8_t family;
    uint8_t emitted;        /* the arm has a case in the interpreter */
    uint8_t inlines;        /* the trace compiler inlines its callee (`inlines`) */
    uint8_t in_place;       /* enters a Python frame in place (`in_place`) */
    uint8_t poly;           /* reads the site's poly table (`poly`) */
} _PyRopArm;

typedef struct {
    const char *name;
    uint8_t family;
    uint8_t checkpoint;
    uint8_t frame, pc, exc;      /* the roles, as indexes of the catalogs */
    /* Operands of the family, by position in its parameter list */
    uint16_t keep, spent, defs;
} _PyRopPoint;

""")
    write_encodings(out, p)
    out.write("static const _PyRopArm _PyRop_Arms[ROP_NUM_ARMS] = {\n")
    for name in prog.arms:
        arm = prog.arms[name]
        out.write(f'    {{"{name}", {handler(name)}, ROP_FAMILY_{arm.family}, '
                  f'{int(name in p.lowered)}, {int(arm.inlines)}, {int(arm.in_place)}, '
                  f'{int(arm.poly)}}},\n')
    out.write("};\n\n")
    write_arm_effects(out, p)
    write_arm_log(out, p)
    out.write(f"static const _PyRopPoint _PyRop_Points[{len(p.points)}] = {{\n")
    for name, k in p.points.items():
        pt = prog.points[name]
        operands = [x.name for x in prog.families[pt.family].params]
        out.write(
            f'    {{"{name}", ROP_FAMILY_{pt.family}, {k}, {list(type(pt.frame)).index(pt.frame)}, '
            f'{list(type(pt.pc)).index(pt.pc)}, {list(type(pt.exc)).index(pt.exc)}, '
            f'{operand_mask(pt.keep, operands)}, {operand_mask(pt.spent, operands)}, '
            f'{operand_mask(pt.defs, operands)}}},\n')
    out.write("};\n\n")
    write_selectors(out, prog)
    write_chain_roles(out, prog)
    out.write("#endif\n")


def write_arm_effects(out: TextIO, p: Products) -> None:
    """Generated per-arm effect, purity, control-flow, and branch-sense flags
    derived directly from each .rop arm's contract, exits, and enum member sets,
    plus the RegCFG pure-catch scanner declaration."""
    prog = p.program
    bif_base: set[str] = set()
    bt_fam = prog.families.get("BranchTruth")
    if bt_fam is not None and bt_fam.generic:
        bif_base.add(f"BranchTruth.{bt_fam.generic}")
    for ms in prog.member_sets.values():
        if ms.family == "BranchTruth" and ms.enum == "BranchMode":
            a = ms.arm_of("BRANCH_IF_FALSE")
            if a is not None:
                bif_base.add(a)
    bif_all = set(bif_base)
    for name, arm in prog.arms.items():
        if arm.locals is not None and name[:-len(arm.locals) - 1] in bif_base:
            bif_all.add(name)

    out.write("""/* Generated per-arm effect/purity/control-flow/branch-sense flags
 * (derived from Python/register_ops .rop contracts, exits, and member sets). */
#define _PyROP_ARM_EFF_READS           (1u << 0)
#define _PyROP_ARM_EFF_WRITES_FRAME    (1u << 1)
#define _PyROP_ARM_EFF_WRITES_HEAP     (1u << 2)
#define _PyROP_ARM_EFF_RUNS_PYTHON     (1u << 3)
#define _PyROP_ARM_EFF_ALLOCATES       (1u << 4)
#define _PyROP_ARM_EFF_RAISES          (1u << 5)
#define _PyROP_ARM_EFF_SWITCHES_FRAME  (1u << 6)
#define _PyROP_ARM_EFF_POLLS           (1u << 7)
#define _PyROP_ARM_EFF_CAN_FALLTHROUGH (1u << 8)
#define _PyROP_ARM_EFF_STRAIGHT_LINE   (1u << 9)
#define _PyROP_ARM_EFF_BRANCH_IF_FALSE (1u << 10)
#define _PyROP_ARM_EFF_LOCAL_STORE     (1u << 11)

static const uint16_t _PyRop_ArmEffects[ROP_NUM_ARMS] = {
""")
    for name, arm in prog.arms.items():
        effs = arm.contract.effects
        eset = arm.contract.effect_set
        exits = set(rop_check.arm_exits(arm))
        bits: list[str] = []
        if Effect.reads in eset:
            bits.append("_PyROP_ARM_EFF_READS")
        writes_frame = any(
            e.effect is Effect.writes and (not e.fields or "Frame.slots" in e.fields)
            for e in effs)
        writes_heap = any(
            e.effect is Effect.writes and (not e.fields or any(f != "Frame.slots" for f in e.fields))
            for e in effs)
        if writes_frame:
            bits.append("_PyROP_ARM_EFF_WRITES_FRAME")
        if writes_heap:
            bits.append("_PyROP_ARM_EFF_WRITES_HEAP")
        if Effect.runs_python in eset:
            bits.append("_PyROP_ARM_EFF_RUNS_PYTHON")
        if Effect.allocates in eset:
            bits.append("_PyROP_ARM_EFF_ALLOCATES")
        if exits & {"raise", "unwind"}:
            bits.append("_PyROP_ARM_EFF_RAISES")
        if Effect.switches_frame in eset or "enter" in exits:
            bits.append("_PyROP_ARM_EFF_SWITCHES_FRAME")
        if Effect.polls in eset:
            bits.append("_PyROP_ARM_EFF_POLLS")
        if exits & {"next", "enter", "yield"}:
            bits.append("_PyROP_ARM_EFF_CAN_FALLTHROUGH")
        if "next" in exits and not (exits & {"jump", "branch", "return", "yield", "enter"}):
            bits.append("_PyROP_ARM_EFF_STRAIGHT_LINE")
        if name in bif_all:
            bits.append("_PyROP_ARM_EFF_BRANCH_IF_FALSE")
        if (arm.family == "LocalWrite" and not arm.observes
                and "next" in exits and "raise" not in exits):
            bits.append("_PyROP_ARM_EFF_LOCAL_STORE")
        val = " | ".join(bits) if bits else "0"
        out.write(f"    [{handler(name)} - ROP_FIRST_HANDLER] = {val},  /* {name} */\n")
    out.write("};\n\n")
    out.write("""/* Pure single-class try/except handler descriptor scanned by
 * _PyRegCfg_ScanPureCatch() (Python/regcfg/regcfg.c) using generated
 * _PyRop_Families[] operand descriptors and _PyRop_ArmEffects[]. */
typedef struct {
    uint32_t try_start;
    uint32_t try_end;
    uint32_t target_w;
    uint32_t exc_name_idx;
    int16_t first_clear;
    int16_t copy_dst;
    int16_t copy_src;
} _PyRegCfgPureCatch;

extern int _PyRegCfg_ScanPureCatch(const unsigned char *exc_table,
                                   Py_ssize_t exc_size,
                                   const _PyIRWord *words,
                                   uint32_t nwords,
                                   int min_clear, int nslots,
                                   _PyRegCfgPureCatch *out, int cap);

""")


def write_arm_log(out: TextIO, p: Products) -> None:
    """The path log's table (rop_record): per arm, the operands whose facts
    an entry logs and the number of its case-trail edges"""
    out.write(f"""/* What the path log records of each arm's word (Python/trace_record.c,
 * Tools/cases_generator/rop_record.py): the operands that its guards test,
 * each by its position in the family and its field (bit offset and width
 * in the image of the head and operand words), whether the arm guards its
 * shape, and how many case-trail edges (IR_LOG_CASE) the arm has */
#define ROP_LOG_OPERANDS {rop_record.LOG_OPERANDS}
/* An operand at position ROP_LOG_CALL_ELEMENT + k is element k of the
 * call's argument list, its home read from the call word; the self slot is
 * element -1, at ROP_LOG_CALL_SELF */
#define ROP_LOG_CALL_SELF {rop_record.CALL_SELF}
#define ROP_LOG_CALL_ELEMENT {rop_record.CALL_ELEMENT}
typedef struct {{
    uint8_t position, offset, bits, shape;
}} _PyRopLogOperand;

typedef struct {{
    uint8_t noperands;
    uint8_t ncases;
    _PyRopLogOperand operands[ROP_LOG_OPERANDS];
}} _PyRopArmLog;

static const _PyRopArmLog _PyRop_ArmLog[ROP_NUM_ARMS] = {{
""")
    for name, arm in p.program.arms.items():
        ops = rop_record.logged_operands(p.program, arm)
        ncases = (len(rop_record.arm_trail_edges(p.program, arm))
                  if name in p.lowered and not arm.observes else 0)
        items = "".join(f", {{{o.position}, {o.offset}, {o.bits}, {int(o.shape)}}}"
                        for o in ops)
        operands = f", {{{items[2:]}}}" if ops else ""
        out.write(f"    [{handler(name)} - ROP_FIRST_HANDLER] = "
                  f"{{{len(ops)}, {ncases}{operands}}},  /* {name} */\n")
    out.write("};\n\n")


def member_table(name: str) -> str:
    """The C table of a member set (rop_check.MemberSet)"""
    return f"_PyRop_Members_{c_name(name)}"


def write_member_tables(out: TextIO, prog: Program) -> None:
    """Each member set's arm by member number: the member's arm, else the rest
    arm, else the family's generic arm, whose install changes nothing"""
    if not prog.member_sets:
        return
    out.write("\n/* The arms of the arms stated over an enum operand (`over(...)`), by\n"
              " * member number: the member's arm, else the rest arm, else the family's\n"
              " * generic arm.  Adaptation installs from them (candidate()). */\n")
    for name, ms in prog.member_sets.items():
        generic = prog.families[ms.family].generic
        fallback = ms.rest or (f"{ms.family}.{generic}" if generic else None)
        members = prog.enums[ms.enum].members
        if fallback is None and len(ms.arms) != len(members):
            raise GenerateError(f"{name}: a member has no arm, and the family no generic arm")
        items = ", ".join(f"ROP_ARM({c_name(ms.arm_of(m) or fallback)})" for m in members)
        out.write(f"static const uint16_t {member_table(name)}[{len(members)}] = {{{items}}};\n")


def write_selectors(out: TextIO, prog: Program) -> None:
    """The static selection of the families whose arms name `select(...)`:
    one member of each catalog dimension, as an enum, and per family a
    constant expression from the members that hold to the arm's handler,
    which a static word array can use"""
    out.write("/* Static selection (rop_catalog.Select): the members of each dimension */\n")
    for dim, members in SELECT_DIMENSIONS.items():
        names = ", ".join(f"ROP_SELECT_{m.value.upper()}" for m in members)
        out.write(f"enum {{ {names} }};  /* {dim} */\n")
    for fam in sorted(prog.families):
        arms = [a for a in prog.arms_of(fam) if a.select]
        if not arms:
            continue
        dims = sorted({select_dimension(m) for a in arms for m in a.select})
        params = ", ".join(dims)
        out.write(f"\n/* The arm of {fam} that holds for ({params}) */\n")
        out.write(f"#define _PyRop_Select{fam}({params}) ( \\\n")
        for a in arms:
            tests = " && ".join(f"({select_dimension(m)}) == ROP_SELECT_{m.value.upper()}"
                                for m in a.select)
            out.write(f"    ({tests}) ? ROP_ARM({c_name(a.name)}) : \\\n")
        out.write("    -1)\n")
    out.write("\n")


def write_chain_roles(out: TextIO, prog: Program) -> None:
    """The arm of each delegation chain role (`chain(...)`), as a test of a
    handler id: the chain entry and the suspension (Python/ceval_leaves.h)
    read the roles here, not handler names"""
    out.write("/* The arms of the delegation chain's roles (`chain(...)`): the word\n"
              " * before a resume head that resumes at its loop's Send, and the Send\n"
              " * whose entry a chain entry runs for each level */\n")
    for role, macro in (("resume", "_PyRop_ChainResumes"), ("send", "_PyRop_ChainSends")):
        arms = [a for a in prog.arms.values() if a.chain == role]
        tests = " || ".join(f"(H) == {handler(a.name)}" for a in arms) or "0"
        out.write(f"#define {macro}(H) ({tests})\n")
    out.write("\n")


# Entry point

def write_trace_table(out: TextIO, program: Program, sources: list[str]) -> None:
    """The op table, and after it the identity rules that trace_ir.c reads"""
    rop_jit_ops.write_table(out, program, sources)
    out.write("\n")
    rop_rules.write_identities(out, program)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--cases", help="the interpreter cases")
    parser.add_argument("--completions", help="the completion arms of gen_return")
    parser.add_argument("--inline", help="the declarations of the inline rows")
    parser.add_argument("--targets", help="the dispatch table of the evaluator")
    parser.add_argument("--metadata", help="the metadata header")
    parser.add_argument("--eval-table", help="the reference evaluator's table of the build")
    parser.add_argument("--macros", help="the macros that runtime C calls")
    parser.add_argument("--spans", help="the gathers of the leaves that take value spans")
    parser.add_argument("--bindings", help="each module file's table of bindings; {module} stands for the module's name")
    parser.add_argument("--trace-templates", help="the tracing JIT's templates")
    parser.add_argument("--trace-ops", help="the tracing JIT's op and field ids")
    parser.add_argument("--trace-views", help="the tracing JIT's operand views and builders")
    parser.add_argument("--trace-table", help="the tracing JIT's op table and row copies")
    parser.add_argument("--trace-rules", help="the tracing JIT's emit-time rules")
    parser.add_argument("--trace-patterns", help="shared pure-IR pattern matchers")
    parser.add_argument("--trace-machine", help="the backend's rows for machine ops")
    parser.add_argument("--trace-x64", help="the x86-64 target's rows for machine ops")
    parser.add_argument("--trace-aarch64", help="the AArch64 target's rows for machine ops")
    parser.add_argument("sources", nargs="*", type=Path)
    args = parser.parse_args(argv)
    paths = args.sources or source_files()
    # The products of a definition the checker refuses are never written
    program = rop_verify.load(paths)
    if program.diagnostics:
        for d in program.diagnostics:
            print(d, file=sys.stderr)
        return 1
    numbers = number_arms(program)
    products = lower_all(program, numbers)
    sources = [root_relative_path(str(s)) for s in paths]
    for option, writer in (("cases", write_cases), ("completions", write_completions),
                           ("inline", write_inline_declarations),
                           ("targets", write_targets),
                           ("metadata", write_metadata),
                           ("macros", write_macros),
                           ("spans", write_spans)):
        target = getattr(args, option)
        if target:
            with open(target, "w") as out:
                writer(out, products, sources)
    if args.bindings:
        for module in binding_modules(products):
            with open(args.bindings.format(module=module), "w") as out:
                write_bindings(out, products, sources, module)
    if args.eval_table:
        with open(args.eval_table, "w") as out:
            rop_eval_table.write_eval_table(out, program, sources)
    if args.trace_templates:
        with open(args.trace_templates, "w") as out:
            rop_templates.write_templates(out, products, sources)
    for target, writer in ((args.trace_ops, rop_jit_ops.write_header),
                           (args.trace_views, rop_jit_ops.write_views),
                           (args.trace_table, write_trace_table),
                           (args.trace_rules, rop_rules.write_rules),
                           (args.trace_patterns, rop_rules.write_patterns),
                           (args.trace_machine, rop_machine.write_machine),
                           (args.trace_x64, rop_machine.write_x64),
                           (args.trace_aarch64, rop_machine.write_aarch64)):
        if target:
            with open(target, "w") as out:
                writer(out, program, sources)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
