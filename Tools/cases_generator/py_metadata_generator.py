"""Generate opcode metadata for Python.
Reads the instruction definitions from bytecodes.c.
Writes the metadata to _opcode_metadata.py by default.
"""

import argparse

from analyzer import (
    Analysis,
    analyze_files,
)
from generators_common import (
    DEFAULT_INPUT,
    ROOT,
    write_header,
)
from cwriter import CWriter
from ir_generator import HandlerDomain, HandlerKind, build_handler_domain
from typing import TextIO


DEFAULT_OUTPUT = ROOT / "Lib/_opcode_metadata.py"


def get_specialized(analysis: Analysis) -> set[str]:
    specialized: set[str] = set()
    for family in analysis.families.values():
        for member in family.members:
            specialized.add(member.name)
    return specialized


def specialization_families(analysis: Analysis, domain: HandlerDomain) -> dict[str, list[str]]:
    """Physical specialized handlers, including each body's operand forms."""
    families = {}
    for family in analysis.families.values():
        members = list(dict.fromkeys(member.name for member in family.members))
        members += [name for name, source in domain.sources.items()
                    if name != source and source in members]
        families[family.name] = members
    return families


def generate_specializations(analysis: Analysis, domain: HandlerDomain, out: CWriter) -> None:
    out.emit("_specializations = frozendict(\n")
    for family, members in specialization_families(analysis, domain).items():
        out.emit(f'{family}=(\n')
        for member in members:
            out.emit(f'    "{member}",\n')
        out.emit("),\n")
    out.emit(")\n\n")


def generate_specialized_opmap(analysis: Analysis, domain: HandlerDomain,
                               out: CWriter) -> None:
    out.emit("_specialized_opmap = frozendict(\n")
    names = []
    seen = set()
    for family, members in specialization_families(analysis, domain).items():
        for member in members:
            if member == family:
                continue
            if member in seen:
                continue
            seen.add(member)
            names.append(member)
    ids = {**domain.opmap, **domain.handlers}
    for name in sorted(names):
        out.emit(f"{name}={ids[name]},\n")
    out.emit(")\n\n")


def generate_opmap(analysis: Analysis, domain: HandlerDomain,
                   out: CWriter) -> None:
    specialized = get_specialized(analysis)
    out.emit("opmap = frozendict(\n")
    for inst, op in domain.opmap.items():
        if inst not in specialized:
            out.emit(f"{inst}={domain.opmap[inst]},\n")
    out.emit(")\n\n")


def generate_ir_opmap(analysis: Analysis, domain: HandlerDomain,
                      out: CWriter) -> None:
    "The handlers of the register IR that are not opcodes, by name"
    out.emit("_ir_opmap = frozendict(\n")
    ids = domain.handlers
    for name, handler in sorted(ids.items(), key=lambda item: item[1]):
        if handler >= domain.first_ir_only:
            out.emit(f"{name}={handler},\n")
    out.emit(")\n\n")


def generate_handler_metadata(domain: HandlerDomain, out: CWriter) -> None:
    ids = {**domain.opmap, **domain.handlers}
    flags = [0] * domain.count
    bases = list(range(domain.count))
    operations = [None] * domain.count
    for name, handler in ids.items():
        flags[handler] = int(domain.kinds[name])
        bases[handler] = ids[domain.bases[name]]
        operations[handler] = domain.operations.get(name)
    for kind in HandlerKind:
        out.emit(f"_HANDLER_{kind.name} = {kind.value}\n")
    for name, values in (("flags", flags), ("bases", bases),
                         ("operations", operations)):
        out.emit(f"_handler_{name} = (\n")
        for value in values:
            out.emit(f"    {value!r},\n")
        out.emit(")\n\n")


def generate_py_metadata(
    filenames: list[str], analysis: Analysis, domain: HandlerDomain,
    outfile: TextIO
) -> None:
    domain.require_analysis(analysis)
    write_header(__file__, filenames, outfile, "#")
    out = CWriter(outfile, 0, False)
    generate_specializations(analysis, domain, out)
    generate_specialized_opmap(analysis, domain, out)
    generate_opmap(analysis, domain, out)
    generate_ir_opmap(analysis, domain, out)
    generate_handler_metadata(domain, out)
    out.emit(f"HAVE_ARGUMENT = {domain.have_arg}\n")
    out.emit(f"MIN_INSTRUMENTED_OPCODE = {domain.min_instrumented}\n")


arg_parser = argparse.ArgumentParser(
    description="Generate the Python file with opcode metadata.",
    formatter_class=argparse.ArgumentDefaultsHelpFormatter,
)

arg_parser.add_argument(
    "-o", "--output", type=str, help="Generated code", default=DEFAULT_OUTPUT
)

arg_parser.add_argument(
    "input", nargs=argparse.REMAINDER, help="Instruction definition file(s)"
)

if __name__ == "__main__":
    args = arg_parser.parse_args()
    if len(args.input) == 0:
        args.input.append(DEFAULT_INPUT)
    data = analyze_files(args.input)
    domain = build_handler_domain(data)
    with open(args.output, "w") as outfile:
        generate_py_metadata(args.input, data, domain, outfile)
