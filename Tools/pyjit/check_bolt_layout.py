#!/usr/bin/env python3
"""Fail-closed ELF linkage and BOLT layout verifier for PyJIT runtime externs.

Parses every function pointer registered in
``Python/jit/generated/generated_jit_ops.c.h`` (``_PyJit_Ops[]``) and verifies
that:

  1. ``--check-linkage <python-bin>`` (works on any assert/release/clang/BOLT
     ELF binary): every production JIT extern has exactly one canonical
     ``STB_GLOBAL`` definition in ``.symtab``, with zero ``LOCAL`` definitions,
     zero multi-definitions, and zero per-TU LTO ``.NNNN`` clones.
  2. ``--check-bolt <bolt-python-bin>`` (for post-BOLT ELF binaries): enforces
     the linkage invariant above, audits section placement across ``.text``
     (primary 2 MiB hugepage vs tail) and ``.bolt.org.text``, prints a crisp
     layout audit table, and fails closed if any linkage defect exists, if any
     core hot JIT extern is stranded in ``.bolt.org.text``, or if the total
     ``.bolt.org.text`` helper count exceeds ``--max-org-text``.
  3. ``--check-headers``: statically verifies that no ``_PyJit_Ops`` function
     pointer is defined ``static inline`` in any ``Include/`` or ``Python/``
     header.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import subprocess
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from typing import Iterable


HUGEPAGE_BYTES = 2 * 1024 * 1024

# Hot JIT runtime helpers whose demotion to .bolt.org.text causes systemic
# multi-percent benchmark regressions (e.g. scimark_*, float, bpe_tokeniser,
# nqueens, create_gc_cycles).
CORE_HOT_EXTERNS: frozenset[str] = frozenset(
    {
        "PyValue_FromObjectBorrow",
        "_PyAttr_AppendShapeSlot",
        "_PyAttr_GetMethod",
        "_PyMethodJit_AllocInit",
        "_PyRop_BufferGet1D",
        "_PyRop_BufferSet1D",
        "_PyRop_CallClassValues",
        "_PyRop_CompareTruth",
        "_PyRop_EnterForGenerator",
        "_PyRop_ListSlice",
        "_PyRop_LoadGlobal",
        "_PyRop_MathCos",
        "_PyRop_MathSin",
        "_PyRop_PushGetItem",
        "_PyRop_SetItem",
        "_PyRop_Subscript",
    }
)

# Core hot interpreter call/return/send handlers that must be instrumented and
# placed by BOLT in .text (never stranded in .bolt.org.text due to unanalyzable
# inline indirect jumps such as IR_JIT_SWITCH()).
CORE_HOT_IR_HANDLERS: frozenset[str] = frozenset(
    {
        "ir_tail_Return_Empty",
        "ir_tail_Call_Exact",
        "ir_tail_Call_BoundExact",
        "ir_tail_Call_PolyExact",
        "ir_tail_Call_BoundGeneral",
        "ir_tail_CallEx_Py",
        "ir_tail_CallEx_NonPy",
        "ir_tail_Send_AsyncGen",
    }
)

_OP_ENTRY_RE = re.compile(
    r"\[_PyJIT_OP_[A-Za-z0-9_]+\]\s*=\s*\{\"([^\"]+)\",\s*[A-Za-z0-9_]+,\s*(\d+),.*?"
    r"\(const void \*\)([A-Za-z_][A-Za-z0-9_]*)"
)

_SECTION_RE = re.compile(
    r"^\s*\[\s*(\d+)\]\s+(\S+)\s+(\S+)\s+([0-9a-fA-F]+)\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)"
)


@dataclass(frozen=True)
class JitExternSpec:
    symbol: str
    ops: tuple[str, ...]
    test_only: bool


@dataclass(frozen=True)
class ElfSection:
    index: int
    name: str
    addr: int
    size: int


@dataclass(frozen=True)
class ElfFuncSymbol:
    name: str
    base_name: str
    addr: int
    size: int
    bind: str
    vis: str
    section: str


@dataclass
class AuditResult:
    binary: str
    total_externs: int = 0
    prod_externs: int = 0
    test_only_externs: int = 0
    global_single: list[str] = field(default_factory=list)
    missing: list[str] = field(default_factory=list)
    local_prod: list[tuple[str, list[ElfFuncSymbol]]] = field(default_factory=list)
    dot_clones: list[tuple[str, list[ElfFuncSymbol]]] = field(default_factory=list)
    multi_defs: list[tuple[str, list[ElfFuncSymbol]]] = field(default_factory=list)
    placement_counts: dict[str, int] = field(default_factory=dict)
    org_text_symbols: list[tuple[str, ElfFuncSymbol]] = field(default_factory=list)
    core_hot_in_org_text: list[tuple[str, ElfFuncSymbol]] = field(default_factory=list)
    core_ir_in_org_text: list[tuple[str, ElfFuncSymbol]] = field(default_factory=list)
    sections: dict[str, tuple[int, int]] = field(default_factory=dict)
    is_bolt: bool = False

    def linkage_ok(self) -> bool:
        return (
            not self.missing
            and not self.local_prod
            and not self.dot_clones
            and not self.multi_defs
        )

    def bolt_ok(self, max_org_text: int | None = None) -> bool:
        if not self.linkage_ok():
            return False
        if self.core_hot_in_org_text:
            return False
        if self.core_ir_in_org_text:
            return False
        if max_org_text is not None and len(self.org_text_symbols) > max_org_text:
            return False
        return True


def default_repo_root() -> pathlib.Path:
    return pathlib.Path(__file__).resolve().parents[2]


def parse_jit_op_externs(generated_ops_path: pathlib.Path) -> list[JitExternSpec]:
    """Extract all C function-pointer externs from _PyJit_Ops[] in generated_jit_ops.c.h."""
    text = generated_ops_path.read_text(encoding="utf-8")
    idx = text.find("_PyJit_Ops[")
    if idx < 0:
        raise ValueError(f"_PyJit_Ops[] table not found in {generated_ops_path}")
    ops_text = text[idx:]

    ops_by_sym: dict[str, list[str]] = defaultdict(list)
    test_only_by_sym: dict[str, bool] = {}

    for line in ops_text.splitlines():
        m = _OP_ENTRY_RE.search(line)
        if not m:
            continue
        op_name = m.group(1)
        is_test_only = int(m.group(2)) != 0
        sym = m.group(3)
        ops_by_sym[sym].append(op_name)
        if sym in test_only_by_sym:
            test_only_by_sym[sym] = test_only_by_sym[sym] and is_test_only
        else:
            test_only_by_sym[sym] = is_test_only

    if not ops_by_sym:
        raise ValueError(f"No (const void *) extern symbols parsed from {generated_ops_path}")

    return [
        JitExternSpec(
            symbol=sym,
            ops=tuple(sorted(ops_by_sym[sym])),
            test_only=test_only_by_sym[sym],
        )
        for sym in sorted(ops_by_sym)
    ]


def parse_readelf_sections(section_output: str) -> dict[int, ElfSection]:
    """Parse `readelf -SW` output into an index -> ElfSection map."""
    sections: dict[int, ElfSection] = {}
    for line in section_output.splitlines():
        m = _SECTION_RE.match(line)
        if not m:
            continue
        idx = int(m.group(1))
        name = m.group(2)
        addr = int(m.group(4), 16)
        size = int(m.group(5), 16)
        sections[idx] = ElfSection(index=idx, name=name, addr=addr, size=size)
    return sections


def _is_compiler_auxiliary_suffix(name: str) -> bool:
    """Return True for compiler/BOLT outlined cold/original fragments.

    Ignores:
    - ``.cold`` / ``.cold.N`` (Clang/GCC/BOLT cold-split basic blocks)
    - ``.org.N`` (BOLT's renamed original body after relocating to ``.text``)
    - ``.part.N`` (GCC ``-fpartial-inlining`` cold-outlined assertion/error tail)

    Does NOT ignore per-TU LTO clones (``.NNNN``, ``.lto_priv.N``) or IPA clones
    (``.constprop.N``, ``.isra.N``), which represent distinct callable copies.
    """
    return ".cold" in name or ".org." in name or ".part." in name


def parse_readelf_symtab(
    symtab_output: str, sections: dict[int, ElfSection]
) -> dict[str, list[ElfFuncSymbol]]:
    """Parse `.symtab` FUNC entries from `readelf -sW` output.

    Excludes UND entries and compiler/BOLT `.cold*` / `.org.*` / `.part.*`
    auxiliary fragments so that only real primary function definitions (and any
    compiler/LTO `.NNNN` clones) are counted.
    """
    in_symtab = False
    saw_table_header = False
    by_base: dict[str, list[ElfFuncSymbol]] = defaultdict(list)

    for line in symtab_output.splitlines():
        if "Symbol table '" in line:
            saw_table_header = True
            in_symtab = "'.symtab'" in line
            continue
        if saw_table_header and not in_symtab:
            continue
        parts = line.split()
        if len(parts) < 8 or not parts[0].endswith(":") or not parts[0][:-1].isdigit():
            continue
        stype = parts[3]
        ndx = parts[6]
        if stype != "FUNC" or ndx == "UND":
            continue
        name = parts[7]
        if _is_compiler_auxiliary_suffix(name):
            continue
        addr = int(parts[1], 16)
        size = int(parts[2], 0)
        bind = parts[4]
        vis = parts[5]
        sec_name = sections[int(ndx)].name if ndx.isdigit() and int(ndx) in sections else ndx
        base = name.split(".", 1)[0]
        by_base[base].append(
            ElfFuncSymbol(
                name=name,
                base_name=base,
                addr=addr,
                size=size,
                bind=bind,
                vis=vis,
                section=sec_name,
            )
        )
    return by_base


def read_elf_info(binary_path: pathlib.Path) -> tuple[dict[int, ElfSection], dict[str, list[ElfFuncSymbol]]]:
    sec_out = subprocess.check_output(
        ["readelf", "-SW", str(binary_path)], text=True, stderr=subprocess.PIPE
    )
    sym_out = subprocess.check_output(
        ["readelf", "-sW", str(binary_path)], text=True, stderr=subprocess.PIPE
    )
    sections = parse_readelf_sections(sec_out)
    symbols = parse_readelf_symtab(sym_out, sections)
    return sections, symbols


def classify_placement(sym: ElfFuncSymbol, text_sec: ElfSection | None) -> str:
    if sym.section == ".bolt.org.text":
        return "ORG_TEXT"
    if sym.section == ".text":
        if text_sec is not None and sym.addr < text_sec.addr + HUGEPAGE_BYTES:
            return "BOLT_HOT_2MB"
        return "BOLT_TAIL"
    return sym.section


def audit_binary(
    binary_path: pathlib.Path,
    externs: Iterable[JitExternSpec],
    *,
    sections: dict[int, ElfSection] | None = None,
    symbols: dict[str, list[ElfFuncSymbol]] | None = None,
    strict_test_only: bool = False,
    hot_symbols: frozenset[str] = CORE_HOT_EXTERNS,
    hot_ir_handlers: frozenset[str] = CORE_HOT_IR_HANDLERS,
) -> AuditResult:
    if sections is None or symbols is None:
        sections, symbols = read_elf_info(binary_path)

    sec_by_name = {s.name: s for s in sections.values()}
    text_sec = sec_by_name.get(".text")
    org_sec = sec_by_name.get(".bolt.org.text")

    res = AuditResult(binary=str(binary_path))
    res.is_bolt = org_sec is not None
    for sname in (".bolt.org.text", ".text", ".text.cold"):
        if sname in sec_by_name:
            s = sec_by_name[sname]
            res.sections[sname] = (s.addr, s.size)

    placement_counts: dict[str, int] = defaultdict(int)

    for spec in externs:
        res.total_externs += 1
        if spec.test_only:
            res.test_only_externs += 1
        else:
            res.prod_externs += 1

        entries = symbols.get(spec.symbol, [])
        if not entries:
            res.missing.append(spec.symbol)
            continue

        dot_entries = [e for e in entries if e.name != spec.symbol]
        if dot_entries:
            res.dot_clones.append((spec.symbol, entries))
        if len(entries) > 1:
            res.multi_defs.append((spec.symbol, entries))

        check_global = (not spec.test_only) or strict_test_only
        if check_global and any(e.bind != "GLOBAL" for e in entries):
            res.local_prod.append((spec.symbol, entries))
        elif len(entries) == 1 and entries[0].bind == "GLOBAL" and entries[0].name == spec.symbol:
            res.global_single.append(spec.symbol)

        if not spec.test_only:
            # Placement audit for production externs (use canonical entry or all if cloned)
            primary = next((e for e in entries if e.name == spec.symbol), entries[0])
            bucket = classify_placement(primary, text_sec)
            placement_counts[bucket] += 1
            if any(e.section == ".bolt.org.text" for e in entries):
                org_entry = next(e for e in entries if e.section == ".bolt.org.text")
                res.org_text_symbols.append((spec.symbol, org_entry))
                if spec.symbol in hot_symbols:
                    res.core_hot_in_org_text.append((spec.symbol, org_entry))

    if res.is_bolt:
        for ir_sym in sorted(hot_ir_handlers):
            entries = symbols.get(ir_sym, [])
            for e in entries:
                if e.section == ".bolt.org.text":
                    res.core_ir_in_org_text.append((ir_sym, e))
                    break

    res.placement_counts = dict(sorted(placement_counts.items()))
    return res


def find_static_inline_header_externs(
    repo_root: pathlib.Path, externs: Iterable[JitExternSpec]
) -> dict[str, list[tuple[str, int]]]:
    """Static source scan: find any _PyJit_Ops extern defined `static inline` in headers."""
    sym_set = {e.symbol for e in externs}
    patterns = {
        sym: re.compile(
            r"(?:static\s+inline|inline\s+static|static)\b[^;{}]*?\b"
            + re.escape(sym)
            + r"\s*\([^;{]*\)\s*\{",
            re.MULTILINE | re.DOTALL,
        )
        for sym in sym_set
    }
    hits: dict[str, list[tuple[str, int]]] = defaultdict(list)
    search_dirs = [repo_root / "Include", repo_root / "Python"]
    for d in search_dirs:
        if not d.exists():
            continue
        for hdr in sorted(d.rglob("*.h")):
            if "generated_" in hdr.name:
                continue
            text = hdr.read_text(encoding="utf-8", errors="ignore")
            rel = str(hdr.relative_to(repo_root))
            for sym in sym_set:
                if sym not in text:
                    continue
                for m in patterns[sym].finditer(text):
                    if len(m.group(0)) < 500:
                        lineno = text[: m.start()].count("\n") + 1
                        hits[sym].append((rel, lineno))
    return dict(sorted(hits.items()))


def format_report(
    res: AuditResult,
    *,
    mode: str,
    max_org_text: int | None = None,
    show_all_org: bool = False,
) -> str:
    lines: list[str] = []
    lines.append(f"=== PyJIT Extern Layout Audit ({mode}) ===")
    lines.append(f"Binary: {res.binary}")
    lines.append(
        f"Externs: {res.total_externs} total "
        f"({res.prod_externs} production, {res.test_only_externs} test-only)"
    )
    lines.append(
        f"Linkage: single_GLOBAL={len(res.global_single)} "
        f"local_prod={len(res.local_prod)} "
        f"dot_clones={len(res.dot_clones)} "
        f"multi_defs={len(res.multi_defs)} "
        f"missing={len(res.missing)}"
    )

    if res.sections:
        lines.append("Sections:")
        for sname, (addr, size) in res.sections.items():
            lines.append(f"  {sname:16s}  0x{addr:08x}..0x{addr + size:08x}  ({size / 1024:.1f} KiB)")

    if mode == "bolt" or res.is_bolt:
        lines.append(f"Placement (production externs): {res.placement_counts}")
        lines.append(
            f"In .bolt.org.text: {len(res.org_text_symbols)} total, "
            f"{len(res.core_hot_in_org_text)} core-hot externs, "
            f"{len(res.core_ir_in_org_text)} core-hot ir_tail handlers"
        )

    if res.missing:
        lines.append(f"\nFAIL: Missing symbols ({len(res.missing)}):")
        for sym in res.missing[:30]:
            lines.append(f"  - {sym}")

    if res.dot_clones:
        lines.append(f"\nFAIL: Per-TU / LTO .NNNN clones ({len(res.dot_clones)}):")
        for sym, entries in res.dot_clones[:40]:
            desc = ", ".join(f"{e.name}[{e.bind}@{e.section}:0x{e.addr:x}]" for e in entries[:5])
            extra = f" (+{len(entries) - 5} more)" if len(entries) > 5 else ""
            lines.append(f"  - {sym:40s} ({len(entries)} defs): {desc}{extra}")

    if res.multi_defs:
        lines.append(f"\nFAIL: Multiple definitions ({len(res.multi_defs)}):")
        for sym, entries in res.multi_defs[:40]:
            desc = ", ".join(f"{e.name}[{e.bind}@{e.section}:0x{e.addr:x}]" for e in entries[:5])
            extra = f" (+{len(entries) - 5} more)" if len(entries) > 5 else ""
            lines.append(f"  - {sym:40s} ({len(entries)} defs): {desc}{extra}")

    if res.local_prod:
        lines.append(f"\nFAIL: Production externs with non-GLOBAL binding ({len(res.local_prod)}):")
        for sym, entries in res.local_prod[:40]:
            desc = ", ".join(f"{e.name}[{e.bind}@{e.section}:0x{e.addr:x}]" for e in entries[:3])
            lines.append(f"  - {sym:40s}: {desc}")
        if len(res.local_prod) > 40:
            lines.append(f"  ... and {len(res.local_prod) - 40} more")

    if mode == "bolt" and res.core_hot_in_org_text:
        lines.append(
            f"\nFAIL: Core hot JIT externs stranded in .bolt.org.text "
            f"({len(res.core_hot_in_org_text)}):"
        )
        for sym, e in res.core_hot_in_org_text:
            lines.append(f"  - {sym:40s} -> {e.name} [{e.bind}] @ 0x{e.addr:x} ({e.size} B)")

    if mode == "bolt" and res.core_ir_in_org_text:
        lines.append(
            f"\nFAIL: Core hot ir_tail handlers stranded in .bolt.org.text "
            f"({len(res.core_ir_in_org_text)}):"
        )
        for sym, e in res.core_ir_in_org_text:
            lines.append(f"  - {sym:40s} -> {e.name} [{e.bind}] @ 0x{e.addr:x} ({e.size} B)")

    if mode == "bolt" and show_all_org and res.org_text_symbols:
        lines.append(f"\nAll production externs in .bolt.org.text ({len(res.org_text_symbols)}):")
        for sym, e in res.org_text_symbols:
            lines.append(f"  - {sym:40s} -> {e.name} [{e.bind}] @ 0x{e.addr:x} ({e.size} B)")

    ok = res.linkage_ok() if mode == "linkage" else res.bolt_ok(max_org_text=max_org_text)
    lines.append(f"\nRESULT: {'PASS' if ok else 'FAIL'}")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify canonical GLOBAL extern linkage and post-BOLT ELF layout for PyJIT."
    )
    mode_group = parser.add_mutually_exclusive_group(required=True)
    mode_group.add_argument(
        "--check-linkage",
        metavar="PYTHON_BIN",
        type=pathlib.Path,
        help="Verify single GLOBAL definition and zero .NNNN clones on any ELF build.",
    )
    mode_group.add_argument(
        "--check-bolt",
        metavar="BOLT_PYTHON_BIN",
        type=pathlib.Path,
        help="Verify linkage AND post-BOLT section placement (.text vs .bolt.org.text).",
    )
    mode_group.add_argument(
        "--check-headers",
        action="store_true",
        help="Static source check: fail if any _PyJit_Ops extern is static inline in a header.",
    )
    parser.add_argument(
        "--generated-ops",
        type=pathlib.Path,
        default=None,
        help="Path to Python/jit/generated/generated_jit_ops.c.h (defaults to repo copy).",
    )
    parser.add_argument(
        "--repo-root",
        type=pathlib.Path,
        default=None,
        help="Repository root for --check-headers and default --generated-ops.",
    )
    parser.add_argument(
        "--max-org-text",
        type=int,
        default=None,
        help="For --check-bolt: fail if more than N production externs reside in .bolt.org.text.",
    )
    parser.add_argument(
        "--strict-test-only",
        action="store_true",
        help="Also require test-only _PyTraceTest_* externs to have GLOBAL binding.",
    )
    parser.add_argument(
        "--show-all-org",
        action="store_true",
        help="For --check-bolt: list every production extern located in .bolt.org.text.",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON summary.",
    )
    args = parser.parse_args(argv)

    repo_root = args.repo_root or default_repo_root()
    gen_ops = args.generated_ops or (repo_root / "Python/jit/generated/generated_jit_ops.c.h")
    externs = parse_jit_op_externs(gen_ops)

    if args.check_headers:
        hits = find_static_inline_header_externs(repo_root, externs)
        if args.json:
            print(json.dumps({"static_inline_externs": hits, "ok": not hits}, indent=2))
        else:
            print(f"=== PyJIT Static-Inline Header Audit ({len(externs)} externs) ===")
            if hits:
                print(f"FAIL: {len(hits)} _PyJit_Ops externs have static inline definitions in headers:")
                for sym, locs in list(hits.items())[:50]:
                    loc_str = ", ".join(f"{f}:{ln}" for f, ln in locs)
                    print(f"  - {sym:40s} {loc_str}")
                if len(hits) > 50:
                    print(f"  ... and {len(hits) - 50} more")
                print("RESULT: FAIL")
            else:
                print("0 _PyJit_Ops externs defined static inline in headers.")
                print("RESULT: PASS")
        return 0 if not hits else 1

    binary = args.check_linkage or args.check_bolt
    assert binary is not None
    mode = "linkage" if args.check_linkage else "bolt"

    res = audit_binary(
        binary,
        externs,
        strict_test_only=args.strict_test_only,
    )
    ok = res.linkage_ok() if mode == "linkage" else res.bolt_ok(max_org_text=args.max_org_text)

    if args.json:
        payload = {
            "mode": mode,
            "binary": res.binary,
            "ok": ok,
            "is_bolt": res.is_bolt,
            "total_externs": res.total_externs,
            "prod_externs": res.prod_externs,
            "test_only_externs": res.test_only_externs,
            "single_global": len(res.global_single),
            "missing": res.missing,
            "local_prod": [sym for sym, _ in res.local_prod],
            "dot_clones": {sym: [e.name for e in es] for sym, es in res.dot_clones},
            "multi_defs": {sym: [e.name for e in es] for sym, es in res.multi_defs},
            "placement_counts": res.placement_counts,
            "org_text_count": len(res.org_text_symbols),
            "core_hot_in_org_text": [sym for sym, _ in res.core_hot_in_org_text],
            "core_ir_in_org_text": [sym for sym, _ in res.core_ir_in_org_text],
        }
        print(json.dumps(payload, indent=2))
    else:
        print(
            format_report(
                res,
                mode=mode,
                max_org_text=args.max_org_text,
                show_all_org=args.show_all_org,
            )
        )
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
