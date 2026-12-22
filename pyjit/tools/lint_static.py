#!/usr/bin/env python3
"""Fast deterministic static lint checks for PyJIT runtime trees.

Implements the 86 mechanical checks paired with `pyjit/lint/catalog.yaml`
and `pyjit/STYLE.md` (see `ALL_RULES` for the authoritative numbered list,
including Rules 76-83 for PyJIT single-author style and Rules 84-86 for
Method-JIT pass-authoring pit-of-success invariants).

Usage:
    python3 pyjit/tools/lint_static.py [--repo <path>] [--json] [--strict]
                                       [--rules <id[,id...]|style>] [--rule <id>]
                                       [--files <path_or_glob[,...]>]
"""

from __future__ import annotations

import argparse
import fnmatch
import glob
import json
import os
import re
import sys
import time
from collections import defaultdict
from dataclasses import asdict, dataclass
from pathlib import Path

DEFAULT_REPO = (
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/worktrees/tj95"
)

ALL_RULES = (
    "pj-raw-x64-outside-asm",
    "pj-consumer-policy-in-shared",
    "pj-target-leak",
    "pj-missing-fast-path-debug-parity",
    "pj-shotgun-op-enum",
    "pj-overloaded-function",
    "pj-rop-init-drift",
    "pj-include-firewall",
    "pj-facade-bloat",
    "pj-header-linkage-and-bloat",
    "pj-raw-layout-magic",
    "pj-raw-datastack-guard",
    "pj-cfunction-meth-value-boundary",
    "pj-mimalloc-internals-boundary",
    "pj-api-header-inline-bloat",
    "pj-declared-field-offsetof",
    "pj-method-policy-location",
    "pj-intrinsic-emit-purity",
    "pj-gc-link-boundary",
    "pj-no-duplicate-gc-may-be-tracked",
    "pj-cold-call-via-helper",
    "pj-entry0-sync-parity",
    "pj-freelist-gc-bits-safety",
    "pj-no-string-field-classify",
    "pj-raw-mem-frame-slot-cmask",
    "pj-no-type-name-dispatch",
    "pj-no-raw-cvalue-rop-helper",
    "pj-no-adhoc-method-intrinsic",
    "pj-freelist-uncounted-gc-registry",
    "pj-no-direct-type-version-cache",
    "pj-bf-getbuffer-no-python",
    "pj-no-hardcoded-nargs",
    "pj-no-anon-pyobject-overlay",
    "pj-freelist-uncounted-single-gateway",
    "pj-no-raw-succ-rewire-in-passes",
    "pj-no-raw-eval-activation-assign",
    "pj-no-draining-close-in-retire-lowering",
    "pj-no-handcoded-arm-effect-switches",
    "pj-tpl-slot-bounds-and-homeops-boundary",
    "pj-no-extern-func-decl-in-c",
    "pj-declared-field-store-offsetof",
    "pj-pass-newblock-dom-invalidation",
    "pj-pass-preserves-honesty",
    "pj-silent-local-cap",
    "pj-method-use-walk-keeper-aware",
    "pj-aux-edge-single-source",
    "pj-verify-stage-enum",
    "pj-asm-bind-oom-guard",
    "pj-liveness-idom-convergence",
    "pj-no-zero-tls-offset-sentinel",
    "pj-no-group-span-confusion",
    "pj-home-access-single-source",
    "pj-viter-edge-boundary",
    "pj-no-numeric-viter-role",
    "pj-indirect-call-hint-abi",
    "pj-target-token-parity",
    "pj-no-x86-patchcall5-leak",
    "pj-compat-raw-setter-ownership",
    "pj-policy-cache-key-collision",
    "pj-lint-registry-parity",
    "pj-hash-mix-unsigned-parity",
    "pj-set-linear-probes-macro",
    "pj-nodrain-not-frame-stable",
    "pj-osr-gate-patch-checked",
    "pj-set-uses-get-size",
    "pj-fixed-sweep-convergence",
    "pj-single-frame-observer-api",
    "pj-slotset-no-silent-drop",
    "pj-compact-unpack-drain-boundary",
    "pj-byteswarning-set-unicode",
    "pj-buffer-format-nul-guard",
    "pj-canonical-slot-alias",
    "pj-complete-hot-edge-walk",
    "pj-close-effect-no-bitpack",
    "pj-exec-image-no-eager-free",
    "pj-file-contract-banner",
    "pj-header-guard-spelling",
    "pj-section-divider-style",
    "pj-no-patch-ticket-comments",
    "pj-no-stale-source-paths",
    "pj-no-rop-batch-headings",
    "pj-pass-support-gate-include",
    "pj-header-guard-terminator",
    "pj-no-raw-cfg-writes-in-passes",
    "pj-no-hand-switched-term-in-passes",
    "pj-no-monolithic-opt-or-raw-skip-ins",
)

STYLE_RULES = (
    "pj-file-contract-banner",
    "pj-header-guard-spelling",
    "pj-section-divider-style",
    "pj-no-patch-ticket-comments",
    "pj-no-stale-source-paths",
    "pj-no-rop-batch-headings",
    "pj-pass-support-gate-include",
    "pj-header-guard-terminator",
    "pj-no-raw-cfg-writes-in-passes",
    "pj-no-hand-switched-term-in-passes",
    "pj-no-monolithic-opt-or-raw-skip-ins",
)

GENERIC_COMPILER_GLOBS = (
    # Stage A structured JIT layout (excludes Python/jit/backends/**, core/asm.c, core/unwind.c)
    "Python/jit/core/config.c",
    "Python/jit/core/jit.c",
    "Python/jit/core/log.c",
    "Python/jit/core/memory.c",
    "Python/jit/core/policy.c",
    "Python/jit/core/zone.c",
    "Python/jit/ir/*.c",
    "Python/jit/target/*.c",
    "Python/jit/method/*.c",
    "Python/jit/method/lower/*.c",
    "Python/jit/method/runtime/*.c",
    "Python/jit/method/passes/*.c",
    "Python/jit/trace/*.c",
    "Python/jit/trace/passes/*.c",
    # Legacy flat layout (for pre-Stage-A trees)
    "Python/method_jit.c",
    "Python/method_plan.c",
    "Python/method_ebb.c",
    "Python/method_special*.c",
    "Python/method_tpl_analyze.c",
    "Python/method_expand.c",
    "Python/method_inline*.c",
    "Python/method_opt.c",
    "Python/method_pea.c",
    "Python/method_regalloc.c",
    "Python/method_codegen.c",
    "Python/trace_expand*.c",
    "Python/trace_facts.c",
    "Python/trace_fold.c",
    "Python/trace_rc.c",
    "Python/trace_sink.c",
    "Python/trace_mem.c",
    "Python/trace_reduce.c",
    "Python/trace_vframe.c",
    "Python/trace_alloc.c",
    "Python/trace_backend.c",
    "Python/trace_loop.c",
    "Python/trace_state.c",
    "Python/trace_verify.c",
    "Python/jit/passes/method/*.c",
    "Python/jit/passes/trace/*.c",
)

_LEGACY_BACKEND_FILES = frozenset(
    {
        "Python/jit_x64_asm.h",
        "Python/jit_x64_masm.h",
        "Python/jit_x64_masm.c",
        "Python/method_x64.c",
        "Python/trace_x64.c",
        "Python/trace_x64_lower.c",
        "Python/trace_x64_internal.h",
        "Python/jit_unwind.c",
    }
)

EXCLUDED_PYTHON_C = frozenset({"Python/traceback.c", "Python/tracemalloc.c"})


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    rule: str
    confidence: float
    message: str


_NOQA_RE = re.compile(r"(?://|/\*)\s*noqa:\s*([a-z0-9_,\-\s]+)")


def extract_noqa(raw_lines: list[str]) -> dict[int, set[str]]:
    """Return 1-indexed line -> set of suppressed rule codes."""
    suppressed: dict[int, set[str]] = {}
    for idx, line in enumerate(raw_lines, 1):
        m = _NOQA_RE.search(line)
        if m:
            codes = {c.strip() for c in re.split(r"[,\s]+", m.group(1)) if c.strip()}
            if codes:
                suppressed[idx] = codes
    return suppressed


def is_suppressed(noqa: dict[int, set[str]], line: int, rule: str) -> bool:
    codes = noqa.get(line)
    return bool(codes and (rule in codes or "all" in codes))


_C_TOKEN_RE = re.compile(
    r"//[^\n]*"
    r"|/\*[\s\S]*?\*/"
    r"|\"(?:\\.|[^\"\\\n])*\""
    r"|'(?:\\.|[^'\\\n])*'"
)


def strip_c_comments_and_strings(text: str, keep_strings: bool = False) -> str:
    """Replace C comments (and optionally strings/chars) with spaces, preserving newlines."""

    def _repl(match: re.Match[str]) -> str:
        s = match.group(0)
        if keep_strings and s[0] in ("'", '"'):
            return s
        return re.sub(r"[^\n]", " ", s)

    return _C_TOKEN_RE.sub(_repl, text)


def expand_globs(repo: Path, patterns: tuple[str, ...]) -> list[str]:
    found: set[str] = set()
    for pat in patterns:
        for abs_p in glob.glob(str(repo / pat), recursive=True):
            p = Path(abs_p)
            if p.is_file():
                rel = p.relative_to(repo).as_posix()
                if rel not in EXCLUDED_PYTHON_C:
                    found.add(rel)
    return sorted(found)


_COMMENT_TOKEN_RE = re.compile(
    r"//[^\n]*"
    r"|/\*[\s\S]*?\*/"
    r"|\"(?:\\.|[^\"\\])*\""
    r"|'(?:\\.|[^'\\\n])*'"
)

_STYLE_C_H_GLOBS = (
    "Python/jit/core/*.c",
    "Python/jit/core/platform.h",
    "Python/jit/core/platform/*.c",
    "Python/jit/core/api/*.h",
    "Python/jit/ir/*.c",
    "Python/jit/ir/api/*.h",
    "Python/jit/target/*.c",
    "Python/jit/target/api/*.h",
    "Python/jit/backends/x86_64/*.c",
    "Python/jit/backends/x86_64/*.h",
    "Python/jit/backends/aarch64/*.c",
    "Python/jit/backends/aarch64/*.h",
    "Python/jit/method/*.c",
    "Python/jit/method/*.h",
    "Python/jit/method/api/*.h",
    "Python/jit/method/lower/*.c",
    "Python/jit/method/lower/*.h",
    "Python/jit/method/runtime/*.c",
    "Python/jit/method/passes/*.c",
    "Python/jit/trace/*.c",
    "Python/jit/trace/*.h",
    "Python/jit/trace/api/*.h",
    "Python/jit/trace/passes/*.c",
    "Python/regcfg/*.c",
    "Python/regcfg/internal.h",
    "Python/ir.c",
    "Python/ir_assemble.c",
    "Python/frozen_ir.c",
    "Python/rop_bind.c",
    "Python/rop_externs_attr.c",
    "Python/rop_externs_frame.c",
    "Python/rop_externs_ops.c",
    "Objects/value_ops.c",
    "Objects/value_pairs.c",
    "Include/internal/pycore_jit*.h",
    "Include/internal/pycore_ir*.h",
    "Include/internal/pycore_rop*.h",
    "Include/internal/pycore_value*.h",
)

_STYLE_ROP_GLOBS = (
    "Python/register_ops/*.rop",
    "Python/register_ops/lib/*.rop",
    "Objects/listobject.rop",
)

_STYLE_PASS_GLOBS = (
    "Python/jit/method/passes/*.c",
    "Python/jit/trace/passes/*.c",
)

_STYLE_EXTRA_FILES = (
    "Python/jit/ir/intrinsics.def",
    "Python/jit/trace/passes/pass_template.c.txt",
)

_STYLE_GENERATED_RE = re.compile(
    r"^(?://|/\*|\s*\*)\s*(?:This file is (?:auto-?)?generated\b|Auto-?generated by\b|Do not edit\b)",
    re.IGNORECASE | re.MULTILINE,
)


def _matches_file_filter(rel: str, file_filter: tuple[str, ...] | None) -> bool:
    if not file_filter:
        return True
    for spec in file_filter:
        if rel == spec:
            return True
        if spec.endswith("/") and rel.startswith(spec):
            return True
        if rel.startswith(spec + "/"):
            return True
        if fnmatch.fnmatch(rel, spec):
            return True
    return False


class FileCache:
    """Read and pre-strip each file at most once."""

    def __init__(self, repo: Path, file_filter: tuple[str, ...] | None = None) -> None:
        self.repo = repo
        self.file_filter = file_filter
        self._raw: dict[str, str] = {}
        self._raw_lines: dict[str, list[str]] = {}
        self._noqa: dict[str, dict[int, set[str]]] = {}
        self._code: dict[str, str] = {}
        self._code_lines: dict[str, list[str]] = {}
        self._code_keep_strings_lines: dict[str, list[str]] = {}
        self._comment_lines: dict[str, list[tuple[int, str]]] = {}
        self._style_sets: dict[str, list[str]] = {}

    def raw(self, rel: str) -> str:
        if rel not in self._raw:
            text = (self.repo / rel).read_text(encoding="utf-8", errors="replace")
            self._raw[rel] = text
            lines = text.splitlines()
            self._raw_lines[rel] = lines
            self._noqa[rel] = extract_noqa(lines)
        return self._raw[rel]

    def raw_lines(self, rel: str) -> list[str]:
        self.raw(rel)
        return self._raw_lines[rel]

    def noqa(self, rel: str) -> dict[int, set[str]]:
        self.raw(rel)
        return self._noqa[rel]

    def code(self, rel: str) -> str:
        if rel not in self._code:
            stripped = strip_c_comments_and_strings(self.raw(rel))
            self._code[rel] = stripped
            self._code_lines[rel] = stripped.splitlines()
        return self._code[rel]

    def code_lines(self, rel: str) -> list[str]:
        self.code(rel)
        return self._code_lines[rel]

    def code_keep_strings_lines(self, rel: str) -> list[str]:
        if rel not in self._code_keep_strings_lines:
            stripped = strip_c_comments_and_strings(self.raw(rel), keep_strings=True)
            self._code_keep_strings_lines[rel] = stripped.splitlines()
        return self._code_keep_strings_lines[rel]

    def comment_lines(self, rel: str) -> list[tuple[int, str]]:
        """Return (1-based lineno, fragment) pairs for C/ROP comments, skipping string literals."""
        if rel not in self._comment_lines:
            text = self.raw(rel)
            out: list[tuple[int, str]] = []
            lineno = 1
            last_pos = 0
            for m in _COMMENT_TOKEN_RE.finditer(text):
                start = m.start()
                lineno += text.count("\n", last_pos, start)
                last_pos = start
                tok = m.group(0)
                if tok[0] == "/":
                    if tok.startswith("//"):
                        out.append((lineno, tok))
                    else:
                        for offset, frag in enumerate(tok.split("\n")):
                            out.append((lineno + offset, frag))
            self._comment_lines[rel] = out
        return self._comment_lines[rel]

    def is_style_generated(self, rel: str) -> bool:
        if rel.startswith("Python/jit/generated/") or os.path.basename(rel).startswith(
            "generated_"
        ):
            return True
        head = "\n".join(self.raw_lines(rel)[:5])
        return _STYLE_GENERATED_RE.search(head) is not None

    def _filter_style(self, rels: list[str]) -> list[str]:
        return [
            r
            for r in rels
            if _matches_file_filter(r, self.file_filter) and not self.is_style_generated(r)
        ]

    def style_c_h(self) -> list[str]:
        if "c_h" not in self._style_sets:
            self._style_sets["c_h"] = self._filter_style(
                expand_globs(self.repo, _STYLE_C_H_GLOBS)
            )
        return self._style_sets["c_h"]

    def style_headers(self) -> list[str]:
        if "headers" not in self._style_sets:
            self._style_sets["headers"] = [
                r for r in self.style_c_h() if r.endswith(".h")
            ]
        return self._style_sets["headers"]

    def style_rop(self) -> list[str]:
        if "rop" not in self._style_sets:
            self._style_sets["rop"] = self._filter_style(
                expand_globs(self.repo, _STYLE_ROP_GLOBS)
            )
        return self._style_sets["rop"]

    def style_passes(self) -> list[str]:
        if "passes" not in self._style_sets:
            self._style_sets["passes"] = self._filter_style(
                expand_globs(self.repo, _STYLE_PASS_GLOBS)
            )
        return self._style_sets["passes"]

    def style_all(self) -> list[str]:
        if "all" not in self._style_sets:
            extras = [
                r
                for r in _STYLE_EXTRA_FILES
                if (self.repo / r).is_file()
                and _matches_file_filter(r, self.file_filter)
                and not self.is_style_generated(r)
            ]
            self._style_sets["all"] = sorted(
                set(self.style_c_h()) | set(self.style_rop()) | set(extras)
            )
        return self._style_sets["all"]


# ---------------------------------------------------------------------------
# Check 1: pj-raw-x64-outside-asm
# ---------------------------------------------------------------------------
_ASM_BYTE_RE = re.compile(r"\b_PyJitAsm_Byte\s*\(")
_ASM_ALLOWED = frozenset(
    {
        "Python/jit/core/asm.c",
        "Python/jit/core/api/jit_asm.h",
        # Legacy flat layout
        "Python/jit_x64_asm.h",
        "Python/jit_asm.c",
        "Python/jit/jit_asm.c",
        "Include/internal/pycore_jit_asm.h",
    }
)


def _is_asm_allowed(rel: str) -> bool:
    if rel in _ASM_ALLOWED:
        return True
    if rel.startswith("Python/jit/backends/"):
        name = Path(rel).name
        if name.endswith("_asm.h") or name == "asm.h":
            return True
    return False


def is_generated_file(rel: str, cache: FileCache) -> bool:
    if os.path.basename(rel).startswith("generated_"):
        return True
    head = "\n".join(cache.raw_lines(rel)[:3])
    return "This file is generated" in head or "Do not edit!" in head


def check_raw_x64_outside_asm(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-raw-x64-outside-asm"
    files = expand_globs(
        repo,
        (
            "Python/*.c",
            "Python/*.h",
            "Python/jit/**/*.c",
            "Python/jit/**/*.h",
            "Include/internal/pycore_jit*.h",
            "Include/internal/pycore_method_jit*.h",
            "Include/internal/pycore_trace*.h",
        ),
    )
    findings: list[Finding] = []
    for rel in files:
        if _is_asm_allowed(rel) or is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if _ASM_BYTE_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message="_PyJitAsm_Byte() call outside backend asm header or jit/core/asm.c",
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 2: pj-consumer-policy-in-shared
# ---------------------------------------------------------------------------
_CONSUMER_LEAK_RE = re.compile(r"_PyMethodJit_\w*|->method_jit\b|\btpl_off\b")


def check_consumer_policy_in_shared(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-consumer-policy-in-shared"
    files = expand_globs(
        repo,
        (
            # Stage A shared layers (excludes core/jit.c coordinator & backends/*/method.c)
            "Python/jit/core/asm.c",
            "Python/jit/core/config.c",
            "Python/jit/core/log.c",
            "Python/jit/core/memory.c",
            "Python/jit/core/policy.c",
            "Python/jit/core/unwind.c",
            "Python/jit/core/zone.c",
            "Python/jit/core/api/*.h",
            "Python/jit/ir/**/*.c",
            "Python/jit/ir/**/*.h",
            "Python/jit/target/*.c",
            "Python/jit/target/api/jit_target.h",
            "Python/jit/target/api/jit_trace_target.h",
            "Python/jit/trace/**/*.c",
            "Python/jit/trace/**/*.h",
            "Python/jit/backends/*/masm.c",
            "Python/jit/backends/*/unwind.c",
            "Python/jit/backends/*/trace*.c",
            # Legacy flat layout
            "Python/trace_*.c",
            "Python/jit_*.c",
            "Python/jit/passes/trace/*.c",
            "Python/jit/jit_*.c",
            "Python/jit/backends/*/trace_*.c",
            "Python/jit/backends/*/jit_*.c",
            "Include/internal/pycore_jit_target.h",
        ),
    )
    findings: list[Finding] = []
    for rel in files:
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            m = _CONSUMER_LEAK_RE.search(line)
            if m and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.95,
                        message=f"Method-JIT consumer reference `{m.group(0)}` in shared layer",
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 3: pj-target-leak
# ---------------------------------------------------------------------------
_TARGET_LEAK_RE = re.compile(
    r"(?:\b(?:RAX|RBX|RCX|RDX|RSI|RDI|RSP|RBP|R8|R9|R10|R11|R12|R13|R14|R15|__x86_64__)\b|\bx64_\w*)"
)
_BACKEND_INCLUDE_RE = re.compile(
    r'^\s*#\s*include\s*[<"]((?:[^>"]*/)?jit_x64_[^>"]*\.h|[^>"]*\bbackends/[^>"]*)[>"]'
)


def check_target_leak(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-target-leak"
    files = expand_globs(repo, GENERIC_COMPILER_GLOBS)
    findings: list[Finding] = []
    for rel in files:
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            m = _TARGET_LEAK_RE.search(line)
            if m and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.95,
                        message=f"target-specific token `{m.group(0)}` in generic compiler module",
                    )
                )

    # Mechanical include boundary: no file outside Python/jit/backends/ may
    # include any header from backends/ or jit_x64_*.h (legacy flat backend
    # files are exempted only when Python/jit/backends/ does not yet exist).
    has_backends_dir = (repo / "Python/jit/backends").is_dir()
    inc_files = expand_globs(
        repo,
        (
            "Python/*.c",
            "Python/*.h",
            "Python/jit/**/*.c",
            "Python/jit/**/*.h",
            "Include/internal/*.h",
        ),
    )
    for rel in inc_files:
        if rel.startswith("Python/jit/backends/"):
            continue
        if not has_backends_dir and rel in _LEGACY_BACKEND_FILES:
            continue
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_keep_strings_lines(rel), 1):
            m = _BACKEND_INCLUDE_RE.match(line)
            if m and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            f"backend header `{m.group(1)}` included outside "
                            f"Python/jit/backends/"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 4: pj-missing-fast-path-debug-parity
# ---------------------------------------------------------------------------
_PP_IF_DEBUG_RE = re.compile(
    r"^\s*#\s*(?:ifdef\s+Py_(?:REF_)?DEBUG\b|if\b.*\bdefined\s*\(\s*Py_(?:REF_)?DEBUG\s*\))"
)
_PP_IF_ANY_RE = re.compile(r"^\s*#\s*if(?:def|ndef)?\b")
_PP_ELSE_RE = re.compile(r"^\s*#\s*(?:else|elif)\b")
_PP_ENDIF_RE = re.compile(r"^\s*#\s*endif\b")
_DEBUG_BAIL_RE = re.compile(r"\breturn\s+0\s*;|\bPy_UNREACHABLE\s*\(")


def check_missing_fast_path_debug_parity(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-missing-fast-path-debug-parity"
    files = expand_globs(
        repo,
        (
            "Python/method_*.c",
            "Python/trace_*.c",
            "Python/jit_*.c",
            "Python/jit.c",
            "Python/jit/**/*.c",
        ),
    )
    findings: list[Finding] = []
    for rel in files:
        # Debug/assert-only IR verifiers have no production fast path to bypass.
        if rel in (
            "Python/jit/ir/verify.c",
            "Python/jit/trace/passes/verify.c",
            "Python/jit/method/passes/verify.c",
            # Legacy paths
            "Python/trace_verify.c",
            "Python/jit/passes/trace/verify.c",
            "Python/jit/passes/method/verify.c",
        ):
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        # Stack of (is_debug_if_branch, start_line)
        stack: list[tuple[bool, int]] = []
        for lineno, line in enumerate(lines, 1):
            if _PP_IF_DEBUG_RE.match(line):
                stack.append((True, lineno))
                continue
            if _PP_IF_ANY_RE.match(line):
                stack.append((False, lineno))
                continue
            if _PP_ELSE_RE.match(line):
                if stack:
                    _, start = stack[-1]
                    # Only track the #ifdef Py_(REF_)?DEBUG true branch
                    stack[-1] = (False, start)
                continue
            if _PP_ENDIF_RE.match(line):
                if stack:
                    stack.pop()
                continue
            if stack and any(is_dbg for is_dbg, _ in stack):
                m = _DEBUG_BAIL_RE.search(line)
                if m and not is_suppressed(noqa, lineno, rule):
                    dbg_start = next(st for is_dbg, st in reversed(stack) if is_dbg)
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.90,
                            message=(
                                f"`{m.group(0).strip()}` inside #ifdef Py_(REF_)?DEBUG "
                                f"(line {dbg_start}) may bypass production fast path in debug builds"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 5: pj-shotgun-op-enum
# ---------------------------------------------------------------------------
_JIT_ENUM_RE = re.compile(r"\b(_PyJIT_(?:OP|FIELD)_[A-Za-z0-9_]+|ROP_NUMERIC_NB_[A-Za-z0-9_]+)\b")
_SHOTGUN_WINDOW = 8
_SHOTGUN_MIN_SYMBOLS = 3


def _pipeline_role(rel: str) -> str:
    """Group files by compiler pipeline role so distinct phases (e.g., lower vs verify)
    don't false-positive on each other while sibling tiers/passes still flag."""
    name = Path(rel).name
    if name in ("trace_x64_lower.c", "trace_x64.c", "method_x64.c") or (
        rel.startswith("Python/jit/backends/") and name.endswith(".c")
    ):
        return "lower"
    if (
        name in ("trace_verify.c", "trace_ir.c", "trace_eval.c")
        or rel in (
            "Python/jit/ir/ir.c",
            "Python/jit/ir/verify.c",
            "Python/jit/trace/eval.c",
            "Python/jit/trace/passes/analysis.c",
            "Python/jit/method/passes/verify.c",
            "Python/jit/trace/passes/verify.c",
        )
        or (rel.startswith("Python/jit/passes/") and name == "verify.c")
    ):
        return rel if rel.startswith("Python/jit/") else name
    if (
        name in (
            "method_expand.c", "method_inline.c", "method_inline_plan.c",
            "method_inline_vframe.c", "method_inline_call.c", "method_plan.c",
            "method_tpl_analyze.c", "method_special.c",
            "method_special_containers.c", "method_special_calls.c",
            "trace_expand.c", "trace_expand_calls.c",
            "trace_expand_spans.c", "trace_reduce.c",
        )
        or (
            rel.startswith("Python/jit/method/")
            and name in (
                "expand.c", "expand.h", "inline.h", "inline_plan.c",
                "inline_vframe.c", "inline_call.c", "plan.c",
                "tpl_analyze.c", "special.h",
            )
        )
        or (
            rel.startswith("Python/jit/method/lower/")
            and (name.endswith(".c") or name.endswith(".h"))
        )
        or (
            rel.startswith("Python/jit/method/runtime/")
            and name.endswith(".c")
        )
        or (
            rel.startswith("Python/jit/trace/")
            and name in (
                "expand.c", "expand_calls.c", "expand_spans.c", "reduce.c",
            )
        )
    ):
        return "expand_plan"
    if (
        name in (
            "method_ebb.c", "method_opt.c", "method_pea.c", "method_regalloc.c",
            "trace_fold.c", "trace_facts.c", "trace_rc.c", "trace_sink.c",
            "trace_mem.c", "method_codegen.c",
        )
        or rel in ("Python/jit/method/ebb.c", "Python/jit/method/codegen.c")
        or (rel.startswith("Python/jit/method/passes/") and name.endswith(".c"))
        or (rel.startswith("Python/jit/trace/passes/") and name.endswith(".c"))
        or (rel.startswith("Python/jit/passes/method/") and name.endswith(".c"))
        or (rel.startswith("Python/jit/passes/trace/") and name.endswith(".c"))
    ):
        return "opt_ebb"
    return "other"


def _collect_clusters(lines: list[str], prefix: str) -> list[tuple[int, int, frozenset[str]]]:
    """Find merged line-span clusters with >=3 distinct symbols within 8-line windows."""
    # Record (line, sym) occurrences
    occ: list[tuple[int, str]] = []
    for lineno, line in enumerate(lines, 1):
        for m in _JIT_ENUM_RE.finditer(line):
            sym = m.group(1)
            if sym.startswith(prefix):
                occ.append((lineno, sym))
    if len(occ) < _SHOTGUN_MIN_SYMBOLS:
        return []

    # Sliding window of <= _SHOTGUN_WINDOW lines; merge overlapping dense spans
    raw_spans: list[tuple[int, int, set[str]]] = []
    n = len(occ)
    j = 0
    for i in range(n):
        start_line = occ[i][0]
        while j < n and occ[j][0] - start_line < _SHOTGUN_WINDOW:
            j += 1
        syms = {occ[k][1] for k in range(i, j)}
        if len(syms) >= _SHOTGUN_MIN_SYMBOLS:
            end_line = occ[j - 1][0]
            if raw_spans and start_line <= raw_spans[-1][1] + 1:
                prev_s, prev_e, prev_syms = raw_spans[-1]
                raw_spans[-1] = (prev_s, max(prev_e, end_line), prev_syms | syms)
            else:
                raw_spans.append((start_line, end_line, syms))
    return [(s, e, frozenset(syms)) for s, e, syms in raw_spans]


def check_shotgun_op_enum(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-shotgun-op-enum"
    files = expand_globs(
        repo,
        (
            "Python/method_*.c",
            "Python/trace_*.c",
            "Python/jit*.c",
            "Python/jit/**/*.c",
            "Python/jit/*/api/*.h",
            "Python/specialize*.c",
            "Include/internal/pycore_jit*.h",
            "Include/internal/pycore_method_jit*.h",
            "Include/internal/pycore_trace*.h",
        ),
    )
    findings: list[Finding] = []
    for prefix in ("_PyJIT_OP_", "_PyJIT_FIELD_", "ROP_NUMERIC_NB_"):
        # file -> list of (start_line, end_line, syms)
        per_file: dict[str, list[tuple[int, int, frozenset[str]]]] = {}
        # symbol -> list of (rel, cluster_idx)
        sym_index: dict[str, list[tuple[str, int]]] = defaultdict(list)

        for rel in files:
            if is_generated_file(rel, cache):
                continue
            clusters = _collect_clusters(cache.code_lines(rel), prefix)
            if clusters:
                per_file[rel] = clusters
                for ci, (_, _, syms) in enumerate(clusters):
                    for s in syms:
                        sym_index[s].append((rel, ci))

        # Find pairs of clusters in distinct files sharing >= 3 distinct symbols
        # Group by canonical shared symbol set so we emit once per shared cluster
        reported_keys: set[tuple[str, int]] = set()
        cluster_peers: dict[tuple[str, int], dict[tuple[str, int], frozenset[str]]] = defaultdict(dict)

        for rel, clusters in per_file.items():
            for ci, (_, _, syms) in enumerate(clusters):
                # Count shared symbols against candidate clusters in other files
                overlap: dict[tuple[str, int], int] = defaultdict(int)
                for s in syms:
                    for orel, oci in sym_index[s]:
                        if orel != rel:
                            overlap[(orel, oci)] += 1
                my_role = _pipeline_role(rel)
                for (orel, oci), cnt in overlap.items():
                    if cnt >= _SHOTGUN_MIN_SYMBOLS:
                        other_syms = per_file[orel][oci][2]
                        shared = syms & other_syms
                        if len(shared) < _SHOTGUN_MIN_SYMBOLS:
                            continue
                        same_role = (my_role == _pipeline_role(orel))
                        union_sz = len(syms | other_syms)
                        jaccard = len(shared) / union_sz if union_sz else 0.0
                        # Flag sibling pipeline roles, or small high-Jaccard allowlists across any role
                        if same_role or (len(shared) <= 6 and jaccard >= 0.75):
                            cluster_peers[(rel, ci)][(orel, oci)] = shared

        # Emit one finding per participating cluster (ordered deterministically)
        for (rel, ci) in sorted(cluster_peers.keys()):
            start_line, end_line, _ = per_file[rel][ci]
            noqa = cache.noqa(rel)
            if any(is_suppressed(noqa, ln, rule) for ln in range(start_line, end_line + 1)):
                continue
            if (rel, ci) in reported_keys:
                continue
            reported_keys.add((rel, ci))
            peers = cluster_peers[(rel, ci)]
            # Pick peer with largest overlap for concise summary
            best_peer, best_shared = max(
                peers.items(), key=lambda kv: (len(kv[1]), kv[0])
            )
            peer_desc = ", ".join(
                f"{orel}:{per_file[orel][oci][0]}"
                for orel, oci in sorted(peers.keys())[:3]
            )
            if len(peers) > 3:
                peer_desc += f" (+{len(peers) - 3} more)"
            sample = ", ".join(sorted(best_shared)[:3])
            if len(best_shared) > 3:
                sample += f", +{len(best_shared) - 3}"
            findings.append(
                Finding(
                    path=rel,
                    line=start_line,
                    rule=rule,
                    confidence=0.80,
                    message=(
                        f"{len(best_shared)} shared {prefix}* literals ({sample}) "
                        f"in L{start_line}-L{end_line} also clustered in {peer_desc}"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 6: pj-overloaded-function
# ---------------------------------------------------------------------------
_OVERLOAD_MAX_LOC = 250
_OVERLOAD_MAX_DEPTH = 6
_SWITCH_EXEMPT_RATIO = 0.70

_FUNC_NAME_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)\s*\([^;]*\)\s*$")
_NON_FUNC_PREFIXES = frozenset(
    {"if", "for", "while", "switch", "else", "do", "struct", "union", "enum", "typedef", "return"}
)


def _extract_func_name(lines: list[str], brace_line_idx: int) -> str | None:
    """Heuristically extract C function name for a top-level `{` at 0-based brace_line_idx."""
    # Look back up to 8 non-empty lines for the signature ending with `)`
    chunk: list[str] = []
    for k in range(brace_line_idx, max(-1, brace_line_idx - 10), -1):
        s = lines[k].strip()
        if not s:
            if chunk:
                break
            continue
        if s.startswith("#"):
            break
        chunk.append(s)
        if k < brace_line_idx and (s.endswith(";") or s.endswith("}") or s.endswith("{")):
            chunk.pop()
            break
    header = " ".join(reversed(chunk))
    # Strip trailing `{`
    if header.endswith("{"):
        header = header[:-1].rstrip()
    # Reject struct/enum/union/array initializers (`= {`) or macro definitions
    if "=" in header or not header.endswith(")"):
        return None
    # Walk backwards over balanced (...) to find identifier before `(`
    depth = 0
    paren_start = -1
    for idx in range(len(header) - 1, -1, -1):
        ch = header[idx]
        if ch == ")":
            depth += 1
        elif ch == "(":
            depth -= 1
            if depth == 0:
                paren_start = idx
                break
    if paren_start <= 0:
        return None
    prefix = header[:paren_start].rstrip()
    m = re.search(r"([A-Za-z_][A-Za-z0-9_]*)$", prefix)
    if not m:
        return None
    name = m.group(1)
    if name in _NON_FUNC_PREFIXES:
        return None
    return name


def _analyze_c_functions(code_lines: list[str]) -> list[dict[str, object]]:
    """Parse top-level C function spans, max brace depth, and top-level switch coverage."""
    results: list[dict[str, object]] = []
    depth = 0
    in_func = False
    func_name = ""
    func_start = 0
    max_depth = 0
    max_depth_line = 0
    # Track dominant `switch (...) { ... }` at depth 1 or 2 (incl. loop-wrapped dispatchers)
    # and exempt `case ...: {` scoping blocks from control-flow nesting depth.
    pending_switch = False
    pending_switch_depth = 0
    switch_start: int | None = None
    switch_depth = 0
    max_switch_lines = 0
    case_brace_depths: list[int] = []

    for idx, line in enumerate(code_lines):
        lineno = idx + 1
        stripped = line.strip()
        if stripped.startswith("#"):
            continue
        if in_func and depth in (1, 2) and switch_start is None and re.search(r"\bswitch\s*\(", stripped):
            pending_switch = True
            pending_switch_depth = depth
        is_case_block = bool(re.match(r"^(?:case\b[^:]*:|default\s*:)\s*\{", stripped))

        for ch in line:
            if ch == "{":
                if depth == 0:
                    name = _extract_func_name(code_lines, idx)
                    if name is not None:
                        in_func = True
                        func_name = name
                        func_start = lineno
                        max_depth = 1
                        max_depth_line = lineno
                        pending_switch = False
                        pending_switch_depth = 0
                        switch_start = None
                        switch_depth = 0
                        max_switch_lines = 0
                        case_brace_depths = []
                elif in_func and pending_switch and depth == pending_switch_depth:
                    switch_start = lineno
                    switch_depth = depth
                    pending_switch = False
                depth += 1
                if in_func and is_case_block:
                    case_brace_depths.append(depth)
                    is_case_block = False
                effective_depth = depth - len(case_brace_depths)
                if in_func and effective_depth > max_depth:
                    max_depth = effective_depth
                    max_depth_line = lineno
            elif ch == "}":
                if in_func and case_brace_depths and case_brace_depths[-1] == depth:
                    case_brace_depths.pop()
                if depth > 0:
                    depth -= 1
                if in_func and switch_start is not None and depth == switch_depth:
                    sw_len = lineno - switch_start + 1
                    if sw_len > max_switch_lines:
                        max_switch_lines = sw_len
                    switch_start = None
                if in_func and depth == 0:
                    loc = lineno - func_start + 1
                    # Inner nesting depth relative to function body (function `{` is depth 1)
                    body_depth = max_depth - 1
                    results.append(
                        {
                            "name": func_name,
                            "start": func_start,
                            "end": lineno,
                            "loc": loc,
                            "max_depth": body_depth,
                            "max_depth_line": max_depth_line,
                            "switch_ratio": (max_switch_lines / loc) if loc > 0 else 0.0,
                        }
                    )
                    in_func = False
        # Clear pending_switch if a `;` ended a non-switch statement on same line
        if in_func and switch_start is None and ";" in stripped and depth == pending_switch_depth:
            pending_switch = False

    return results


def check_overloaded_function(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-overloaded-function"
    files = expand_globs(
        repo,
        (
            "Python/method_*.c",
            "Python/trace_*.c",
            "Python/jit*.c",
            "Python/jit/**/*.c",
            "Python/regcfg/*.c",
            "Python/specialize*.c",
        ),
    )
    findings: list[Finding] = []
    for rel in files:
        noqa = cache.noqa(rel)
        funcs = _analyze_c_functions(cache.code_lines(rel))
        for fn in funcs:
            start = int(fn["start"])
            loc = int(fn["loc"])
            body_depth = int(fn["max_depth"])
            depth_line = int(fn["max_depth_line"])
            sw_ratio = float(fn["switch_ratio"])
            name = str(fn["name"])

            if is_suppressed(noqa, start, rule) or is_suppressed(noqa, max(1, start - 1), rule):
                continue

            too_long = loc > _OVERLOAD_MAX_LOC and sw_ratio <= _SWITCH_EXEMPT_RATIO
            too_deep = body_depth > _OVERLOAD_MAX_DEPTH
            if not (too_long or too_deep):
                continue

            reasons: list[str] = []
            if too_long:
                reasons.append(f"{loc} LOC (>{_OVERLOAD_MAX_LOC}, switch={sw_ratio:.0%})")
            if too_deep:
                reasons.append(f"brace depth {body_depth} (>{_OVERLOAD_MAX_DEPTH} at L{depth_line})")
            findings.append(
                Finding(
                    path=rel,
                    line=start,
                    rule=rule,
                    confidence=0.78,
                    message=f"`{name}`: {', '.join(reasons)} — apply intent test",
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 7: pj-rop-init-drift
# ---------------------------------------------------------------------------
_LAYOUT_HDR_RE = re.compile(r"^\s*layout\s+([A-Za-z_][A-Za-z0-9_]*)\b[^{]*\{")
_FIELD_DECL_RE = re.compile(
    r"^\s*([A-Za-z_][A-Za-z0-9_]*)\s*:\s*([A-Za-z0-9_<>,\s]+?)\s+(init|mutable|atomic|acquire|shared)\s+c\b"
)
_IS_IMMUTABLE_FN_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*_is_immutable)\s*\(")
_CASE_FIELD_RE = re.compile(r"\bcase\s+(_PyJIT_FIELD_([A-Za-z0-9_]+))\s*:")


def _is_scalar_non_owned_non_word_type(type_expr: str) -> bool:
    """Match _PyJitField_IsImmutable(): is_init && SCALAR && !owned && rep != WORD."""
    t = type_expr.strip()
    if t.startswith("Own<") or t.startswith("Inline<") or t.startswith("Array<"):
        return False
    if t in ("V", "G", "Maybe<V>"):
        return False
    return True


def parse_rop_init_immutable_fields(repo: Path, cache: FileCache) -> set[str]:
    """Return `_PyJIT_FIELD_<Layout>_<field>` names that are init scalar non-owned non-WORD."""
    rel = "Python/register_ops/lib/layouts.rop"
    if not (repo / rel).is_file():
        return set()
    immutable: set[str] = set()
    cur_layout: str | None = None
    brace_depth = 0
    for line in cache.code_lines(rel):
        if cur_layout is None:
            m = _LAYOUT_HDR_RE.match(line)
            if m:
                cur_layout = m.group(1)
                brace_depth = line.count("{") - line.count("}")
                if brace_depth <= 0:
                    cur_layout = None
            continue
        m = _FIELD_DECL_RE.match(line)
        if m:
            fname, ftype, mut = m.group(1), m.group(2), m.group(3)
            if mut == "init" and _is_scalar_non_owned_non_word_type(ftype):
                immutable.add(f"_PyJIT_FIELD_{cur_layout}_{fname}")
        brace_depth += line.count("{") - line.count("}")
        if brace_depth <= 0:
            cur_layout = None
    return immutable


def check_rop_init_drift(repo: Path, cache: FileCache) -> list[Finding]:
    rule = "pj-rop-init-drift"
    rop_immutable = parse_rop_init_immutable_fields(repo, cache)
    if not rop_immutable:
        return []

    files = expand_globs(
        repo,
        (
            "Python/method_*.c",
            "Python/trace_*.c",
            "Python/jit*.c",
            "Python/jit/**/*.c",
            "Python/jit/**/*.h",
            "Python/specialize*.c",
            "Include/internal/pycore_jit*.h",
            "Include/internal/pycore_method_jit*.h",
            "Include/internal/pycore_trace*.h",
        ),
    )
    findings: list[Finding] = []
    for rel in files:
        if is_generated_file(rel, cache):
            continue
        code_lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        n = len(code_lines)
        i = 0
        while i < n:
            m_fn = _IS_IMMUTABLE_FN_RE.search(code_lines[i])
            if not m_fn:
                i += 1
                continue
            fn_name = m_fn.group(1)
            # Find opening `{` of this function (skip declarations ending with `;`)
            j = i
            found_body = False
            while j < min(n, i + 6):
                if ";" in code_lines[j] and "{" not in code_lines[j]:
                    break
                if "{" in code_lines[j]:
                    found_body = True
                    break
                j += 1
            if not found_body:
                i += 1
                continue
            # Scan function body tracking brace depth
            depth = 0
            in_switch = False
            switch_depth = 0
            k = j
            while k < n:
                line = code_lines[k]
                if not in_switch and re.search(r"\bswitch\s*\(", line):
                    in_switch = True
                    switch_depth = depth
                for ch in line:
                    if ch == "{":
                        depth += 1
                    elif ch == "}":
                        depth -= 1
                if in_switch:
                    for cm in _CASE_FIELD_RE.finditer(line):
                        field_sym = cm.group(1)
                        lineno = k + 1
                        if field_sym in rop_immutable and not is_suppressed(noqa, lineno, rule):
                            findings.append(
                                Finding(
                                    path=rel,
                                    line=lineno,
                                    rule=rule,
                                    confidence=0.95,
                                    message=(
                                        f"`{field_sym}` manually listed in `{fn_name}` switch, "
                                        f"but already `init` scalar non-owned in layouts.rop "
                                        f"(_PyJitField_IsImmutable)"
                                    ),
                                )
                            )
                    if depth <= switch_depth and "}" in line:
                        in_switch = False
                k += 1
                if depth <= 0:
                    break
            i = k
    return findings


# ---------------------------------------------------------------------------
# Check 8: pj-include-firewall
# ---------------------------------------------------------------------------
_INCLUDE_QUOTE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"')

_JIT_INTERNAL_HEADERS = frozenset(
    {
        "jit_asm.h",
        "jit_log.h",
        "jit_osr.h",
        "jit_pipeline.h",
        "jit_policy.h",
        "jit_zone.h",
        "jit_ir.h",
        "jit_facts.h",
        "jit_simplify.h",
        "jit_intrinsics.h",
        "jit_intrinsic_emit.h",
        "jit_pass.h",
        "jit_trace_pass.h",
        "jit_template.h",
        "jit_target.h",
        "jit_method_target.h",
        "jit_trace_target.h",
        "jit_method.h",
        "jit_trace.h",
        "generated_jit_ops.h",
        "generated_jit_views.h",
        "generated_jit_templates.h",
        "generated_jit_ops.c.h",
        "generated_jit_rules.c.h",
        "generated_jit_patterns.c.h",
        "generated_jit_machine.c.h",
        "generated_jit_x64.c.h",
    }
)


def _is_in_jit_tree(rel: str) -> bool:
    return rel.startswith("Python/jit/") or rel.startswith("Python/regcfg/")


def check_include_firewall(repo: Path, cache: FileCache) -> list[Finding]:
    """Enforce compile-time -I subsystem boundaries and reject ../ escapes."""
    rule = "pj-include-firewall"
    if not (repo / "Python/jit/core").is_dir():
        return []

    files = expand_globs(
        repo,
        (
            "Python/*.c",
            "Python/*.h",
            "Python/jit/**/*.c",
            "Python/jit/**/*.h",
            "Python/regcfg/**/*.c",
            "Python/regcfg/**/*.h",
            "Include/internal/*.h",
            "Objects/**/*.c",
            "Objects/**/*.h",
            "Modules/**/*.c",
            "Modules/**/*.h",
        ),
    )
    findings: list[Finding] = []
    for rel in files:
        if is_generated_file(rel, cache):
            continue
        # White-box internal CAPI test modules intentionally opt into JIT api/ headers.
        if rel == "Modules/_testinternalcapi.c" or rel.startswith("Modules/_testinternalcapi/"):
            continue
        noqa = cache.noqa(rel)
        in_jit = _is_in_jit_tree(rel)
        # Fast pre-filter for external CPython trees (Objects/, Modules/) to keep <1s runtime
        if not in_jit and (rel.startswith("Objects/") or rel.startswith("Modules/")):
            raw_text = cache.raw(rel)
            if "jit" not in raw_text and "regcfg" not in raw_text:
                continue
        for lineno, line in enumerate(cache.code_keep_strings_lines(rel), 1):
            m = _INCLUDE_QUOTE_RE.match(line)
            if not m or is_suppressed(noqa, lineno, rule):
                continue
            inc = m.group(1)
            base = os.path.basename(inc)

            # 1. Reject ../ escapes across JIT/RegCFG boundaries
            if ".." in Path(inc).parts and (
                in_jit or "jit" in inc or "regcfg" in inc
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=f"relative `../` include `{inc}` bypasses -I subsystem firewall",
                    )
                )
                continue

            # 2. External CPython files must not include private JIT or RegCFG headers
            if not in_jit:
                if (
                    base in _JIT_INTERNAL_HEADERS
                    or inc.startswith("jit/")
                    or inc.startswith("regcfg/")
                    or base == "regcfg_internal.h"
                ):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=1.00,
                            message=f"external file includes private JIT/RegCFG header `{inc}`",
                        )
                    )
                continue

            # 3. JIT TUs must not reach back into Python/ceval_{tail,shared}.h
            if rel.startswith("Python/jit/") and base in ("ceval_tail.h", "ceval_shared.h"):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=f"JIT TU includes `{inc}`; use `pycore_ceval_jit.h` facade instead",
                    )
                )
                continue

            # 4. Backends must never include method/ or trace/ private or api headers
            if rel.startswith("Python/jit/backends/") and (
                base in ("internal.h", "jit_method.h", "jit_trace.h", "jit_trace_pass.h")
                or inc.startswith("method/")
                or inc.startswith("trace/")
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=f"backend file includes consumer header `{inc}`; use `target/api/`",
                    )
                )
                continue

            # 5. Method-JIT / Trace-JIT mutual isolation
            if rel.startswith("Python/jit/method/") and (
                base in ("jit_trace.h", "jit_trace_pass.h", "asm.h", "masm.h")
                or inc.startswith("trace/")
                or inc.startswith("backends/")
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=f"Method-JIT file includes `{inc}` across subsystem firewall",
                    )
                )
                continue

            if rel.startswith("Python/jit/trace/") and (
                base in ("jit_method.h", "asm.h", "masm.h")
                or inc.startswith("method/")
                or inc.startswith("backends/")
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=f"Trace-JIT file includes `{inc}` across subsystem firewall",
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 9: pj-facade-bloat
# ---------------------------------------------------------------------------
_FACADE_ROOTS = (
    "Include/internal/pycore_jit.h",
    "Include/internal/pycore_jit_trace.h",
    "Include/internal/pycore_jit_method.h",
    "Include/internal/pycore_ceval_jit.h",
    "Include/internal/pycore_jit_config.h",
    "Include/internal/pycore_jit_memory.h",
    "Include/internal/pycore_jit_unwind.h",
)

_FACADE_FORBIDDEN = frozenset(
    {
        "generated_jit_views.h",
        "generated_jit_ops.h",
        "generated_jit_templates.h",
        "generated_jit_patterns.c.h",
        "jit_pipeline.h",
        "jit_policy.h",
        "jit_ir.h",
        "jit_facts.h",
        "jit_simplify.h",
        "jit_intrinsics.h",
        "jit_intrinsic_emit.h",
        "jit_pass.h",
        "jit_trace_pass.h",
        "jit_target.h",
        "jit_method_target.h",
        "jit_trace_target.h",
        "jit_trace.h",
        "jit_method.h",
        # Legacy names
        "pycore_jit_views.h",
        "pycore_jit_ops.h",
        "pycore_jit_ir.h",
        "pycore_jit_target.h",
        "pycore_trace.h",
        "pycore_method_jit.h",
    }
)


def _resolve_facade_include(repo: Path, cur_rel: str, inc: str) -> str | None:
    search_dirs = (
        Path(cur_rel).parent,
        Path("Include/internal"),
        Path("Include"),
        Path("Python/jit/core/api"),
        Path("Python/jit/ir/api"),
        Path("Python/jit/target/api"),
        Path("Python/jit/method/api"),
        Path("Python/jit/trace/api"),
        Path("Python/jit/generated"),
    )
    for d in search_dirs:
        cand = (d / inc).as_posix()
        if (repo / cand).is_file():
            return cand
    return None


def check_facade_bloat(repo: Path, cache: FileCache) -> list[Finding]:
    """Assert Include/internal/pycore_jit*.h facades never pull IR/views/ops/trace internals."""
    rule = "pj-facade-bloat"
    if not (repo / "Python/jit/core").is_dir():
        return []

    findings: list[Finding] = []
    for root in _FACADE_ROOTS:
        if not (repo / root).is_file():
            continue
        visited: set[str] = {root}
        # BFS queue: (header_rel, chain_list)
        queue: list[tuple[str, list[str]]] = [(root, [root])]
        while queue:
            cur, chain = queue.pop(0)
            noqa = cache.noqa(cur)
            for lineno, line in enumerate(cache.code_keep_strings_lines(cur), 1):
                m = _INCLUDE_QUOTE_RE.match(line)
                if not m or is_suppressed(noqa, lineno, rule):
                    continue
                inc = m.group(1)
                base = os.path.basename(inc)
                if base in _FACADE_FORBIDDEN:
                    via = " -> ".join(chain + [inc])
                    findings.append(
                        Finding(
                            path=cur,
                            line=lineno,
                            rule=rule,
                            confidence=1.00,
                            message=f"public runtime facade pulls internal JIT header `{base}` ({via})",
                        )
                    )
                    continue
                resolved = _resolve_facade_include(repo, cur, inc)
                if resolved and resolved not in visited:
                    visited.add(resolved)
                    queue.append((resolved, chain + [resolved]))
    return findings


# ---------------------------------------------------------------------------
# Check 10: pj-header-linkage-and-bloat
# ---------------------------------------------------------------------------
_STATIC_ALWAYS_INLINE_RE = re.compile(r"\bstatic\s+Py_ALWAYS_INLINE\b")
_ROP_BLOAT_INCLUDE_RE = re.compile(
    r'^\s*#\s*include\s*"(?:[^"]*/)?(pycore_rop_(?:rows|macros|leaves)\.h)"'
)
_ROP_BLOAT_ALLOWED_TUS = frozenset(
    {
        "Python/jit/ir/ir.c",
        "Python/jit/trace/exit.c",
    }
)


def check_header_linkage_and_bloat(repo: Path, cache: FileCache) -> list[Finding]:
    """Reject missing `inline` on static Py_ALWAYS_INLINE, pycore_rop_{rows,macros,leaves}.h
    in JIT headers/TUs outside the explicit allowlist, and pycore_jit_trace.h in method/."""
    rule = "pj-header-linkage-and-bloat"
    findings: list[Finding] = []

    hdr_files = expand_globs(
        repo,
        (
            "Include/**/*.h",
            "Python/jit/**/*.h",
            "Python/regcfg/**/*.h",
        ),
    )
    for rel in hdr_files:
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if _STATIC_ALWAYS_INLINE_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message="`static Py_ALWAYS_INLINE` missing `inline` (causes -Wattributes/-Wunused-function)",
                    )
                )

    jit_files = expand_globs(
        repo,
        (
            "Python/jit/**/*.h",
            "Python/jit/**/*.c",
        ),
    )
    for rel in jit_files:
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        is_method = rel.startswith("Python/jit/method/")
        allow_rop_bloat = rel in _ROP_BLOAT_ALLOWED_TUS
        for lineno, line in enumerate(cache.code_keep_strings_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if not allow_rop_bloat:
                m_rop = _ROP_BLOAT_INCLUDE_RE.match(line)
                if m_rop:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=1.00,
                            message=(
                                f"JIT file includes `{m_rop.group(1)}` outside allowlisted "
                                f"TUs ({', '.join(sorted(_ROP_BLOAT_ALLOWED_TUS))})"
                            ),
                        )
                    )
            if is_method:
                m_inc = _INCLUDE_QUOTE_RE.match(line)
                if m_inc and os.path.basename(m_inc.group(1)) == "pycore_jit_trace.h":
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=1.00,
                            message="Method-JIT file includes `pycore_jit_trace.h`; use `pycore_jit_config.h`",
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 11: pj-raw-layout-magic
# ---------------------------------------------------------------------------
_REFCNT_PACK_SHIFT_RE = re.compile(
    r"(?:_Py_OBJ_[A-Za-z0-9_]+|base_state\s*\|\s*fl_tag_)[^;\n]*<<\s*48\b"
)
_RAW_BYTE_OFF_CALL_RE = re.compile(
    r"\b(?:_PyMethodJit_Be(?:Load|Store)[A-Za-z0-9_]*At(?:Off)?|_pyjit_sink_(?:load|store)[a-z0-9_]*)\s*"
    r"\([^;\n]*,\s*(?:8|16|24|32|40|48|56|64)\s*(?:,|\))"
)
_SET_ASCII_RAW_SHIFT_RE = re.compile(r"\b[0-3]u?\s*<<\s*_Py_SET_ASCII_STATE_SHIFT\b")


def check_raw_layout_magic(repo: Path, cache: FileCache) -> list[Finding]:
    """Reject open-coded ob_refcnt_full flag packing, raw non-zero byte offsets in
    BeLoad/BeStore/_pyjit_sink_{load,store}, and raw _Py_SET_ASCII_STATE_SHIFT literals."""
    rule = "pj-raw-layout-magic"
    findings: list[Finding] = []

    jit_files = expand_globs(
        repo,
        (
            "Python/jit/**/*.c",
            "Python/jit/**/*.h",
        ),
    )
    for rel in jit_files:
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        allow_refcnt_pack = rel == "Python/jit/method/expand.h"
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if not allow_refcnt_pack and _REFCNT_PACK_SHIFT_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message="open-coded `ob_refcnt_full` << 48 packing; use `mj_pack_refcnt_full()` in expand.h",
                    )
                )
            if _RAW_BYTE_OFF_CALL_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.95,
                        message="raw non-zero byte-offset literal in memory access helper; use `offsetof(...)`/`sizeof(...)`",
                    )
                )
            if _SET_ASCII_RAW_SHIFT_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message="raw `_Py_SET_ASCII_STATE_SHIFT` literal; use `_Py_SET_ASCII_STATE_*` from pycore_setobject.h",
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 12: pj-raw-datastack-guard
# ---------------------------------------------------------------------------
_DATASTACK_OFFSETOF_RE = re.compile(
    r"\boffsetof\s*\(\s*PyThreadState\s*,\s*datastack_(?:top|limit)\s*\)"
)
_DATASTACK_ARITH_RE = re.compile(
    r"\bdatastack_limit\b[^;\n]*-[^;\n]*\bdatastack_top\b"
)
_DATASTACK_ARITH_ALLOWED_PREFIXES = (
    "Python/pystate.c",
    "Python/ceval",
    "Include/internal/pycore_interpframe.h",
)


def check_raw_datastack_guard(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid raw datastack_limit - datastack_top arithmetic outside core frame
    push helpers (pystate.c / ceval* / pycore_interpframe.h / ebb.c) and forbid
    raw offsetof(PyThreadState, datastack_{top,limit}) in Python/jit/method/."""
    rule = "pj-raw-datastack-guard"
    findings: list[Finding] = []

    method_files = expand_globs(
        repo,
        (
            "Python/jit/method/**/*.c",
            "Python/jit/method/**/*.h",
        ),
    )
    for rel in method_files:
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _DATASTACK_OFFSETOF_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "raw `offsetof(PyThreadState, datastack_{top,limit})` in Method JIT; "
                            "use `_PyMethodJit_BeEmitFrameSpaceGuard()` or `_PyJIT_FIELD_Thread_datastack_*`"
                        ),
                    )
                )

    arith_files = expand_globs(
        repo,
        (
            "Python/**/*.c",
            "Python/**/*.h",
            "Include/internal/**/*.h",
        ),
    )
    for rel in arith_files:
        if is_generated_file(rel, cache):
            continue
        if rel == "Python/jit/method/ebb.c" or any(
            rel.startswith(p) for p in _DATASTACK_ARITH_ALLOWED_PREFIXES
        ):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _DATASTACK_ARITH_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "raw `datastack_limit - datastack_top` arithmetic outside "
                            "pystate.c / ceval* / _PyMethodJit_BeEmitFrameSpaceGuard"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 13: pj-cfunction-meth-value-boundary
# ---------------------------------------------------------------------------
_DEFINE_METH_VALUE_RE = re.compile(r"^\s*#\s*define\s+METH_VALUE\b")
_PUBLIC_FLAGS_MASK_METH_VALUE_RE = re.compile(
    r"\b(?:PyCFunction_GET_FLAGS|PyCFunction_GetFlags|PyMethodDescr_GetFlags)\s*\([^;\n]*\)"
    r"[^;\n]*&\s*(?:METH_VALUE|_Py_METH_CALL_FLAGS)\b"
)
_RAW_MML_FLAGS_CALL_RE = re.compile(
    r"->\s*(?:m_ml|d_method)\s*->\s*ml_flags\b"
)
_METH_VALUE_BOUNDARY_ALLOW = frozenset({
    "Objects/methodobject.c",
    "Objects/descrobject.c",
    "Include/internal/pycore_methodobject.h",
    "Include/internal/pycore_descrobject.h",
})


def check_cfunction_meth_value_boundary(repo: Path, cache: FileCache) -> list[Finding]:
    """Enforce single-source-of-truth METH_VALUE definition in pycore_methodobject.h,
    require _PyCFunction_GET_RAW_FLAGS() / _PyMethodDescr_GET_RAW_FLAGS() for core
    raw ml_flags inspection, and verify public flag getters never return raw flags."""
    rule = "pj-cfunction-meth-value-boundary"
    findings: list[Finding] = []

    files = expand_globs(
        repo,
        (
            "Include/**/*.h",
            "Objects/**/*.c",
            "Objects/**/*.h",
            "Python/**/*.c",
            "Python/**/*.h",
            "Modules/**/*.c",
            "Modules/**/*.h",
        ),
    )
    for rel in files:
        if is_generated_file(rel, cache):
            continue
        # Fast pre-filter to keep total runtime fast
        raw_text = cache.raw(rel)
        if (
            "METH_VALUE" not in raw_text
            and "_Py_METH_CALL_FLAGS" not in raw_text
            and "PyCFunction_GET_FLAGS" not in raw_text
            and "PyCFunction_GetFlags" not in raw_text
            and "PyMethodDescr_GetFlags" not in raw_text
            and "ml_flags" not in raw_text
        ):
            continue
        noqa = cache.noqa(rel)
        is_core_code = (
            rel.startswith(("Python/", "Objects/", "Include/internal/"))
            and rel not in _METH_VALUE_BOUNDARY_ALLOW
        )
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if (
                rel != "Include/internal/pycore_methodobject.h"
                and _DEFINE_METH_VALUE_RE.match(line)
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "duplicate `#define METH_VALUE` outside "
                            "Include/internal/pycore_methodobject.h"
                        ),
                    )
                )
            if _PUBLIC_FLAGS_MASK_METH_VALUE_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "public flags getter masks METH_VALUE/_Py_METH_CALL_FLAGS "
                            "(masked out publicly); use `_PyCFunction_GET_RAW_FLAGS()` / "
                            "`_PyMethodDescr_GET_RAW_FLAGS()` in core"
                        ),
                    )
                )
            if is_core_code and _RAW_MML_FLAGS_CALL_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "raw `->m_ml->ml_flags` / `->d_method->ml_flags` read in core; "
                            "use `_PyCFunction_GET_RAW_FLAGS()` / `_PyMethodDescr_GET_RAW_FLAGS()`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 14: pj-mimalloc-internals-boundary
# ---------------------------------------------------------------------------
_MIMALLOC_INTERNAL_RE = re.compile(
    r'(?:mimalloc/internal\.h|\b(?:mi_heap_t|mi_page_t|mi_block_t|mi_slice_t|mi_segment_t'
    r'|pages_free_direct|MI_SMALL_SIZE_MAX|MI_PAGES_DIRECT|MI_SMALL_PAGE_SIZE'
    r'|MI_SEGMENT_MASK|py_gen0_cards)\b)'
)
_MIMALLOC_JIT_ALLOWLIST = frozenset({"Python/jit/method/lower/alloc.c"})


def check_mimalloc_internals_boundary(repo: Path, cache: FileCache) -> list[Finding]:
    """Confine mimalloc internal headers and struct layouts inside Python/jit/
    exclusively to Python/jit/method/lower/alloc.c."""
    rule = "pj-mimalloc-internals-boundary"
    findings: list[Finding] = []

    jit_files = expand_globs(
        repo,
        (
            "Python/jit/**/*.c",
            "Python/jit/**/*.h",
        ),
    )
    for rel in jit_files:
        if rel in _MIMALLOC_JIT_ALLOWLIST or is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_keep_strings_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            m = _MIMALLOC_INTERNAL_RE.search(line)
            if m:
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            f"mimalloc internal `{m.group(0)}` leaked outside "
                            f"Python/jit/method/lower/alloc.c"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 15: pj-api-header-inline-bloat
# ---------------------------------------------------------------------------
_STATIC_INLINE_DEF_RE = re.compile(
    r"\bstatic\s+(?:Py_ALWAYS_INLINE\s+)?inline\b"
)
_API_HDR_MAX_TOTAL_INLINE_LOC = 350
_API_HDR_MAX_SINGLE_INLINE_LOC = 100


def _measure_static_inline_bodies(code_lines: list[str]) -> tuple[int, list[tuple[int, int]]]:
    """Return (total_body_loc, [(start_line, body_loc), ...]) for static inline defs,
    properly handling `extern \"C\" {` wrappers."""
    total = 0
    bodies: list[tuple[int, int]] = []
    n = len(code_lines)
    i = 0
    while i < n:
        if _STATIC_INLINE_DEF_RE.search(code_lines[i]):
            j = i
            while j < min(n, i + 10) and "{" not in code_lines[j] and ";" not in code_lines[j]:
                j += 1
            if j < n and "{" in code_lines[j]:
                depth = 0
                k = j
                while k < n:
                    depth += code_lines[k].count("{") - code_lines[k].count("}")
                    if depth <= 0:
                        break
                    k += 1
                loc = k - j + 1
                total += loc
                bodies.append((i + 1, loc))
                i = k + 1
                continue
        i += 1
    return total, bodies


def check_api_header_inline_bloat(repo: Path, cache: FileCache) -> list[Finding]:
    """Prevent large `static inline` implementation dumps inside Python/jit/*/api/*.h
    public subsystem API headers (move non-trivial emitters to .c files)."""
    rule = "pj-api-header-inline-bloat"
    findings: list[Finding] = []

    api_headers = expand_globs(repo, ("Python/jit/*/api/*.h",))
    for rel in api_headers:
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        total_loc, bodies = _measure_static_inline_bodies(cache.code_lines(rel))
        if total_loc > _API_HDR_MAX_TOTAL_INLINE_LOC and not is_suppressed(noqa, 1, rule):
            findings.append(
                Finding(
                    path=rel,
                    line=1,
                    rule=rule,
                    confidence=0.98,
                    message=(
                        f"API header has {total_loc} LOC of `static inline` bodies "
                        f"(>{_API_HDR_MAX_TOTAL_INLINE_LOC}); move implementations to a `.c` file"
                    ),
                )
            )
        for start_line, loc in bodies:
            if (
                loc > _API_HDR_MAX_SINGLE_INLINE_LOC
                and not is_suppressed(noqa, start_line, rule)
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=start_line,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            f"`static inline` function in API header is {loc} LOC "
                            f"(>{_API_HDR_MAX_SINGLE_INLINE_LOC}); move implementation to a `.c` file"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 16: pj-declared-field-offsetof
# ---------------------------------------------------------------------------
_JIT_SCALAR_FIELD_RE = re.compile(
    r"\[(_PyJIT_FIELD_\w+)\]\s*=\s*\{[^}]*offsetof\(\s*(\w+)\s*,\s*([\w.]+)\s*\)"
    r"[^}]*_PyJIT_SHAPE_SCALAR"
)
_RAW_LOAD_OFFSETOF_RE = re.compile(
    r"\b(?:_PyMethodJit_BeLoad(?:U8|U16|U32|I32|U64|I64|64|Ptr|Word|AtOff)At"
    r"|_PyMethodJit_BeLoadAtOff"
    r"|_pyjit_sink_load_(?:u8|u16|u32|i32|i64|ptr|word|at))\s*\([^;]*?"
    r"offsetof\(\s*(\w+)\s*,\s*([\w.]+)\s*\)",
    re.DOTALL,
)
# Intentional WORD-rep loads where layouts.rop declares PTR (avoiding C val.FromObject).
_DECLARED_FIELD_REP_EXCEPTIONS = frozenset({
    ("PyDictUnicodeEntry", "me_key"),
    ("_PyInterpreterFrame", "f_funcobj"),
})


def check_declared_field_offsetof(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid raw `BeLoad*At(..., offsetof(Struct, field))` / `_pyjit_sink_load_*`
    when `(Struct, field)` is already declared as a scalar `_PyJIT_FIELD_*` in
    `layouts.rop` (`generated_jit_ops.c.h`)."""
    rule = "pj-declared-field-offsetof"
    findings: list[Finding] = []

    ops_rel = "Python/jit/generated/generated_jit_ops.c.h"
    if not (repo / ops_rel).is_file():
        return findings
    declared: dict[tuple[str, str], str] = {}
    for m in _JIT_SCALAR_FIELD_RE.finditer(cache.raw(ops_rel)):
        field_enum, struct_name, member_name = m.group(1), m.group(2), m.group(3)
        declared[(struct_name, member_name)] = field_enum

    targets = expand_globs(
        repo,
        (
            "Python/jit/ir/intrinsic_emit.c",
            "Python/jit/method/**/*.c",
        ),
    )
    for rel in targets:
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        if "offsetof(" not in code_text:
            continue
        noqa = cache.noqa(rel)
        for m in _RAW_LOAD_OFFSETOF_RE.finditer(code_text):
            key = (m.group(1), m.group(2))
            if key not in declared or key in _DECLARED_FIELD_REP_EXCEPTIONS:
                continue
            lineno = code_text.count("\n", 0, m.start()) + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.98,
                    message=(
                        f"raw `offsetof({key[0]}, {key[1]})` load bypasses already-declared "
                        f"`{declared[key]}`; use typed `obj.LoadField`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 17: pj-method-policy-location
# ---------------------------------------------------------------------------
_MJ_POLICY_CAP_RE = re.compile(
    r"^\s*#\s*define\s+MJ_(?:MAX|INLINE_MAX|PEA_MAX|LICM_MAX|DOM_MAX|"
    r"LEAF_MAX|FAST_ENTRY_MAX|EBB_MAX|REG_MAX)_[A-Z0-9_]+\b"
)


def check_method_policy_location(repo: Path, cache: FileCache) -> list[Finding]:
    """Keep Method JIT compile-time cap/budget macros centralized in
    `Python/jit/method/policy.h`."""
    rule = "pj-method-policy-location"
    findings: list[Finding] = []
    files = expand_globs(repo, ("Python/jit/method/**/*.c", "Python/jit/method/**/*.h"))
    for rel in files:
        if rel == "Python/jit/method/policy.h" or is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            m = _MJ_POLICY_CAP_RE.match(line)
            if m:
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "Method JIT budget/cap macro defined outside "
                            "`Python/jit/method/policy.h`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 18: pj-intrinsic-emit-purity
# ---------------------------------------------------------------------------
_INTRINSIC_EMIT_FORBIDDEN_HDR_RE = re.compile(
    r'^\s*#\s*include\s+"pycore_(?:dict|list|setobject|typeobject|unicodeobject|collections)\.h"'
)


def check_intrinsic_emit_purity(repo: Path, cache: FileCache) -> list[Finding]:
    """Keep internal object-layout headers out of `Python/jit/ir/api/jit_intrinsic_emit.h`."""
    rule = "pj-intrinsic-emit-purity"
    findings: list[Finding] = []
    rel = "Python/jit/ir/api/jit_intrinsic_emit.h"
    if not (repo / rel).is_file():
        return findings
    noqa = cache.noqa(rel)
    for lineno, line in enumerate(cache.code_keep_strings_lines(rel), 1):
        if is_suppressed(noqa, lineno, rule):
            continue
        if _INTRINSIC_EMIT_FORBIDDEN_HDR_RE.match(line):
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=1.00,
                    message=(
                        "internal object-layout header included in public IR API header "
                        "`jit_intrinsic_emit.h`; keep layout headers in `intrinsic_emit.c`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 19: pj-gc-link-boundary
# ---------------------------------------------------------------------------
_GC_LINK_CALL_RE = re.compile(r"\b_PyObject_GC_Link\s*\(")
_GC_LINK_ALLOWED = frozenset({
    "Python/gc.c",
    "Python/gc_free_threading.c",
    "Objects/listobject.c",
    "Objects/typeobject.c",
    "Include/internal/pycore_object.h",
})


def check_gc_link_boundary(repo: Path, cache: FileCache) -> list[Finding]:
    """Keep direct `_PyObject_GC_Link()` calls confined to GC and audited
    container/type allocators to prevent phantom `generations[0].count` drift."""
    rule = "pj-gc-link-boundary"
    findings: list[Finding] = []
    files = expand_globs(
        repo,
        ("Python/**/*.c", "Python/**/*.h", "Objects/**/*.c", "Include/internal/**/*.h"),
    )
    for rel in files:
        if rel in _GC_LINK_ALLOWED or is_generated_file(rel, cache):
            continue
        if "_PyObject_GC_Link" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _GC_LINK_CALL_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "direct `_PyObject_GC_Link()` outside audited GC/allocator files; "
                            "use `_PyObject_GC_TrackAndCount()` or `gc_alloc_ex()`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 20: pj-no-duplicate-gc-may-be-tracked
# ---------------------------------------------------------------------------
_DUP_MAY_BE_TRACKED_DEF_RE = re.compile(
    r"^\s*(?:static\s+(?:inline\s+)?)?(?:bool|int)\s+\w*(?:value_may_be_tracked|ValueMay(?:Be|be)Tracked)\s*\("
    r"|^[A-Za-z_]\w*(?:value_may_be_tracked|ValueMay(?:Be|be)Tracked)\s*\([^;]*$"
)
_MAY_BE_TRACKED_ALLOWED = frozenset({
    "Include/internal/pycore_gc.h",
    "Include/internal/pycore_list.h",
    "Include/internal/pycore_tuple.h",
})


def check_no_duplicate_gc_may_be_tracked(repo: Path, cache: FileCache) -> list[Finding]:
    """Enforce single `_PyGC_ValueMayBeTracked()` implementation in `pycore_gc.h`."""
    rule = "pj-no-duplicate-gc-may-be-tracked"
    findings: list[Finding] = []
    files = expand_globs(
        repo,
        ("Python/**/*.c", "Python/**/*.h", "Objects/**/*.c", "Objects/**/*.h", "Include/internal/**/*.h"),
    )
    for rel in files:
        if rel in _MAY_BE_TRACKED_ALLOWED or is_generated_file(rel, cache):
            continue
        raw = cache.raw(rel)
        if "may_be_tracked" not in raw.lower() and "maybetracked" not in raw.lower():
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for lineno, line in enumerate(lines, 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _DUP_MAY_BE_TRACKED_DEF_RE.match(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "duplicate `*ValueMayBeTracked` helper; "
                            "use `_PyGC_ValueMayBeTracked()` in `Include/internal/pycore_gc.h`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 21: pj-cold-call-via-helper
# ---------------------------------------------------------------------------
_RAW_COLD_CALL1_INIT_RE = re.compile(r"\.kind\s*=\s*_PyJIT_COLD_CALL1\b")


def check_cold_call_via_helper(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure `_PyJIT_COLD_CALL1` entries are constructed exclusively via
    `_PyJitCodegen_PushColdCall1()` in `Python/jit/target/backend.c` (or
    `Python/jit/backends/x86_64/lower.c`)."""
    rule = "pj-cold-call-via-helper"
    findings: list[Finding] = []
    files = expand_globs(repo, ("Python/jit/**/*.c", "Python/jit/**/*.h"))
    for rel in files:
        if is_generated_file(rel, cache):
            continue
        if "_PyJIT_COLD_CALL1" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        count = 0
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _RAW_COLD_CALL1_INIT_RE.search(line):
                count += 1
                if rel not in ("Python/jit/target/backend.c", "Python/jit/backends/x86_64/lower.c") or count > 1:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=1.00,
                            message=(
                                "raw `.kind = _PyJIT_COLD_CALL1` construction outside "
                                "`trace_push_cold_call1()`"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 22: pj-entry0-sync-parity
# ---------------------------------------------------------------------------
_JIT_ENTRIES_ASSIGN_RE = re.compile(r"\bexec->jit_entries\s*=(?!=)")
_JIT_ENTRY0_SYNC_RE = re.compile(r"\b(?:exec->jit_entry0\s*=|_PyJit_SyncEntry0\s*\()")


def check_entry0_sync_parity(repo: Path, cache: FileCache) -> list[Finding]:
    """Every `exec->jit_entries = ...` mutation in `Python/jit/` must keep
    `exec->jit_entry0` synchronized within the same block."""
    rule = "pj-entry0-sync-parity"
    findings: list[Finding] = []
    files = expand_globs(repo, ("Python/jit/**/*.c", "Python/jit/**/*.h"))
    for rel in files:
        if is_generated_file(rel, cache):
            continue
        if "jit_entries" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            if _JIT_ENTRIES_ASSIGN_RE.search(line):
                window = "\n".join(lines[idx : min(len(lines), idx + 12)])
                if not _JIT_ENTRY0_SYNC_RE.search(window):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                "`exec->jit_entries` assigned without syncing `exec->jit_entry0` "
                                "(call `_PyJit_SyncEntry0(exec)` or set `exec->jit_entry0 = NULL`)"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 23: pj-freelist-gc-bits-safety
# ---------------------------------------------------------------------------
_UNCOUNTED_FREELIST_BAD_RE = re.compile(
    r"\b_Py_FREELIST_(?:PUSH|FREE)\s*\(\s*(?:lists|embedded_lists|dicts|tuples\b)"
    r"|\b_Py_FREELIST_POP(?:_KNOWN_GC)?\s*\([^,]+,\s*(?:lists|embedded_lists|dicts|tuples\b)"
)


def check_freelist_gc_bits_safety(repo: Path, cache: FileCache) -> list[Finding]:
    """Container freelists (`lists`, `embedded_lists`, `dicts`, `tuples`) store
    uncounted GC entries and must use `_Py_FREELIST_{PUSH,POP,FREE}_UNCOUNTED_GC`
    so `generations[0].count` and `_PyGC_BITS_UNCOUNTED` stay exact."""
    rule = "pj-freelist-gc-bits-safety"
    findings: list[Finding] = []
    files = expand_globs(repo, ("Objects/**/*.c", "Python/**/*.c"))
    for rel in files:
        if is_generated_file(rel, cache):
            continue
        if "_Py_FREELIST_" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _UNCOUNTED_FREELIST_BAD_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "container freelist (`lists`/`embedded_lists`/`dicts`/`tuples`) "
                            "must use `_Py_FREELIST_{PUSH,POP,FREE}_UNCOUNTED_GC`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 24: pj-no-string-field-classify
# ---------------------------------------------------------------------------
_FIELD_NAME_ACCESS_RE = re.compile(r"\b_PyJit_Fields\s*\[[^\]]+\]\.name\b")
_STR_CLASSIFY_CALL_RE = re.compile(
    r"\b(?:strncmp|strcmp|strstr|[A-Za-z_]\w*str_has_prefix)\s*\("
)


def check_no_string_field_classify(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid runtime string matching on `_PyJit_Fields[...].name` to classify
    layout fields; read static generated metadata (`heap_class`, `writes_heap`,
    `is_init`, etc.) from `generated_jit_ops.c.h` instead."""
    rule = "pj-no-string-field-classify"
    findings: list[Finding] = []
    files = expand_globs(repo, ("Python/jit/**/*.c", "Python/jit/**/*.h"))
    for rel in files:
        if rel == "Python/jit/ir/ir.c" or is_generated_file(rel, cache):
            continue
        if "_PyJit_Fields" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            if _FIELD_NAME_ACCESS_RE.search(line):
                window = "\n".join(lines[idx : min(len(lines), idx + 14)])
                if _STR_CLASSIFY_CALL_RE.search(window):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                "runtime string classification of `_PyJit_Fields[...].name`; "
                                "read generated `_PyJitFieldInfo` / `_PyJitOpInfo` metadata instead"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 25: pj-raw-mem-frame-slot-cmask
# ---------------------------------------------------------------------------
_INS_WRITE_SLOTS_CALL_RE = re.compile(
    r"\b(?:_PyMethodOpt_InsCanWriteFrameSlots|_PyMethodEffects_InsMayWriteFrameSlots)\s*\("
)
_CMASK_REF_RE = re.compile(r"\bcmask\b")
_RAW_MEM_GUARD_RE = re.compile(r"\b_PyJitOp_IsRawMem\s*\(")


def check_raw_mem_frame_slot_cmask(repo: Path, cache: FileCache) -> list[Finding]:
    """Any frame-slot write handler in `Python/jit/method/passes/{dom,opt}.c`
    that narrows clobber masks via `cmask` must explicitly handle raw
    `_PyJitOp_IsRawMem` stores with full `~0ULL` invalidation."""
    rule = "pj-raw-mem-frame-slot-cmask"
    findings: list[Finding] = []
    for rel in ("Python/jit/method/passes/dom.c", "Python/jit/method/passes/opt.c"):
        if not (repo / rel).is_file():
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            if _INS_WRITE_SLOTS_CALL_RE.search(line):
                window = "\n".join(lines[idx : min(len(lines), idx + 16)])
                if _CMASK_REF_RE.search(window) and not _RAW_MEM_GUARD_RE.search(window):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.96,
                            message=(
                                "`_PyMethodOpt_InsCanWriteFrameSlots()` computes `cmask` "
                                "without checking `_PyJitOp_IsRawMem()` for full `~0ULL` kill"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 26: pj-no-type-name-dispatch
# ---------------------------------------------------------------------------
_TP_NAME_CMP_RE = re.compile(r"\b(?:strcmp|strncmp)\s*\([^;]*->tp_name\b")


def check_no_type_name_dispatch(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid strcmp/strncmp on ->tp_name inside Python/jit/ (use capability bits)."""
    rule = "pj-no-type-name-dispatch"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/**/*.c",)):
        if is_generated_file(rel, cache):
            continue
        if rel in ("Python/jit/core/log.c", "Python/jit/ir/ir.c"):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _TP_NAME_CMP_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "string comparison on `->tp_name` inside JIT; use "
                            "type-identity or `_tp_slot_flags` capability bits"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 27: pj-no-raw-cvalue-rop-helper
# ---------------------------------------------------------------------------
_RAW_CVALUE_OP_RE = re.compile(r"\b_PyJIT_OP_call_CValue[0-4]\b")
_ROP_HELPER_SYM_RE = re.compile(r"\b_PyRop_[A-Za-z0-9_]+\b")


def check_no_raw_cvalue_rop_helper(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid wiring _PyRop_* helpers through generic call_CValue[0-4] ops."""
    rule = "pj-no-raw-cvalue-rop-helper"
    exempt = frozenset(
        {
            "Python/jit/method/lower/calls.c",
            "Python/jit/method/inline_vframe.c",
            "Python/jit/trace/expand_calls.c",
        }
    )
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/**/*.c", "Python/jit/trace/**/*.c")):
        if is_generated_file(rel, cache) or rel in exempt:
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            if _RAW_CVALUE_OP_RE.search(line):
                lo = max(0, idx - 8)
                hi = min(len(lines), idx + 8)
                window = "\n".join(lines[lo:hi])
                m = _ROP_HELPER_SYM_RE.search(window)
                if m:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.96,
                            message=(
                                f"wiring internal `{m.group(0)}` through generic "
                                "`_PyJIT_OP_call_CValue*`; declare it as a `.rop` extern"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 28: pj-no-adhoc-method-intrinsic
# ---------------------------------------------------------------------------
_ADHOC_TP_METHODS_RE = re.compile(
    r"\bPy(?:Set|Dict|List|Tuple|Unicode|Bytes|ByteArray)_Type\.tp_methods\b"
    r"|\bstrcmp\s*\([^;\n]*->\s*ml_name\b"
)


def check_no_adhoc_method_intrinsic(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid ad-hoc tp_methods / ml_name strcmp scans in JIT code; register
    built-in method intrinsics in `Python/jit/ir/intrinsics.def`."""
    rule = "pj-no-adhoc-method-intrinsic"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/**/*.c", "Python/jit/trace/**/*.c")):
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _ADHOC_TP_METHODS_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "ad-hoc `tp_methods`/`ml_name` scan in JIT; register "
                            "built-in method intrinsics in `Python/jit/ir/intrinsics.def`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 29: pj-freelist-uncounted-gc-registry
# ---------------------------------------------------------------------------
_FL_DEF_ENTRY_RE = re.compile(
    r"\b(?:PY_UNCOUNTED_GC_FREELIST|X)\s*\(\s*([A-Za-z0-9_]+)\s*,"
)
_FL_UNCOUNTED_USE_RE = re.compile(
    r"\b_Py_FREELIST_(?:POP|FREE|ALLOC|ALLOC_VAR)_UNCOUNTED_GC\s*\(\s*([A-Za-z0-9_]+)\b"
)


def check_freelist_uncounted_gc_registry(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure every uncounted GC freelist used in Objects/ is registered in
    `Include/internal/pycore_freelist_defs.h`."""
    rule = "pj-freelist-uncounted-gc-registry"
    findings: list[Finding] = []
    defs_rel = "Include/internal/pycore_freelist_defs.h"
    if not (repo / defs_rel).is_file():
        return findings
    registered = {
        m.group(1) for m in _FL_DEF_ENTRY_RE.finditer("\n".join(cache.code_lines(defs_rel)))
    }
    for rel in expand_globs(repo, ("Objects/**/*.c", "Python/**/*.c")):
        if is_generated_file(rel, cache):
            continue
        raw_text = cache.raw(rel)
        if "_UNCOUNTED_GC" not in raw_text:
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            for m in _FL_UNCOUNTED_USE_RE.finditer(line):
                name = m.group(1)
                if name not in registered:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=1.00,
                            message=(
                                f"uncounted GC freelist `{name}` is not registered "
                                f"in `{defs_rel}`"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 30: pj-no-direct-type-version-cache
# ---------------------------------------------------------------------------
_DIRECT_TYPE_VERSION_CACHE_RE = re.compile(r"\btype_version_cache(?:_way1)?\s*\[")
_DIRECT_TYPE_VERSION_CACHE_ALLOW = frozenset(
    {
        "Objects/typeobject.c",
        "Include/internal/pycore_interp_structs.h",
    }
)


def check_no_direct_type_version_cache(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid direct indexing of `type_version_cache[...]` outside typeobject.c /
    pycore_interp_structs.h; use `_PyType_LookupByVersion` for 2-way lookups."""
    rule = "pj-no-direct-type-version-cache"
    findings: list[Finding] = []
    for rel in expand_globs(
        repo, ("Python/**/*.c", "Python/**/*.h", "Objects/**/*.c", "Include/**/*.h")
    ):
        if is_generated_file(rel, cache) or rel in _DIRECT_TYPE_VERSION_CACHE_ALLOW:
            continue
        if "type_version_cache" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _DIRECT_TYPE_VERSION_CACHE_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "direct `type_version_cache[...]` indexing bypasses 2-way "
                            "lookup; call `_PyType_LookupByVersion(...)`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 31: pj-bf-getbuffer-no-python
# ---------------------------------------------------------------------------
_RAW_BF_GETBUFFER_RE = re.compile(r"->\s*bf_getbuffer\s*\(")


def check_bf_getbuffer_no_python(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid raw `->bf_getbuffer(` calls in ROP externs / JIT code unless routed
    through a `_PyBuffer_IsPureC` gateway (`rop_get_pure_c_buffer`)."""
    rule = "pj-bf-getbuffer-no-python"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/rop_externs_*.c", "Python/jit/**/*.c")):
        if is_generated_file(rel, cache):
            continue
        raw = cache.raw(rel)
        if "bf_getbuffer" not in raw:
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            if _RAW_BF_GETBUFFER_RE.search(line):
                window = "\n".join(lines[max(0, idx - 12):idx + 1])
                if "_PyBuffer_IsPureC" not in window:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                "raw `->bf_getbuffer(...)` without `_PyBuffer_IsPureC` "
                                "guard; route through `rop_get_pure_c_buffer`"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 32: pj-no-hardcoded-nargs
# ---------------------------------------------------------------------------
_SMALL_NARGS_ARRAY_RE = re.compile(r"\b_PyJitRef\s+(\w+)\s*\[\s*[1-7]\s*\]")


def check_no_hardcoded_nargs(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid fixed `_PyJitRef buf[1..7]` buffers copied from `ins->nargs` in
    JIT passes; use `_PyJIT_MAX_ARGS` so 5..8-arg ops cannot stack-overread."""
    rule = "pj-no-hardcoded-nargs"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/passes/*.c", "Python/jit/trace/passes/*.c")):
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        lines = cache.code_lines(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            m = _SMALL_NARGS_ARRAY_RE.search(line)
            if m:
                var = m.group(1)
                window = "\n".join(lines[idx:min(len(lines), idx + 15)])
                if "->nargs" in window and var in window:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.97,
                            message=(
                                f"`_PyJitRef {var}[<8]` copied from `->nargs`; "
                                "size the buffer to `_PyJIT_MAX_ARGS`"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 33: pj-no-anon-pyobject-overlay
# ---------------------------------------------------------------------------
_ANON_PYOBJ_OVERLAY_RE = re.compile(r"\b(?:typedef\s+)?struct\s*\{[^}]*\bPyObject_HEAD\b")


def check_no_anon_pyobject_overlay(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid anonymous `struct { PyObject_HEAD ... }` layout overlays in ROP
    externs / JIT code; export the real struct in `Include/internal/pycore_*.h`."""
    rule = "pj-no-anon-pyobject-overlay"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/rop_externs_*.c", "Python/jit/**/*.c")):
        if is_generated_file(rel, cache):
            continue
        text = "\n".join(cache.code_lines(rel))
        if "PyObject_HEAD" not in text:
            continue
        noqa = cache.noqa(rel)
        for m in _ANON_PYOBJ_OVERLAY_RE.finditer(text):
            lineno = text.count("\n", 0, m.start()) + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.98,
                    message=(
                        "anonymous `struct { PyObject_HEAD ... }` overlay in ROP/JIT; "
                        "share the canonical struct via `Include/internal/pycore_*.h`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 34: pj-freelist-uncounted-single-gateway
# ---------------------------------------------------------------------------
_RAW_UNCOUNTED_POP_RE = re.compile(r"\b_Py_FREELIST_POP_RAW\s*\(\s*([A-Za-z0-9_]+)\b")


def check_freelist_uncounted_single_gateway(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure uncounted GC pools registered in `pycore_freelist_defs.h` are
    accessed via `_Py_FREELIST_*_UNCOUNTED_GC` helpers, not `_Py_FREELIST_POP_RAW`."""
    rule = "pj-freelist-uncounted-single-gateway"
    findings: list[Finding] = []
    defs_rel = "Include/internal/pycore_freelist_defs.h"
    if not (repo / defs_rel).is_file():
        return findings
    registered = {
        m.group(1) for m in _FL_DEF_ENTRY_RE.finditer("\n".join(cache.code_lines(defs_rel)))
    }
    for rel in expand_globs(repo, ("Objects/**/*.c", "Python/**/*.c")):
        if is_generated_file(rel, cache) or rel == "Objects/object.c":
            continue
        if "_Py_FREELIST_POP_RAW" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            for m in _RAW_UNCOUNTED_POP_RE.finditer(line):
                name = m.group(1)
                if name in registered:
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.99,
                            message=(
                                f"raw `_Py_FREELIST_POP_RAW({name})` bypasses unified "
                                "`_Py_FREELIST_ALLOC*_UNCOUNTED_GC` gateway"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 35: pj-no-raw-succ-rewire-in-passes
# ---------------------------------------------------------------------------
_RAW_SUCC_ASSIGN_RE = re.compile(r"->\s*succ\s*\[[^\]]+\]\s*=")


def check_no_raw_succ_rewire_in_passes(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid direct `b->succ[i] = ...` edge rewiring inside `passes/licm.c`;
    use `_PyMethodOpt_BlockRedirectTarget` so `succ[]` and `guard_targets[]`
    stay atomically synchronized."""
    rule = "pj-no-raw-succ-rewire-in-passes"
    findings: list[Finding] = []
    for rel in ("Python/jit/method/passes/licm.c",):
        if not (repo / rel).is_file():
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _RAW_SUCC_ASSIGN_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "direct `->succ[...] =` rewiring in LICM; use "
                            "`_PyMethodOpt_BlockRedirectTarget` to keep `guard_targets[]` in sync"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 36: pj-no-raw-eval-activation-assign
# ---------------------------------------------------------------------------
_RAW_EVAL_ACTIVATION_ASSIGN_RE = re.compile(r"->\s*eval_activation\s*=(?!=)")
_EVAL_ACTIVATION_ALLOW = frozenset(
    {
        "Include/internal/pycore_ceval.h",
        "Modules/_testinternalcapi.c",
    }
)


def check_no_raw_eval_activation_assign(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid raw `->eval_activation =` outside `_PyEval_LinkActivation` /
    `_PyEval_UnlinkActivation` so `interp->ceval.eval_activations` stays exact."""
    rule = "pj-no-raw-eval-activation-assign"
    findings: list[Finding] = []
    for rel in expand_globs(
        repo, ("Python/**/*.c", "Python/**/*.h", "Include/**/*.h", "Objects/**/*.c")
    ):
        if is_generated_file(rel, cache) or rel in _EVAL_ACTIVATION_ALLOW:
            continue
        if "eval_activation" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _RAW_EVAL_ACTIVATION_ASSIGN_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "raw `->eval_activation =` bypasses `_PyEval_LinkActivation` / "
                            "`_PyEval_UnlinkActivation`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 37: pj-no-draining-close-in-retire-lowering
# ---------------------------------------------------------------------------
_RETIRE_LOWERING_START_RE = re.compile(r'["\']own\.Retire(?:Sources|FailedCall)["\']')
_DRAINING_OWN_CLOSE_EMIT_RE = re.compile(r'["\']own\.Close["\']')


def check_no_draining_close_in_retire_lowering(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure `Tools/cases_generator/rop_templates.py` lowers `own.RetireSources`
    and `own.RetireFailedCall` via nodrain `RETIRE` / `RETIRE_SPAN`, never
    draining `own.Close`."""
    rule = "pj-no-draining-close-in-retire-lowering"
    findings: list[Finding] = []
    rel = "Tools/cases_generator/rop_templates.py"
    if not (repo / rel).is_file():
        return findings
    lines = cache.raw(rel).splitlines()
    noqa = cache.noqa(rel)
    for idx, line in enumerate(lines):
        lineno = idx + 1
        if is_suppressed(noqa, lineno, rule):
            continue
        if _RETIRE_LOWERING_START_RE.search(line):
            # Inspect the handler block (next 35 lines or until next elif/def)
            for j in range(idx + 1, min(len(lines), idx + 35)):
                s = lines[j].lstrip()
                if s.startswith(("elif ", "def ")):
                    break
                if not s.startswith("#") and _DRAINING_OWN_CLOSE_EMIT_RE.search(s):
                    findings.append(
                        Finding(
                            path=rel,
                            line=j + 1,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                "`own.RetireSources`/`own.RetireFailedCall` lowering emits "
                                "draining `own.Close`; use nodrain `Code.RETIRE` / `Code.RETIRE_SPAN`"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 38: pj-no-handcoded-arm-effect-switches
# ---------------------------------------------------------------------------
_ROP_HANDLER_CASE_RE = re.compile(r"\bcase\s+ROP_HANDLER_[A-Za-z0-9_]+\s*:")


def check_no_handcoded_arm_effect_switches(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid large (`>= 6` cases) hand-coded `ROP_HANDLER_*` classification
    switches in `plan.c` where generated `_PyRop_ArmEffects[]` should be used."""
    rule = "pj-no-handcoded-arm-effect-switches"
    findings: list[Finding] = []
    for rel in ("Python/jit/method/plan.c",):
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        i = 0
        while i < len(lines):
            if re.search(r"\bswitch\s*\(", lines[i]):
                start = i
                depth = 0
                cases = 0
                j = i
                while j < len(lines):
                    depth += lines[j].count("{") - lines[j].count("}")
                    if _ROP_HANDLER_CASE_RE.search(lines[j]):
                        cases += 1
                    j += 1
                    if depth <= 0 and "{" in "".join(lines[start:j]):
                        break
                if cases >= 6 and not is_suppressed(noqa, start + 1, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=start + 1,
                            rule=rule,
                            confidence=0.95,
                            message=(
                                f"hand-coded switch over {cases} `ROP_HANDLER_*` arms in `plan.c`; "
                                "use generated `_PyRop_ArmEffects[]` or RegCFG metadata"
                            ),
                        )
                    )
                i = j
            else:
                i += 1
    return findings


# ---------------------------------------------------------------------------
# Check 39: pj-tpl-slot-bounds-and-homeops-boundary
# ---------------------------------------------------------------------------
_RAW_NEXT_SLOT_INC_RE = re.compile(r"\(\s*\*\s*next_slot\s*\)\s*\+\+|\*\s*next_slot\s*\+=")
_INLINE_VFRAME_DUP_TPL_RE = re.compile(
    r"\bcase\s+_Py(?:TRACE|JIT)_TPL_(?:HOME|TAKE)_[A-Z0-9_]+\s*:"
)


def check_tpl_slot_bounds_and_homeops_boundary(repo: Path, cache: FileCache) -> list[Finding]:
    """Enforce bounds-checked `tpl_slot` allocation in `Python/jit/method/lower/*.c`
    (against `MJ_EBB_MAX_TPL`) and forbid duplicating `_PyTRACE_TPL_{HOME,TAKE}_*`
    handlers inside `inline_vframe.c` outside shared `MJHomeOps`."""
    rule = "pj-tpl-slot-bounds-and-homeops-boundary"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/lower/*.c",)):
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _RAW_NEXT_SLOT_INC_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "unchecked `(*next_slot)++` / `*next_slot +=` in specializer; "
                            "use bounds-checked `special_try_alloc_tpl`"
                        ),
                    )
                )
    vf_rel = "Python/jit/method/inline_vframe.c"
    if (repo / vf_rel).is_file():
        noqa = cache.noqa(vf_rel)
        for lineno, line in enumerate(cache.code_lines(vf_rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _INLINE_VFRAME_DUP_TPL_RE.search(line):
                findings.append(
                    Finding(
                        path=vf_rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "duplicated `_PyTRACE_TPL_{HOME,TAKE}_*` handler in `inline_vframe.c`; "
                            "route through shared `MJHomeOps` (`_PyMethodJit_Tpl*`)"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 40: pj-no-extern-func-decl-in-c
# ---------------------------------------------------------------------------
_EXTERN_FUNC_DECL_RE = re.compile(r"^\s*extern\s+(?!\"C\")[^;]*\b([A-Za-z_]\w*)\s*\(")
_EXTERN_FUNC_ALLOWLIST = frozenset({
    ("Python/jit/core/unwind.c", "__register_frame"),
    ("Python/jit/core/unwind.c", "__deregister_frame"),
})


def check_no_extern_func_decl_in_c(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid ad-hoc `extern` function declarations inside `Python/jit/**/*.c`;
    all cross-TU prototypes belong in module headers (`special.h`, `internal.h`,
    `inline.h`, `build.h`)."""
    rule = "pj-no-extern-func-decl-in-c"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/**/*.c",)):
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            m = _EXTERN_FUNC_DECL_RE.match(line)
            if not m:
                continue
            sym = m.group(1)
            if (rel, sym) in _EXTERN_FUNC_ALLOWLIST:
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.98,
                    message=(
                        f"ad-hoc `extern` function declaration `{sym}` in `.c` file; "
                        "move prototype to the owning module header"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 41: pj-declared-field-store-offsetof
# ---------------------------------------------------------------------------
_JIT_WRITABLE_SCALAR_FIELD_RE = re.compile(
    r"\[(_PyJIT_FIELD_\w+)\]\s*=\s*\{[^}]*offsetof\(\s*(\w+)\s*,\s*([\w.]+)\s*\)"
    r"[^}]*_PyJIT_SHAPE_SCALAR\s*,\s*_PyJIT_REP_\w+\s*,\s*1\b"
)
_RAW_STORE_OFFSETOF_RE = re.compile(
    r"\b(?:_PyMethodJit_BeStore(?:U8|U16|U32|I32|U64|I64|64|Ptr|Word|AtOff)At"
    r"|_PyMethodJit_BeStoreAtOff"
    r"|_pyjit_sink_store(?:8|16|32|64|_u8|_u16|_u32|_i32|_i64|_ptr|_word|_at))\s*\([^;]*?"
    r"offsetof\(\s*(\w+)\s*,\s*([\w.]+)\s*\)",
    re.DOTALL,
)
# Intentional 64-bit collapsed multi-field header stores that span >1 adjacent
# scalar fields starting at a declared smaller scalar field.
_DECLARED_STORE_COLLAPSED_EXCEPTIONS = frozenset({
    ("_PyInterpreterFrame", "depth"),
})


def check_declared_field_store_offsetof(repo: Path, cache: FileCache) -> list[Finding]:
    """Mirror Check 16 (`pj-declared-field-offsetof`) on stores: forbid raw
    `BeStore*AtOff(..., offsetof(Struct, field), ...)` / `_pyjit_sink_store*`
    when `(Struct, field)` is already a declared writable scalar `_PyJIT_FIELD_*`
    in `layouts.rop` (`generated_jit_ops.c.h`)."""
    rule = "pj-declared-field-store-offsetof"
    findings: list[Finding] = []

    ops_rel = "Python/jit/generated/generated_jit_ops.c.h"
    if not (repo / ops_rel).is_file():
        return findings
    declared: dict[tuple[str, str], str] = {}
    for m in _JIT_WRITABLE_SCALAR_FIELD_RE.finditer(cache.raw(ops_rel)):
        field_enum, struct_name, member_name = m.group(1), m.group(2), m.group(3)
        declared[(struct_name, member_name)] = field_enum

    targets = expand_globs(
        repo,
        (
            "Python/jit/ir/intrinsic_emit.c",
            "Python/jit/method/**/*.c",
        ),
    )
    for rel in targets:
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        if "offsetof(" not in code_text:
            continue
        noqa = cache.noqa(rel)
        for m in _RAW_STORE_OFFSETOF_RE.finditer(code_text):
            key = (m.group(1), m.group(2))
            if key not in declared or key in _DECLARED_STORE_COLLAPSED_EXCEPTIONS:
                continue
            lineno = code_text.count("\n", 0, m.start()) + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.98,
                    message=(
                        f"raw `offsetof({key[0]}, {key[1]})` store bypasses already-declared "
                        f"`{declared[key]}`; use typed `obj.StoreField` / `BeInitField`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 42: pj-pass-newblock-dom-invalidation
# ---------------------------------------------------------------------------
_PASS_ENTRY_RE = re.compile(
    r"\{\s*\{\s*\"([^\"]+)\"\s*,[^}]*?\bMJ_AN_DOM\b[^}]*\}\s*,\s*(_PyMethodPass_\w+)\s*\}",
    re.DOTALL,
)
_PASS_META_RE = re.compile(
    r"\{\s*\{\s*\"([^\"]+)\"\s*,\s*[^,]+,\s*[^,]+,\s*([^,]+),\s*([^}]+)\}\s*,\s*(_PyMethodPass_\w+)\s*\}",
    re.DOTALL,
)
_FUNC_DEF_RE = re.compile(
    r"(?m)^([A-Za-z_]\w*)\s*\(([^;{]*)\)\s*\{",
    re.DOTALL,
)
_REACH_PARAM_RE = re.compile(r"\bconst\s+uint8_t\s*\*\s*reach\b")
_REACH_NB_PARAM_RE = re.compile(r"\breach_nb\b")
_IDENT_CALL_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
_VALID_AN_MUT_RE = re.compile(r"\bvalid_an\s*(?:&=|=|\|=)")


def _extract_c_functions(code_text: str) -> dict[str, tuple[int, str, str]]:
    """Return `{func_name: (start_line, params, body)}` for top-level C functions."""
    funcs: dict[str, tuple[int, str, str]] = {}
    n = len(code_text)
    for m in _FUNC_DEF_RE.finditer(code_text):
        fname = m.group(1)
        if fname in ("if", "for", "while", "switch", "else"):
            continue
        params = m.group(2)
        brace_pos = m.end() - 1
        depth = 0
        pos = brace_pos
        while pos < n:
            ch = code_text[pos]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    break
            pos += 1
        lineno = code_text.count("\n", 0, m.start()) + 1
        funcs[fname] = (lineno, params, code_text[brace_pos : pos + 1])
    return funcs


def check_pass_newblock_dom_invalidation(repo: Path, cache: FileCache) -> list[Finding]:
    """Enforce dominator-tree `nb` / `reach` length safety across Method JIT passes:
    1. Any pass in `pass.c` whose `preserves` includes `MJ_AN_DOM` must not
       reach `_PyMethodJit_NewBlock` within its TU without updating/invalidating
       `ctx->valid_an`.
    2. Any helper in `Python/jit/method/passes/*.c` taking `const uint8_t *reach`
       must also take an explicit `reach_nb` length parameter."""
    rule = "pj-pass-newblock-dom-invalidation"
    findings: list[Finding] = []

    pass_files = expand_globs(repo, ("Python/jit/method/passes/*.c",))
    tu_funcs: dict[str, dict[str, tuple[int, str, str]]] = {}
    for rel in pass_files:
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        funcs = _extract_c_functions(code_text)
        tu_funcs[rel] = funcs
        noqa = cache.noqa(rel)
        for fname, (lineno, params, _body) in funcs.items():
            if is_suppressed(noqa, lineno, rule):
                continue
            if _REACH_PARAM_RE.search(params) and not _REACH_NB_PARAM_RE.search(params):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.97,
                        message=(
                            f"pass helper `{fname}` takes `const uint8_t *reach` without an "
                            "explicit `uint32_t reach_nb` bound (stale-nb heap safety)"
                        ),
                    )
                )

    pass_c = "Python/jit/method/passes/pass.c"
    if not (repo / pass_c).is_file():
        return findings
    pass_text = "\n".join(cache.raw_lines(pass_c))
    pass_noqa = cache.noqa(pass_c)
    for m in _PASS_META_RE.finditer(pass_text):
        pass_name = m.group(1)
        preserves = m.group(3)
        entry_fn = m.group(4)
        if "MJ_AN_DOM" not in preserves:
            continue
        lineno_pass = pass_text.count("\n", 0, m.start()) + 1
        if is_suppressed(pass_noqa, lineno_pass, rule):
            continue
        for rel, funcs in tu_funcs.items():
            if entry_fn not in funcs:
                continue
            # Walk same-TU call graph from entry_fn
            visited: set[str] = set()
            stack = [entry_fn]
            calls_newblock: list[str] = []
            updates_valid_an = False
            while stack:
                cur = stack.pop()
                if cur in visited or cur not in funcs:
                    continue
                visited.add(cur)
                _ln, _params, body = funcs[cur]
                if _VALID_AN_MUT_RE.search(body):
                    updates_valid_an = True
                for cm in _IDENT_CALL_RE.finditer(body):
                    callee = cm.group(1)
                    if callee == "_PyMethodJit_NewBlock":
                        calls_newblock.append(cur)
                    elif callee in funcs and callee not in visited:
                        stack.append(callee)
            if calls_newblock and not updates_valid_an:
                fn_line = funcs[entry_fn][0]
                if not is_suppressed(cache.noqa(rel), fn_line, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=fn_line,
                            rule=rule,
                            confidence=0.96,
                            message=(
                                f"pass `{pass_name}` (`{entry_fn}`) declares `preserves` "
                                f"including `MJ_AN_DOM` yet calls `_PyMethodJit_NewBlock` "
                                f"(via `{', '.join(sorted(set(calls_newblock)))}`) without "
                                "invalidating/rebuilding `ctx->valid_an`"
                            ),
                        )
                    )
            break
    return findings


# ---------------------------------------------------------------------------
# Check 43: pj-pass-preserves-honesty
# ---------------------------------------------------------------------------
_CFG_MUT_PATTERNS = (
    ("succ[] write", re.compile(r"(?:->|\.)succ\s*\[[^\]]*\]\s*=(?!=)")),
    ("term write", re.compile(r"(?:->|\.)term\s*=(?!=)")),
    ("guard_targets[] write", re.compile(r"guard_targets\s*\[[^\]]*\]\s*=(?!=)")),
    (
        "edge-rewire helper call",
        re.compile(
            r"\b(?:_PyMethodOpt_BlockRedirectTarget|"
            r"_PyMethodOpt_BlockRemapEdges|"
            r"_PyMethodOpt_BlockSetTerm\w+)\s*\("
        ),
    ),
)


def check_pass_preserves_honesty(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure every Method JIT pass in `pass.c` claiming `preserves` including
    `MJ_AN_DOM` never mutates CFG edges (`succ[]`, `term`, `guard_targets[]`, or
    BlockRedirectTarget/BlockRemapEdges/BlockSetTerm*) anywhere in its same-TU
    transitive call closure without updating `valid_an`."""
    rule = "pj-pass-preserves-honesty"
    findings: list[Finding] = []
    pass_c = "Python/jit/method/passes/pass.c"
    if not (repo / pass_c).is_file():
        return findings

    tu_funcs: dict[str, dict[str, tuple[int, str, str]]] = {}
    for rel in expand_globs(repo, ("Python/jit/method/passes/*.c",)):
        if is_generated_file(rel, cache):
            continue
        tu_funcs[rel] = _extract_c_functions("\n".join(cache.code_lines(rel)))

    pass_text = "\n".join(cache.raw_lines(pass_c))
    pass_noqa = cache.noqa(pass_c)
    for m in _PASS_META_RE.finditer(pass_text):
        pass_name = m.group(1)
        preserves = m.group(3)
        entry_fn = m.group(4)
        if "MJ_AN_DOM" not in preserves:
            continue
        lineno_pass = pass_text.count("\n", 0, m.start()) + 1
        if is_suppressed(pass_noqa, lineno_pass, rule):
            continue
        for rel, funcs in tu_funcs.items():
            if entry_fn not in funcs:
                continue
            visited: set[str] = set()
            stack = [entry_fn]
            mut_sites: list[tuple[str, str]] = []
            updates_valid_an = False
            while stack:
                cur = stack.pop()
                if cur in visited or cur not in funcs:
                    continue
                visited.add(cur)
                _ln, _params, body = funcs[cur]
                if _VALID_AN_MUT_RE.search(body):
                    updates_valid_an = True
                # Exempt functions that only populate a freshly allocated block
                # (Rule 42 already covers _PyMethodJit_NewBlock reachability).
                has_newblock = "_PyMethodJit_NewBlock" in body
                if not has_newblock:
                    for desc, pat in _CFG_MUT_PATTERNS:
                        if pat.search(body):
                            mut_sites.append((cur, desc))
                for cm in _IDENT_CALL_RE.finditer(body):
                    callee = cm.group(1)
                    if callee in funcs and callee not in visited:
                        stack.append(callee)
            if mut_sites and not updates_valid_an:
                fn_line = funcs[entry_fn][0]
                if not is_suppressed(cache.noqa(rel), fn_line, rule):
                    details = ", ".join(
                        sorted({f"{fn} ({d})" for fn, d in mut_sites})
                    )
                    findings.append(
                        Finding(
                            path=rel,
                            line=fn_line,
                            rule=rule,
                            confidence=0.97,
                            message=(
                                f"pass `{pass_name}` (`{entry_fn}`) declares `preserves` "
                                f"including `MJ_AN_DOM` yet mutates CFG via {details} "
                                "without invalidating `valid_an`"
                            ),
                        )
                    )
            break
    return findings


# ---------------------------------------------------------------------------
# Check 44: pj-silent-local-cap
# ---------------------------------------------------------------------------
_LOCAL_LIT_ARR_RE = re.compile(
    r"\b(?:struct\s+)?([A-Za-z_]\w*)\s+([A-Za-z_]\w*)\s*\[\s*(\d+)\s*\]\s*;"
)
_SILENT_CAP_LOOP_TMPL = (
    r"\b(?:for|while)\s*\([^(){{]*&&\s*([A-Za-z_]\w*)\s*<\s*{bound}\b"
)


def check_silent_local_cap(repo: Path, cache: FileCache) -> list[Finding]:
    """Flag local fixed-size arrays with a small numeric literal bound filled in
    a loop whose condition silently truncates (`&& count < N`) without an
    explicit overflow failure/return path (e.g. `MJGuardFixup gfix[16]` vs
    `MJ_MAX_GUARD_FIXUPS`)."""
    rule = "pj-silent-local-cap"
    findings: list[Finding] = []
    globs = (
        "Python/jit/method/passes/*.c",
        "Python/jit/trace/passes/*.c",
    )
    for rel in expand_globs(repo, globs):
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        noqa = cache.noqa(rel)
        for fname, (fn_line, _params, body) in _extract_c_functions(code_text).items():
            if is_suppressed(noqa, fn_line, rule):
                continue
            for am in _LOCAL_LIT_ARR_RE.finditer(body):
                ty, arr_name, bound_str = am.group(1), am.group(2), am.group(3)
                if ty in ("return", "typedef", "extern", "static", "char"):
                    continue
                bound = int(bound_str)
                if bound < 2:
                    continue
                # Skip stack-fallback buffers paired with zone/heap fallback
                if f"<= {bound}" in body and f"{arr_name}" in body and "_Alloc" in body:
                    continue
                loop_re = re.compile(_SILENT_CAP_LOOP_TMPL.format(bound=bound_str))
                for lm in loop_re.finditer(body):
                    counter = lm.group(1)
                    # Check that this counter actually indexes `arr_name`
                    if not re.search(
                        rf"\b{re.escape(arr_name)}\s*\[\s*{re.escape(counter)}\b",
                        body[lm.start() :],
                    ):
                        continue
                    # Exempt when an explicit overflow check rejects >= bound
                    if re.search(
                        rf"\b{re.escape(counter)}\s*(?:>=|>)\s*{bound_str}\b",
                        body,
                    ):
                        continue
                    line_off = body.count("\n", 0, am.start())
                    lineno = fn_line + line_off
                    if is_suppressed(noqa, lineno, rule):
                        continue
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.95,
                            message=(
                                f"in `{fname}`: local `{ty} {arr_name}[{bound_str}]` is "
                                f"filled under silent truncation `&& {counter} < {bound_str}` "
                                "without an overflow failure check; size to the producer's "
                                "`MJ_MAX_*` constant or fail closed"
                            ),
                        )
                    )
                    break
    return findings


# ---------------------------------------------------------------------------
# Check 45: pj-method-use-walk-keeper-aware
# ---------------------------------------------------------------------------
_USE_COUNT_RE = re.compile(r"\buses\s*\[[^\n;]+\]\s*\+\+")
_USE_REWRITE_RE = re.compile(
    r"\b(?:args|a|oa)\s*\[\s*[A-Za-z_]\w*\s*\]\s*==\s*(?:old_r|ref|\(_PyJitRef\)\s*\w+)"
)
_NARGS_WALK_RE = re.compile(r"->nargs\b")
_KEEPER_REF_RE = re.compile(r"\b(?:keeper|_PyTraceUses_Next)\b")
_KEEPER_FREE_RE = re.compile(r"keeper-free\s*:")


def check_method_use_walk_keeper_aware(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure Method JIT IR use-counting and use-rewriting functions are
    keeper-aware (referencing `.keeper` or `_PyTraceUses_Next`), preventing
    DCE / ref-replacement passes from leaving dangling keepers."""
    rule = "pj-method-use-walk-keeper-aware"
    findings: list[Finding] = []
    globs = (
        "Python/jit/method/*.c",
        "Python/jit/method/lower/*.c",
        "Python/jit/method/passes/*.c",
        "Python/jit/method/internal.h",
    )
    for rel in expand_globs(repo, globs):
        if is_generated_file(rel, cache):
            continue
        raw_lines = cache.raw_lines(rel)
        code_text = "\n".join(cache.code_lines(rel))
        noqa = cache.noqa(rel)
        for fname, (fn_line, _params, body) in _extract_c_functions(code_text).items():
            if is_suppressed(noqa, fn_line, rule):
                continue
            if not _NARGS_WALK_RE.search(body):
                continue
            if not (_USE_COUNT_RE.search(body) or _USE_REWRITE_RE.search(body)):
                continue
            if _KEEPER_REF_RE.search(body):
                continue
            end_line = fn_line + body.count("\n")
            raw_slice = "\n".join(raw_lines[max(0, fn_line - 2) : end_line + 1])
            if _KEEPER_FREE_RE.search(raw_slice):
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=fn_line,
                    rule=rule,
                    confidence=0.95,
                    message=(
                        f"function `{fname}` walks/counts/rewrites IR instruction "
                        "operands without handling `ins->keeper` (or annotate "
                        "`/* keeper-free: <reason> */`)"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 46: pj-aux-edge-single-source
# ---------------------------------------------------------------------------
_AUX_EDGE_FIELD_RE = re.compile(
    r"\b(fast_t2_bid|ret1_bid|ret2_bid|tail_t2_bid|leaf_fb_bid)\b"
)


def check_aux_edge_single_source(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid direct reads/writes of the 5 auxiliary CFG edge fields inside
    `Python/jit/method/passes/*.c` outside `dom.c` (the single owner driven by
    `MJ_BLOCK_AUX_EDGES`)."""
    rule = "pj-aux-edge-single-source"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/passes/*.c",)):
        if is_generated_file(rel, cache) or rel.endswith("/dom.c"):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            m = _AUX_EDGE_FIELD_RE.search(line)
            if m:
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            f"direct access to aux edge field `{m.group(1)}` outside "
                            "`passes/dom.c`; use `MJ_BLOCK_AUX_EDGES` / "
                            "`_PyMethodOpt_Block{AuxEdges,HasAuxEdges,ForEachEdge,RemapEdges}`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 47: pj-verify-stage-enum
# ---------------------------------------------------------------------------
_VERIFY_STAGE_STRCMP_RE = re.compile(r"\bstrn?cmp\s*\(\s*stage\b")


def check_verify_stage_enum(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid string `strcmp(stage, ...)` dispatch inside JIT verifiers; use
    the typed `MJVerifyStage` enum instead."""
    rule = "pj-verify-stage-enum"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/**/verify.c",)):
        if is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _VERIFY_STAGE_STRCMP_RE.search(line):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "string comparison on verifier `stage`; use typed "
                            "`MJVerifyStage` enum instead of `strcmp(stage, ...)`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 48: pj-asm-bind-oom-guard
# ---------------------------------------------------------------------------
_ASM_LABELS_INDEX_RE = re.compile(r"\ba->labels\s*\[")
_ASM_OOM_GUARD_RE = re.compile(r"\ba->failed\b")
_ASM_NLABELS_GUARD_RE = re.compile(r"\ba->nlabels\b")
_ASM_LABEL_RET0_RE = re.compile(r"\breturn\s+0\s*;")


def check_asm_bind_oom_guard(repo: Path, cache: FileCache) -> list[Finding]:
    """Require `_PyJitAsm_Bind` and all direct `a->labels[...]` indexers in
    JIT assembler code to guard against `a->failed` and `a->nlabels` bounds,
    and forbid `_PyJitAsm_Label` from returning valid label `0` on OOM (B08)."""
    rule = "pj-asm-bind-oom-guard"
    findings: list[Finding] = []
    globs = (
        "Python/jit/core/api/jit_asm.h",
        "Python/jit/core/asm.c",
        "Python/jit/backends/*/asm.h",
    )
    for rel in expand_globs(repo, globs):
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        noqa = cache.noqa(rel)
        for fname, (fn_line, _params, body) in _extract_c_functions(code_text).items():
            if is_suppressed(noqa, fn_line, rule):
                continue
            if fname == "_PyJitAsm_Label":
                if _ASM_LABEL_RET0_RE.search(body):
                    findings.append(
                        Finding(
                            path=rel,
                            line=fn_line,
                            rule=rule,
                            confidence=0.99,
                            message=(
                                "`_PyJitAsm_Label` returns `0` on failure, which "
                                "aliases valid label 0 and permits NULL dereference "
                                "on OOM; return `_PyJIT_NO_LABEL` (-1) instead"
                            ),
                        )
                    )
                continue
            m = _ASM_LABELS_INDEX_RE.search(body)
            if not m:
                continue
            prefix = body[: m.start()]
            if not (_ASM_OOM_GUARD_RE.search(prefix) and _ASM_NLABELS_GUARD_RE.search(prefix)):
                findings.append(
                    Finding(
                        path=rel,
                        line=fn_line + body.count("\n", 0, m.start()),
                        rule=rule,
                        confidence=0.98,
                        message=(
                            f"in `{fname}`: `a->labels[...]` indexed without prior "
                            "`a->failed` and `a->nlabels` bounds guards (B08/V52)"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 49: pj-liveness-idom-convergence
# ---------------------------------------------------------------------------
_CONV_FN_NAMES = ("mj_compute_frame_liveness", "_PyMethodOpt_DomComputeIdom")
_VOID_RET_RE = re.compile(
    r"\bvoid\s+(?:mj_compute_frame_liveness|_PyMethodOpt_DomComputeIdom)\s*\("
)
_TINY_CAP_RE = re.compile(r"\b(?:iter\s*<\s*16|max_iters\s*=\s*has_be\s*\?\s*16\s*:\s*1)\b")
_DISCARDED_CALL_RE = re.compile(
    r"^\s*(?:mj_compute_frame_liveness|_PyMethodOpt_DomComputeIdom)\s*\("
)


def check_liveness_idom_convergence(repo: Path, cache: FileCache) -> list[Finding]:
    """Require `mj_compute_frame_liveness` and `_PyMethodOpt_DomComputeIdom`
    to return a convergence flag (not `void`), scale iteration caps beyond 16,
    and have callers check the returned convergence flag (B07/B21)."""
    rule = "pj-liveness-idom-convergence"
    findings: list[Finding] = []
    globs = (
        "Python/jit/method/opt.h",
        "Python/jit/method/passes/rc.c",
        "Python/jit/method/passes/dom.c",
        "Python/jit/method/passes/pass.c",
    )
    for rel in expand_globs(repo, globs):
        if is_generated_file(rel, cache):
            continue
        code_lines = cache.code_lines(rel)
        code_text = "\n".join(code_lines)
        noqa = cache.noqa(rel)
        for m in _VOID_RET_RE.finditer(code_text):
            lineno = code_text.count("\n", 0, m.start()) + 1
            if not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "fixed-point analysis (`mj_compute_frame_liveness` / "
                            "`_PyMethodOpt_DomComputeIdom`) must return convergence "
                            "status `int`, not `void` (B07/B21)"
                        ),
                    )
                )
        for fname, (fn_line, _params, body) in _extract_c_functions(code_text).items():
            if fname not in _CONV_FN_NAMES:
                continue
            tm = _TINY_CAP_RE.search(body)
            if tm:
                lineno = fn_line + body.count("\n", 0, tm.start())
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.99,
                            message=(
                                f"in `{fname}`: hardcoded 16-iteration fixed-point "
                                "cap can silently truncate convergence on long CFGs; "
                                "scale with block count and return convergence status"
                            ),
                        )
                    )
        for lineno, line in enumerate(code_lines, 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            if _DISCARDED_CALL_RE.match(line):
                prev = code_lines[lineno - 2] if lineno >= 2 else ""
                if re.search(r"\b(?:static|extern|int|void)\s*$", prev.strip()):
                    continue
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.97,
                        message=(
                            "ignored convergence return value of "
                            "`mj_compute_frame_liveness` / `_PyMethodOpt_DomComputeIdom`; "
                            "check convergence and fail closed when unconverged"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 50: pj-no-zero-tls-offset-sentinel
# ---------------------------------------------------------------------------
_TLS_OFF_CALL_RE = re.compile(r"\b_PyHonesty_ThreadOffset\s*\(\s*\)")
_TLS_OFF_GUARD_RE = re.compile(
    r"(?:tls_off\s*<\s*0|tls_off\s*>=\s*0|_PyHonesty_NO_TLS_OFFSET|tls_off\s*==\s*-1)"
)
_ELSE_RET0_RE = re.compile(r"#\s*else\b[^#]*\breturn\s+0\s*;", re.DOTALL)


def check_no_zero_tls_offset_sentinel(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid `_PyHonesty_ThreadOffset()` from returning `0` as an unsupported
    platform sentinel and require JIT scope emitters to guard against negative
    / `_PyHonesty_NO_TLS_OFFSET` before emitting native TLS accesses (B03)."""
    rule = "pj-no-zero-tls-offset-sentinel"
    findings: list[Finding] = []
    honesty_rel = "Python/honesty.c"
    if (repo / honesty_rel).is_file():
        code_text = "\n".join(cache.code_lines(honesty_rel))
        noqa = cache.noqa(honesty_rel)
        funcs = _extract_c_functions(code_text)
        if "_PyHonesty_ThreadOffset" in funcs:
            fn_line, _params, body = funcs["_PyHonesty_ThreadOffset"]
            em = _ELSE_RET0_RE.search(body)
            if em and not is_suppressed(noqa, fn_line + body.count("\n", 0, em.start()), rule):
                findings.append(
                    Finding(
                        path=honesty_rel,
                        line=fn_line + body.count("\n", 0, em.start()),
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "`_PyHonesty_ThreadOffset()` returns `0` in `#else`; "
                            "return `_PyHonesty_NO_TLS_OFFSET` (-1) so unsupported "
                            "platforms (Darwin) cannot emit bogus TP+0 accesses (B03)"
                        ),
                    )
                )
    for rel in expand_globs(repo, ("Python/jit/backends/*/trace.c",)):
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        noqa = cache.noqa(rel)
        for fname, (fn_line, _params, body) in _extract_c_functions(code_text).items():
            if not _TLS_OFF_CALL_RE.search(body):
                continue
            if is_suppressed(noqa, fn_line, rule):
                continue
            if not _TLS_OFF_GUARD_RE.search(body):
                findings.append(
                    Finding(
                        path=rel,
                        line=fn_line,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            f"in `{fname}`: `_PyHonesty_ThreadOffset()` used without "
                            "guarding against unsupported sentinel (`< 0` / "
                            "`_PyHonesty_NO_TLS_OFFSET`) before emitting TLS access (B03)"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 51: pj-no-group-span-confusion
# ---------------------------------------------------------------------------
_GROUP_SPAN_CONFUSION_RE = re.compile(
    r"_PyIR_ROLE_GROUP\b[^{};]*\{[^}]*\b_PyIR_SpanBounds\s*\(", re.DOTALL
)


def check_no_group_span_confusion(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid calling `_PyIR_SpanBounds()` inside a `_PyIR_ROLE_GROUP` branch
    (A01 P0: GROUP is a fixed home group, whereas `_PyIR_SpanBounds` takes a
    span ordinal for COUNT-encoded spans like Build.Map and Unpack)."""
    rule = "pj-no-group-span-confusion"
    findings: list[Finding] = []
    globs = (
        "Python/jit/**/*.c",
        "Python/jit/**/*.h",
        "Include/internal/pycore_ir*.h",
    )
    for rel in expand_globs(repo, globs):
        if is_generated_file(rel, cache):
            continue
        code_text = "\n".join(cache.code_lines(rel))
        noqa = cache.noqa(rel)
        for m in _GROUP_SPAN_CONFUSION_RE.finditer(code_text):
            lineno = code_text.count("\n", 0, m.start()) + 1
            if is_suppressed(noqa, lineno, rule):
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.99,
                    message=(
                        "`_PyIR_SpanBounds()` called inside a `_PyIR_ROLE_GROUP` "
                        "branch (A01): use `_PyIR_WalkHomeAccesses()` / "
                        "`_PyIR_HomeAccessAt()` / `_PyIR_WrittenHomeMask()`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 52: pj-home-access-single-source
# ---------------------------------------------------------------------------
_FMT_ROLES_LOOP_RE = re.compile(r"\bfmt\s*->\s*roles\s*\[")


def check_home_access_single_source(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid ad-hoc `fmt->roles[]` register-IR slot-scanning loops in migrated
    Method-JIT consumers; require `_PyIR_WalkHomeAccesses` / `_PyIR_HomeAccessAt`
    / `_PyIR_WrittenHomeMask` (A01)."""
    rule = "pj-home-access-single-source"
    findings: list[Finding] = []
    migrated = (
        "Python/jit/method/plan.c",
        "Python/jit/method/lower/alloc.c",
        "Python/jit/method/codegen.c",
        "Python/jit/method/lower/calls.c",
        "Python/jit/method/passes/dom.c",
    )
    for rel in migrated:
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if _FMT_ROLES_LOOP_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "ad-hoc `fmt->roles[]` register-IR slot scan in migrated "
                            "Method-JIT consumer (A01); use `_PyIR_WalkHomeAccesses()`, "
                            "`_PyIR_HomeAccessAt()`, or `_PyIR_WrittenHomeMask()`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 53: pj-viter-edge-boundary
# ---------------------------------------------------------------------------
_VITER_RAW_EDGE_RE = re.compile(r"(?:\.|->)\s*(?:succ|guard_targets)\s*\[")
_VITER_FIN_DEF_RE = re.compile(
    r"(?m)^_PyMethodSpecial_FinalizeVirtualIters\s*\([^)]*\)\s*\{"
)


def check_viter_edge_boundary(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid direct `.succ[]` / `.guard_targets[]` traversal or mutation inside
    `_PyMethodSpecial_FinalizeVirtualIters`; require `_PyMethodOpt_BlockForEachEdge`
    and `_PyMethodOpt_BlockRemapEdges` (A05)."""
    rule = "pj-viter-edge-boundary"
    findings: list[Finding] = []
    rel = "Python/jit/method/lower/viter.c"
    if not (repo / rel).is_file():
        return findings
    code_text = "\n".join(cache.code_lines(rel))
    noqa = cache.noqa(rel)
    for def_m in _VITER_FIN_DEF_RE.finditer(code_text):
        brace_open = def_m.end() - 1
        depth = 0
        pos = brace_open
        n = len(code_text)
        while pos < n:
            ch = code_text[pos]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    break
            pos += 1
        body = code_text[brace_open : pos + 1]
        fn_line = code_text.count("\n", 0, brace_open) + 1
        for m in _VITER_RAW_EDGE_RE.finditer(body):
            lineno = fn_line + body.count("\n", 0, m.start())
            if is_suppressed(noqa, lineno, rule):
                continue
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.99,
                    message=(
                        "direct `succ[]` / `guard_targets[]` access inside "
                        "`_PyMethodSpecial_FinalizeVirtualIters` (A05); use "
                        "`_PyMethodOpt_BlockForEachEdge` / `_PyMethodOpt_BlockRemapEdges`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 54: pj-no-numeric-viter-role
# ---------------------------------------------------------------------------
_NUM_VITER_ROLE_RE = re.compile(r"\bviter_role\s*(?:==|!=|=)\s*\d+\b")


def check_no_numeric_viter_role(repo: Path, cache: FileCache) -> list[Finding]:
    """Enforce typed `MJViterRole` enum constants (`MJ_VITER_ROLE_*`) instead
    of numeric literals on `viter_role` (A05)."""
    rule = "pj-no-numeric-viter-role"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/**/*.c", "Python/jit/method/**/*.h")):
        if is_generated_file(rel, cache):
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if _NUM_VITER_ROLE_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "numeric literal assigned/compared with `viter_role` (A05); "
                            "use typed `MJ_VITER_ROLE_*` enum values"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 55: pj-indirect-call-hint-abi
# ---------------------------------------------------------------------------
_CVALUE_HINT_RESULT_RE = re.compile(
    r"hint\s*\[\s*v_meth\s*\]\s*=\s*[^;]*_Py(?:Trace|Jit)Target_CAbi\s*\.\s*results\s*\["
)


def check_indirect_call_hint_abi(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid indexing `_PyTraceTarget_CAbi.results[]` for indirect-call
    method-pointer hints in `Python/jit/target/alloc.c`; require
    `_PyTraceTarget_CAbi.indirect_call_reg` (A06)."""
    rule = "pj-indirect-call-hint-abi"
    findings: list[Finding] = []
    rel = "Python/jit/target/alloc.c"
    if not (repo / rel).is_file():
        return findings
    code_text = "\n".join(cache.code_lines(rel))
    noqa = cache.noqa(rel)
    for m in _CVALUE_HINT_RESULT_RE.finditer(code_text):
        lineno = code_text.count("\n", 0, m.start()) + 1
        if is_suppressed(noqa, lineno, rule):
            continue
        findings.append(
            Finding(
                path=rel,
                line=lineno,
                rule=rule,
                confidence=0.99,
                message=(
                    "indirect-call allocation hint uses `_PyTraceTarget_CAbi.results[]` "
                    "instead of `_PyTraceTarget_CAbi.indirect_call_reg` (A06: breaks "
                    "AArch64 where indirect call reg is X9, not X0)"
                ),
            )
        )
    return findings


# ---------------------------------------------------------------------------
# Check 56: pj-target-token-parity
# ---------------------------------------------------------------------------
_A64_LEAK_RE = re.compile(
    r"\b(?:A64_[A-Z0-9_]+|a64_[a-z0-9_]+\s*\(|__aarch64__|_M_ARM64|generated_a64_lower\.h)\b"
)


def check_target_token_parity(repo: Path, cache: FileCache) -> list[Finding]:
    """Extend target-leak isolation (Rule 3) to cover AArch64 register/encoder
    tokens, `#ifdef __aarch64__`, and AArch64 generated headers in generic
    compiler files."""
    rule = "pj-target-token-parity"
    findings: list[Finding] = []
    for rel in expand_globs(repo, GENERIC_COMPILER_GLOBS):
        if is_generated_file(rel, cache):
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            m = _A64_LEAK_RE.search(line)
            if m and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            f"AArch64 target token `{m.group(0).strip()}` in generic "
                            "compiler file; route through `target/api/` or `backends/aarch64/`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 57: pj-no-x86-patchcall5-leak
# ---------------------------------------------------------------------------
_PATCHCALL5_RE = re.compile(r"\b(?:_PyMethodTarget_)?PatchCall5\w*\b")


def check_no_x86_patchcall5_leak(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid x86-specific `PatchCall5` naming in JIT target APIs and callers;
    require encoding-independent `_PyMethodTarget_PatchDirectCall*`."""
    rule = "pj-no-x86-patchcall5-leak"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/**/*.c", "Python/jit/**/*.h")):
        if is_generated_file(rel, cache):
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            m = _PATCHCALL5_RE.search(line)
            if m and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            f"x86-specific direct-call symbol `{m.group(0)}` leaks "
                            "5-byte call-instruction assumption; use "
                            "`_PyMethodTarget_PatchDirectCall*`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 58: pj-compat-raw-setter-ownership
# ---------------------------------------------------------------------------
_CELL_SET_MACRO_RE = re.compile(
    r"#\s*define\s+PyCell_SET\b[^\n]*(?:\\\n[^\n]*)*\bPyCell_Set\s*\("
)


def check_compat_raw_setter_ownership(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid aliasing raw no-refcount `PyCell_SET` onto owning `PyCell_Set`
    in `Include/cpython/pyvalue_borrow_compat.h` (C01 P0: causes double-decref
    or leak when extensions transfer ownership under the raw setter contract)."""
    rule = "pj-compat-raw-setter-ownership"
    findings: list[Finding] = []
    rel = "Include/cpython/pyvalue_borrow_compat.h"
    if not (repo / rel).is_file():
        return findings
    code_text = "\n".join(cache.code_lines(rel))
    noqa = cache.noqa(rel)
    for m in _CELL_SET_MACRO_RE.finditer(code_text):
        lineno = code_text.count("\n", 0, m.start()) + 1
        if is_suppressed(noqa, lineno, rule):
            continue
        findings.append(
            Finding(
                path=rel,
                line=lineno,
                rule=rule,
                confidence=0.99,
                message=(
                    "`PyCell_SET` aliases checked/owning `PyCell_Set()` (C01 P0); "
                    "raw setter must not silently change caller ownership semantics"
                ),
            )
        )
    return findings


# ---------------------------------------------------------------------------
# Check 59: pj-policy-cache-key-collision
# ---------------------------------------------------------------------------
_LOSSY_POLICY_KEY_RE = re.compile(r"\^\s*warmup\b[^\n;]*\|\s*1u?\b")


def check_policy_cache_key_collision(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid lossy `^ warmup) | 1u` cache-key mixing in JIT policy key
    computation (C12 / A04: drops bit 0 so adjacent warmups like 1024 and 1025
    collide to the same cached key)."""
    rule = "pj-policy-cache-key-collision"
    findings: list[Finding] = []
    for rel in ("Include/internal/pycore_jit.h", "Python/jit/core/policy.c"):
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if _LOSSY_POLICY_KEY_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "lossy `^ warmup) | 1u` policy cache key collides adjacent "
                            "even/odd warmup thresholds (C12); use an exact generation key"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 60: pj-lint-registry-parity
# ---------------------------------------------------------------------------
_CAT_RULE_KEY_RE = re.compile(r"^  (pj-[a-z0-9-]+):\s*$")
_CAT_STATIC_TRUE_RE = re.compile(r"^    static_check:\s*true\s*$")


def check_lint_registry_parity(repo: Path, cache: FileCache) -> list[Finding]:
    """Verify exact 1-to-1 set equality (and zero duplicates) across
    `ALL_RULES`, `CHECK_DISPATCH`, and `pyjit/lint/catalog.yaml` entries
    marked `static_check: true`."""
    rule = "pj-lint-registry-parity"
    findings: list[Finding] = []
    cat_path = Path(__file__).resolve().parent.parent / "lint" / "catalog.yaml"
    cat_rel = "pyjit/lint/catalog.yaml"

    seen: set[str] = set()
    for r in ALL_RULES:
        if r in seen:
            findings.append(
                Finding(
                    path="pyjit/tools/lint_static.py",
                    line=1,
                    rule=rule,
                    confidence=1.0,
                    message=f"duplicate rule `{r}` in ALL_RULES",
                )
            )
        seen.add(r)

    dispatch_keys = set(CHECK_DISPATCH.keys())
    if seen != dispatch_keys:
        missing_d = sorted(seen - dispatch_keys)
        extra_d = sorted(dispatch_keys - seen)
        findings.append(
            Finding(
                path="pyjit/tools/lint_static.py",
                line=1,
                rule=rule,
                confidence=1.0,
                message=(
                    f"ALL_RULES vs CHECK_DISPATCH drift: missing={missing_d} "
                    f"extra={extra_d}"
                ),
            )
        )

    if not cat_path.is_file():
        findings.append(
            Finding(
                path=cat_rel,
                line=1,
                rule=rule,
                confidence=1.0,
                message=f"lint catalog not found at `{cat_path}`",
            )
        )
        return findings

    cat_static: list[str] = []
    cur_rule: str | None = None
    for lineno, raw in enumerate(cat_path.read_text(encoding="utf-8").splitlines(), 1):
        m = _CAT_RULE_KEY_RE.match(raw)
        if m:
            cur_rule = m.group(1)
            continue
        if cur_rule is not None and _CAT_STATIC_TRUE_RE.match(raw):
            if cur_rule in cat_static:
                findings.append(
                    Finding(
                        path=cat_rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.0,
                        message=f"duplicate static_check rule `{cur_rule}` in catalog.yaml",
                    )
                )
            cat_static.append(cur_rule)

    cat_set = set(cat_static)
    missing_cat = sorted(seen - cat_set)
    extra_cat = sorted(cat_set - seen)
    if missing_cat or extra_cat:
        findings.append(
            Finding(
                path=cat_rel,
                line=1,
                rule=rule,
                confidence=1.0,
                message=(
                    f"catalog.yaml static_check parity drift: missing_in_catalog={missing_cat} "
                    f"extra_in_catalog={extra_cat}"
                ),
            )
        )
    return findings


# ---------------------------------------------------------------------------
# Check 61: pj-hash-mix-unsigned-parity
# ---------------------------------------------------------------------------
_SIGNED_MIX_SHIFT_RE = re.compile(
    r"(?:arith\.Shr\b|_PyJIT_OP_arith_Shr\b|_pyjit_sink_shr_v\b|_PyTRACE_OP_int_Sar\b)"
    r"[^\n;]*\b(?:17|8)\b"
)


def check_hash_mix_unsigned_parity(repo: Path, cache: FileCache) -> list[Finding]:
    """Require unsigned logical right shifts (arith.ShrU) in container hash
    mixing (`_PyHash_MixIndex` 17/8 XOR-shift recurrence) across ROP and JIT
    emitters so C, ROP, and JIT match across all 64 bits (P1-7)."""
    rule = "pj-hash-mix-unsigned-parity"
    findings: list[Finding] = []
    targets = (
        "Python/register_ops/tests.rop",
        "Python/jit/ir/intrinsic_emit.c",
        "Python/jit/method/lower/dict.c",
        "Python/jit/method/lower/set.c",
        "Python/jit/method/inline_vframe.c",
        "Python/jit/method/expand.h",
    )
    for rel in targets:
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for idx, line in enumerate(lines):
            # Look at 3-line window to catch multi-line calls like
            # _PyMethodJit_BeEmitBinop(\n be, _PyJIT_OP_arith_Shr, ..., 17)
            window = " ".join(lines[idx : min(len(lines), idx + 3)])
            if not _SIGNED_MIX_SHIFT_RE.search(window):
                continue
            # Ensure the signed shift token itself is on this line
            if not re.search(
                r"\b(?:arith\.Shr|_PyJIT_OP_arith_Shr|_pyjit_sink_shr_v|_PyTRACE_OP_int_Sar)\b",
                line,
            ):
                continue
            # Confirm we are inside a hash-mixing context (nearby Xor or MixHash/SetContainsFast)
            ctx_lo = max(0, idx - 12)
            ctx_hi = min(len(lines), idx + 12)
            ctx = "\n".join(lines[ctx_lo:ctx_hi])
            if not re.search(r"\b(?:arith\.Xor|_PyJIT_OP_arith_Xor|MixHash|mix_hash|SetContainsFast)\b", ctx):
                continue
            lineno = idx + 1
            if not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "signed right shift used in _PyHash_MixIndex (17/8) recurrence (P1-7); "
                            "use unsigned arith.ShrU / _PyJIT_OP_arith_ShrU / _pyjit_sink_shru_v"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 62: pj-set-linear-probes-macro
# ---------------------------------------------------------------------------
_HARDCODED_PROBE9_ROP_RE = re.compile(r"\barith\.Add\s+%idx\w*\s*,\s*9\b")
_HARDCODED_PROBE9_C_RE = re.compile(r"(?:emit_const|BeConst)\s*\([^;\n]*,\s*9\s*\)")


def check_set_linear_probes_macro(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid hardcoded literal `9` linear-probe bounds in ROP and JIT set fast
    paths; require canonical `_PySET_LINEAR_PROBES` / `obj.SetLinearProbes`
    so non-default LINEAR_PROBES builds remain sound (P1-8)."""
    rule = "pj-set-linear-probes-macro"
    findings: list[Finding] = []
    targets = (
        "Python/register_ops/tests.rop",
        "Python/jit/ir/intrinsic_emit.c",
        "Python/jit/method/lower/set.c",
        "Python/jit/method/inline_vframe.c",
    )
    for rel in targets:
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        is_rop = rel.endswith(".rop")
        pat = _HARDCODED_PROBE9_ROP_RE if is_rop else _HARDCODED_PROBE9_C_RE
        for idx, line in enumerate(lines):
            if not pat.search(line):
                continue
            ctx_lo = max(0, idx - 15)
            ctx_hi = min(len(lines), idx + 15)
            ctx = "\n".join(lines[ctx_lo:ctx_hi])
            if not re.search(r"\b(?:SetEntry|Set\.mask|Set_mask|p_mask|p1_mask|Probe1)\b", ctx):
                continue
            lineno = idx + 1
            if not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "hardcoded set linear-probe count `9` (P1-8); "
                            "use `_PySET_LINEAR_PROBES` / `obj.SetLinearProbes`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 63: pj-nodrain-not-frame-stable
# ---------------------------------------------------------------------------
_NODRAIN_CHECK_RE = re.compile(r"\b_PyJIT_CLOSE_NODRAIN\b")
_BACKEND_NODRAIN_PIN_RE = re.compile(
    r"if\s*\(\s*!\s*(?:is_nodrain|cc->nodrain)\b[^\n{]*\{"
)


def check_nodrain_not_frame_stable(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid using `_PyJIT_CLOSE_NODRAIN` as a frame/heap/GIL stability
    predicate in `opt.h`, `dom.c`, `opt.c`, `codegen.c`, and backends' cold
    close emitters (P0-9). Use `_PyJitClose_MayInvokeDealloc` instead."""
    rule = "pj-nodrain-not-frame-stable"
    findings: list[Finding] = []

    # 1. opt.h, dom.c, codegen.c must never test _PyJIT_CLOSE_NODRAIN directly
    for rel in (
        "Python/jit/method/opt.h",
        "Python/jit/method/passes/dom.c",
        "Python/jit/method/codegen.c",
    ):
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if _NODRAIN_CHECK_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "`_PyJIT_CLOSE_NODRAIN` does not guarantee GIL/frame/heap stability (P0-9); "
                            "use `_PyJitClose_MayInvokeDealloc(ins)`"
                        ),
                    )
                )

    # 2. opt.c must not test `(ins->imm & _PyJIT_CLOSE_NODRAIN) == 0` / `(u->imm & _PyJIT_CLOSE_NODRAIN) == 0`
    #    for frame/heap invalidation (setting NODRAIN flags when upgrading is allowed)
    opt_rel = "Python/jit/method/passes/opt.c"
    if (repo / opt_rel).is_file():
        lines = cache.code_lines(opt_rel)
        noqa = cache.noqa(opt_rel)
        for idx, line in enumerate(lines):
            if not re.search(r"&\s*_PyJIT_CLOSE_NODRAIN\s*\)\s*==\s*0", line):
                continue
            # Allow `if (rewrite && ...)` upgrade checks that immediately OR _PyJIT_CLOSE_NODRAIN
            ctx = "\n".join(lines[max(0, idx - 1) : min(len(lines), idx + 3)])
            if "rewrite" in ctx and "|=" in ctx:
                continue
            lineno = idx + 1
            if not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=opt_rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.98,
                        message=(
                            "testing `_PyJIT_CLOSE_NODRAIN == 0` for frame/heap stability in opt.c (P0-9); "
                            "use `_PyJitClose_MayInvokeDealloc`"
                        ),
                    )
                )

    # 3. x86_64/aarch64 method.c must not gate FlushPinnedLocals/ReloadPinnedLocals on !is_nodrain / !cc->nodrain
    for rel in (
        "Python/jit/backends/x86_64/method.c",
        "Python/jit/backends/aarch64/method.c",
    ):
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for idx, line in enumerate(lines):
            if not _BACKEND_NODRAIN_PIN_RE.search(line):
                continue
            body = "\n".join(lines[idx : min(len(lines), idx + 4)])
            if (
                "_PyMethodTarget_FlushPinnedLocals" in body
                or "_PyMethodTarget_ReloadPinnedLocals" in body
            ):
                lineno = idx + 1
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.99,
                            message=(
                                "gating pinned-local flush/reload on `!is_nodrain` in cold close stub (P0-9); "
                                "gate on `!is_safe_dealloc` (`cc->nodrain & 4u`) instead"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 64: pj-osr-gate-patch-checked
# ---------------------------------------------------------------------------
_DISCARD_OSR_GATE_RE = re.compile(
    r"\(\s*void\s*\)\s*_PyJitTarget_(?:Bypass|Restore)OsrGate\b"
)
_UNCHECKED_BYPASS_STMT_RE = re.compile(
    r"^\s*_PyJitTarget_BypassOsrGate\s*\("
)


def check_osr_gate_patch_checked(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid discarding return codes of `_PyJitTarget_BypassOsrGate` /
    `_PyJitTarget_RestoreOsrGate` and require `_PyJitMemory_Patch` to fail
    closed via `Py_FatalError` on post-write RX restoration failure (P0-14)."""
    rule = "pj-osr-gate-patch-checked"
    findings: list[Finding] = []
    for rel in sorted(
        str(p.relative_to(repo)) for p in (repo / "Python" / "jit" / "trace").glob("*.c")
    ):
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if (
                _DISCARD_OSR_GATE_RE.search(line)
                or _UNCHECKED_BYPASS_STMT_RE.search(line)
            ) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "discarding return value of `_PyJitTarget_BypassOsrGate`/`RestoreOsrGate` (P0-14); "
                            "always check patch status explicitly"
                        ),
                    )
                )

    mem_rel = "Python/jit/core/memory.c"
    if (repo / mem_rel).is_file():
        lines = cache.code_lines(mem_rel)
        noqa = cache.noqa(mem_rel)
        in_patch = False
        brace_depth = 0
        patch_start = 0
        patch_lines: list[tuple[int, str]] = []
        for lineno, line in enumerate(lines, 1):
            if not in_patch:
                if re.match(r"^_PyJitMemory_Patch\s*\(", line):
                    in_patch = True
                    patch_start = lineno
                    brace_depth = 0
            if in_patch:
                patch_lines.append((lineno, line))
                brace_depth += line.count("{") - line.count("}")
                if brace_depth == 0 and any("{" in l for _, l in patch_lines):
                    break
        if patch_lines:
            body = "\n".join(l for _, l in patch_lines)
            if "Py_FatalError" not in body and not is_suppressed(noqa, patch_start, rule):
                findings.append(
                    Finding(
                        path=mem_rel,
                        line=patch_start,
                        rule=rule,
                        confidence=0.95,
                        message=(
                            "`_PyJitMemory_Patch` lacks fail-closed `Py_FatalError` on "
                            "post-write RX restoration failure (P0-14)"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 65: pj-set-uses-get-size
# ---------------------------------------------------------------------------
_SET_CHECK_RE = re.compile(r"\b(?:PySet_CheckExact|PySet_Check|PyAnySet_Check|PyFrozenSet_CheckExact|PyFrozenSet_Check)\s*\(\s*(\w+)\s*\)")
_PY_SIZE_CALL_RE = re.compile(r"\bPy_SIZE\s*\(\s*(\w+)\s*\)")
_SET_PARAM_RE = re.compile(r"\bPySetObject\s*\*\s*(\w+)\b")


def check_set_uses_get_size(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid `Py_SIZE(o)` on `PySetObject*` or inside branches gated by
    `PySet_Check*` / `PyAnySet_Check` (P0-1: `PyVarObject.ob_size` on a set is
    `fill` including dummy entries, not active element count `PySet_GET_SIZE`)."""
    rule = "pj-set-uses-get-size"
    findings: list[Finding] = []
    scan_dirs = ("Python", "Objects", "Modules")
    for sdir in scan_dirs:
        root = repo / sdir
        if not root.is_dir():
            continue
        for path in sorted(root.glob("*.c")):
            rel = str(path.relative_to(repo))
            # Objects/setobject.c uses Py_SIZE only for internal fill/ob_size definitions if any
            if rel == "Objects/setobject.c":
                continue
            lines = cache.code_lines(rel)
            noqa = cache.noqa(rel)
            for idx, line in enumerate(lines):
                m_sz = _PY_SIZE_CALL_RE.search(line)
                if not m_sz:
                    continue
                var = m_sz.group(1)
                # Check preceding 6 lines for PySet_Check*(var) in the governing condition
                ctx_prev = "\n".join(lines[max(0, idx - 6) : idx + 1])
                flagged = False
                for m_sc in _SET_CHECK_RE.finditer(ctx_prev):
                    if m_sc.group(1) == var:
                        flagged = True
                        break
                # Also check enclosing function signature/locals for `PySetObject *var`
                if not flagged:
                    ctx_fn = "\n".join(lines[max(0, idx - 30) : idx + 1])
                    for m_sp in _SET_PARAM_RE.finditer(ctx_fn):
                        if m_sp.group(1) == var:
                            flagged = True
                            break
                if flagged:
                    lineno = idx + 1
                    if not is_suppressed(noqa, lineno, rule):
                        findings.append(
                            Finding(
                                path=rel,
                                line=lineno,
                                rule=rule,
                                confidence=0.99,
                                message=(
                                    f"`Py_SIZE({var})` reads `fill` (including dummies) on PySetObject (P0-1); "
                                    f"use `PySet_GET_SIZE({var})` for active membership count"
                                ),
                            )
                        )
    return findings


# ---------------------------------------------------------------------------
# Check 66: pj-fixed-sweep-convergence
# ---------------------------------------------------------------------------
_FIXED_ITER_LOOP_RE = re.compile(r"\bfor\s*\(\s*int\s+iter\s*=\s*0\s*;\s*iter\s*<=?\s*[^;]+;\s*iter\+\+\s*\)")
_CONVERGED_TOKEN_RE = re.compile(r"\b\w*converged\b")


def check_fixed_sweep_convergence(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid fixed-iteration dataflow sweeps in passes/{opt,licm,rc,dom}.c
    without explicit convergence tracking or fail-closed return (P1-11/P1-12)."""
    rule = "pj-fixed-sweep-convergence"
    findings: list[Finding] = []
    targets = (
        "Python/jit/method/passes/opt.c",
        "Python/jit/method/passes/licm.c",
        "Python/jit/method/passes/rc.c",
        "Python/jit/method/passes/dom.c",
    )
    for rel in targets:
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        n = len(lines)
        for idx, line in enumerate(lines):
            if not _FIXED_ITER_LOOP_RE.search(line):
                continue
            lineno = idx + 1
            # Scan loop body via brace depth to find its closing brace.
            depth = 0
            started = False
            end_idx = idx
            for j in range(idx, min(n, idx + 120)):
                depth += lines[j].count("{") - lines[j].count("}")
                if "{" in lines[j]:
                    started = True
                end_idx = j
                if started and depth <= 0:
                    break
            pre = "\n".join(lines[max(0, idx - 5) : idx])
            body = "\n".join(lines[idx : end_idx + 1])
            post = "\n".join(lines[end_idx + 1 : min(n, end_idx + 15)])
            has_conv_var = bool(_CONVERGED_TOKEN_RE.search(pre) or _CONVERGED_TOKEN_RE.search(body))
            has_return_pair = ("return 1;" in body and "return 0;" in post)
            if not (has_conv_var or has_return_pair):
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                "fixed-iteration dataflow sweep lacks explicit convergence "
                                "tracking (`converged` flag or fail-closed `return 0;`) (P1-11/P1-12)"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 67: pj-single-frame-observer-api
# ---------------------------------------------------------------------------
_ADHOC_FRAME_OBS_DEF_RE = re.compile(
    r"^(?:static\s+)?(?:inline\s+)?(?:int\s+)?\w*(?:can_observe_frame_slots|CanObserveFrameSlots)\s*\("
)
_RAW_READS_FRAME_ASPECT_RE = re.compile(r"\b_PyJIT_EFF_READS_FRAME_SLOTS\b")


def check_single_frame_observer_api(repo: Path, cache: FileCache) -> list[Finding]:
    """Prevent re-introducing ad-hoc frame-observer predicates or raw
    `_PyJIT_EFF_READS_FRAME_SLOTS` checks outside the single-source MJEffects API (A1/P1-10)."""
    rule = "pj-single-frame-observer-api"
    findings: list[Finding] = []
    allowed = {
        "Python/jit/method/passes/opt.c",
        "Python/jit/method/effects.h",
    }
    files = expand_globs(
        repo,
        (
            "Python/jit/method/*.c",
            "Python/jit/method/*.h",
            "Python/jit/method/lower/*.c",
            "Python/jit/method/lower/*.h",
            "Python/jit/method/runtime/*.c",
            "Python/jit/method/passes/*.c",
        ),
    )
    for rel in files:
        if rel in allowed:
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for idx, line in enumerate(lines):
            lineno = idx + 1
            if _ADHOC_FRAME_OBS_DEF_RE.search(line):
                # Skip extern/forward declarations (terminated by ';') and the
                # 1-line inline compatibility delegate in opt.h.
                sig_tail = "\n".join(lines[idx : min(len(lines), idx + 4)])
                if "{" not in sig_tail:
                    continue
                if rel == "Python/jit/method/opt.h" and "_PyMethodEffects_" in sig_tail:
                    continue
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.99,
                            message=(
                                "ad-hoc frame-observer predicate outside single-source MJEffects API "
                                "(use `mj_ins_may_observe_frame` / `mj_ins_may_read_frame_slots`)"
                            ),
                        )
                    )
            elif _RAW_READS_FRAME_ASPECT_RE.search(line):
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                "direct `_PyJIT_EFF_READS_FRAME_SLOTS` check outside MJEffects API "
                                "(use `effects.h` queries instead)"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 68: pj-slotset-no-silent-drop
# ---------------------------------------------------------------------------
_SILENT_SLOT_CAP_RE = re.compile(
    r"\bif\s*\(\s*(?:sl|slot)\s*<\s*(?:MJ_DOM_MAX_SLOTS|64)\s*\)"
)
_SLOT_MASK_OR_RE = re.compile(r"\b(?:ws|mask|kill_slots)\s*\|=\s*\(\s*(?:UINT64_C\(1\)|1ULL)\s*<<")


def check_slotset_no_silent_drop(repo: Path, cache: FileCache) -> list[Finding]:
    """Catch `if (sl < 64/MJ_DOM_MAX_SLOTS) ws |= (1ULL << sl)` without an
    else/saturating branch in dom.c and licm.c (Opus B2)."""
    rule = "pj-slotset-no-silent-drop"
    findings: list[Finding] = []
    for rel in ("Python/jit/method/passes/dom.c", "Python/jit/method/passes/licm.c"):
        if not (repo / rel).is_file():
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        n = len(lines)
        for idx, line in enumerate(lines):
            if not _SILENT_SLOT_CAP_RE.search(line):
                continue
            window = "\n".join(lines[idx : min(n, idx + 8)])
            if _SLOT_MASK_OR_RE.search(window) and "else" not in window:
                lineno = idx + 1
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.99,
                            message=(
                                "slot-write bitmask silently drops slots >= 64 (Opus B2); "
                                "use saturating `MJSlotSet` (`mj_slotset_add`)"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 69: pj-compact-unpack-drain-boundary
# ---------------------------------------------------------------------------
def check_compact_unpack_drain_boundary(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure `mj_unpack_compact_run_impl` drains pending finalizers between
    coalesced logical unpack words (P0-17)."""
    rule = "pj-compact-unpack-drain-boundary"
    findings: list[Finding] = []
    rel = "Python/jit/method/runtime/unpack.c"
    if not (repo / rel).is_file():
        return findings
    lines = cache.code_lines(rel)
    noqa = cache.noqa(rel)
    in_fn = False
    fn_start = 0
    depth = 0
    fn_lines: list[tuple[int, str]] = []
    for lineno, line in enumerate(lines, 1):
        if not in_fn:
            if re.match(r"^mj_unpack_compact_run_impl\s*\(", line):
                in_fn = True
                fn_start = lineno
                depth = 0
        if in_fn:
            fn_lines.append((lineno, line))
            depth += line.count("{") - line.count("}")
            if depth == 0 and any("{" in l for _, l in fn_lines):
                break
    if fn_lines:
        body = "\n".join(l for _, l in fn_lines)
        has_drain = (
            "_PyFinalizerQueue_Drain" in body
            and ("_PyFinalizerQueue_Pending" in body or "_PyFinalizerQueue_DrainPending" in body)
        )
        if not has_drain and not is_suppressed(noqa, fn_start, rule):
            findings.append(
                Finding(
                    path=rel,
                    line=fn_start,
                    rule=rule,
                    confidence=0.99,
                    message=(
                        "`mj_unpack_compact_run_impl` must check `_PyFinalizerQueue_Pending` "
                        "and drain finalizers between logical unpack words (P0-17)"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 70: pj-byteswarning-set-unicode
# ---------------------------------------------------------------------------
def check_byteswarning_set_unicode(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure `set_all_keys_callback_free_against_unicode` does not admit exact
    `bytes` keys unconditionally when `bytes_warning` / `Py_BytesWarningFlag` is active (P1-14)."""
    rule = "pj-byteswarning-set-unicode"
    findings: list[Finding] = []
    rel = "Objects/setobject.c"
    if not (repo / rel).is_file():
        return findings
    lines = cache.code_lines(rel)
    noqa = cache.noqa(rel)
    in_fn = False
    fn_start = 0
    depth = 0
    fn_lines: list[tuple[int, str]] = []
    for lineno, line in enumerate(lines, 1):
        if not in_fn:
            if re.match(r"^set_all_keys_callback_free_against_unicode\s*\(", line):
                in_fn = True
                fn_start = lineno
                depth = 0
        if in_fn:
            fn_lines.append((lineno, line))
            depth += line.count("{") - line.count("}")
            if depth == 0 and any("{" in l for _, l in fn_lines):
                break
    if fn_lines:
        body = "\n".join(l for _, l in fn_lines)
        if "PyBytes_CheckExact" in body:
            has_bw = ("bytes_warning" in body or "Py_BytesWarningFlag" in body)
            if not has_bw and not is_suppressed(noqa, fn_start, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=fn_start,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "`set_all_keys_callback_free_against_unicode` admits `PyBytes_CheckExact` "
                            "without checking `bytes_warning` / `Py_BytesWarningFlag` (P1-14)"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 71: pj-buffer-format-nul-guard
# ---------------------------------------------------------------------------
def check_buffer_format_nul_guard(repo: Path, cache: FileCache) -> list[Finding]:
    """Catch reading `format[1]` without first checking `format[0]` in
    `Python/jit/trace/record.c` (P0-05)."""
    rule = "pj-buffer-format-nul-guard"
    findings: list[Finding] = []
    rel = "Python/jit/trace/record.c"
    if not (repo / rel).is_file():
        return findings
    lines = cache.code_lines(rel)
    noqa = cache.noqa(rel)
    pat_fmt1 = re.compile(r"\bformat\s*\[\s*1\s*\]")
    pat_fmt0 = re.compile(r"\bformat\s*\[\s*0\s*\]")
    for lineno, line in enumerate(lines, 1):
        m1 = pat_fmt1.search(line)
        if not m1:
            continue
        if is_suppressed(noqa, lineno, rule):
            continue
        prefix_same_line = line[: m1.start()]
        prev_window = "\n".join(lines[max(0, lineno - 4) : lineno - 1])
        if pat_fmt0.search(prefix_same_line) or pat_fmt0.search(prev_window):
            continue
        findings.append(
            Finding(
                path=rel,
                line=lineno,
                rule=rule,
                confidence=0.99,
                message=(
                    "reads `format[1]` without checking `format[0] != '\\0'` first "
                    "(1-byte OOB read on empty buffer format string, P0-05)"
                ),
            )
        )
    return findings


# ---------------------------------------------------------------------------
# Check 72: pj-canonical-slot-alias
# ---------------------------------------------------------------------------
def check_canonical_slot_alias(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid local `cannot_alias_slots` raw-load alias bypasses outside
    canonical `MJEffects` (`effects.h` / `passes/opt.c`) (P1-02)."""
    rule = "pj-canonical-slot-alias"
    findings: list[Finding] = []
    exempt = {
        "Python/jit/method/effects.h",
        "Python/jit/method/passes/opt.c",
    }
    pat = re.compile(r"\b\w*cannot_alias_slots\b")
    for rel in sorted(
        p.relative_to(repo).as_posix()
        for p in (repo / "Python/jit/method").rglob("*")
        if p.is_file() and p.suffix in (".c", ".h")
    ):
        if rel in exempt:
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if pat.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "duplicate raw-load `cannot_alias_slots` classifier outside "
                            "`MJEffects` (P1-02); route through `_PyMethodEffects_InsMayReadFrameSlots`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 73: pj-complete-hot-edge-walk
# ---------------------------------------------------------------------------
def check_complete_hot_edge_walk(repo: Path, cache: FileCache) -> list[Finding]:
    """Ensure `mj_pea_hot_reaches_avoid` in `Python/jit/method/passes/pea.c`
    walks hot guard edges (or `_PyMethodOpt_BlockForEachEdge`) instead of
    terminator successors alone (P1-04)."""
    rule = "pj-complete-hot-edge-walk"
    findings: list[Finding] = []
    rel = "Python/jit/method/passes/pea.c"
    if not (repo / rel).is_file():
        return findings
    lines = cache.code_lines(rel)
    noqa = cache.noqa(rel)
    in_fn = False
    fn_start = 0
    depth = 0
    fn_lines: list[tuple[int, str]] = []
    for lineno, line in enumerate(lines, 1):
        if not in_fn:
            if re.match(r"^mj_pea_hot_reaches_avoid\s*\(", line):
                in_fn = True
                fn_start = lineno
                depth = 0
        if in_fn:
            fn_lines.append((lineno, line))
            depth += line.count("{") - line.count("}")
            if depth == 0 and any("{" in l for _, l in fn_lines):
                break
    if fn_lines:
        body = "\n".join(l for _, l in fn_lines)
        walks_guards = (
            "_PyMethodOpt_BlockForEachEdge" in body
            or "guard_targets" in body
            or "nguards" in body
            or "_PyMethodJit_GuardTarget" in body
        )
        if not walks_guards and not is_suppressed(noqa, fn_start, rule):
            findings.append(
                Finding(
                    path=rel,
                    line=fn_start,
                    rule=rule,
                    confidence=0.99,
                    message=(
                        "`mj_pea_hot_reaches_avoid` walks terminator `succ[]` only and omits "
                        "hot guard edges (P1-04); traverse `_PyMethodOpt_BlockForEachEdge` or `guard_targets[]`"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 74: pj-close-effect-no-bitpack
# ---------------------------------------------------------------------------
def check_close_effect_no_bitpack(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid bit-packing extra close flags (`& 4u`, `|= 4u`, `& 2u`, `|= 2u`)
    into `_PyJitColdClose.nodrain` anywhere in `Python/jit/`."""
    rule = "pj-close-effect-no-bitpack"
    findings: list[Finding] = []
    pat = re.compile(r"\bnodrain\s*(?:&|\|=)\s*[24]u?\b")
    jit_root = repo / "Python/jit"
    if not jit_root.is_dir():
        return findings
    for rel in sorted(
        p.relative_to(repo).as_posix()
        for p in jit_root.rglob("*")
        if p.is_file() and p.suffix in (".c", ".h")
    ):
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(lines, 1):
            if pat.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "bit-packing into `_PyJitColdClose.nodrain` is forbidden; "
                            "use explicit `nodrain`, `safe_dealloc`, and `typed_hint` fields"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 75: pj-exec-image-no-eager-free
# ---------------------------------------------------------------------------
def check_exec_image_no_eager_free(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid eagerly freeing the retired `FAST` `_PyCodeExec` / `_PyCodeIR`
    inside `_PyCode_TryUpgradeToOpt` in `Python/ir.c` (P0-01/P0-02)."""
    rule = "pj-exec-image-no-eager-free"
    findings: list[Finding] = []
    rel = "Python/ir.c"
    if not (repo / rel).is_file():
        return findings
    lines = cache.code_lines(rel)
    noqa = cache.noqa(rel)
    in_fn = False
    depth = 0
    fn_lines: list[tuple[int, str]] = []
    for lineno, line in enumerate(lines, 1):
        if not in_fn:
            if re.match(r"^_PyCode_TryUpgradeToOpt\s*\(", line):
                in_fn = True
                depth = 0
        if in_fn:
            fn_lines.append((lineno, line))
            depth += line.count("{") - line.count("}")
            if depth == 0 and any("{" in l for _, l in fn_lines):
                break
    pat_eager = re.compile(r"\b(?:_PyMem_NoScanFree\s*\(|_PyIR_Free\s*\(\s*old_ir\s*\))")
    for lineno, line in fn_lines:
        if pat_eager.search(line) and not is_suppressed(noqa, lineno, rule):
            findings.append(
                Finding(
                    path=rel,
                    line=lineno,
                    rule=rule,
                    confidence=0.99,
                    message=(
                        "`_PyCode_TryUpgradeToOpt` eagerly frees retired `FAST` execution image "
                        "(P0-01/P0-02); retire/defer freeing until all unpublished & detached frames exit"
                    ),
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 76: pj-file-contract-banner
# ---------------------------------------------------------------------------
_FILE_OVERVIEW_RE = re.compile(
    r"\A/\*(?P<body>(?:[^*]|\*(?!/))*)\*/[ \t]*\n[ \t]*\n"
)
_OVERVIEW_PLACEHOLDER_RE = re.compile(
    r"<(?:single responsibility|soundness proof|module purpose|invariant|describe\b)[^>]*>",
    re.IGNORECASE,
)
_OVERVIEW_MAX_LINE_LEN = 120
_ARCH_LAYER_RE = re.compile(r"\blayer[ \t-]+[123]\b", re.IGNORECASE)


def _file_overview_error(raw: str) -> str | None:
    match = _FILE_OVERVIEW_RE.match(raw)
    if match is None:
        return (
            "missing leading self-standing file overview block comment at "
            "offset 0 followed by a blank line (STYLE.md §1)"
        )
    body = re.sub(
        r"^[ \t]*\*[ \t]?", "", match.group("body"), flags=re.MULTILINE
    ).strip()
    if not re.search(r"[A-Za-z]{2,}", body):
        return "leading file overview block comment has no prose description"
    if _OVERVIEW_PLACEHOLDER_RE.search(body):
        return "leading file overview contains an unexpanded template placeholder"
    m_layer = _ARCH_LAYER_RE.search(body)
    if m_layer:
        return (
            f"leading file overview uses map-jargon `{m_layer.group(0)}`; "
            "replace numbered layers with concrete purpose, invariants, and boundaries"
        )
    header_lines = ("/*" + match.group("body") + "*/").splitlines()
    for idx, line in enumerate(header_lines, 1):
        if len(line) > _OVERVIEW_MAX_LINE_LEN:
            return (
                f"leading file overview line {idx} is {len(line)} chars "
                f"(>{_OVERVIEW_MAX_LINE_LEN}); wrap prose cleanly (<=100 chars recommended)"
            )
    return None


def check_file_contract_banner(repo: Path, cache: FileCache) -> list[Finding]:
    """Require a self-standing leading file overview block comment followed by
    a blank line at byte offset 0 of every handwritten PyJIT C/H file, free of
    numbered `Layer N` jargon, template placeholders, and >120-char wall lines
    (STYLE.md §1)."""
    rule = "pj-file-contract-banner"
    findings: list[Finding] = []
    for rel in cache.style_c_h():
        error = _file_overview_error(cache.raw(rel))
        if error is not None and not is_suppressed(cache.noqa(rel), 1, rule):
            findings.append(
                Finding(
                    path=rel,
                    line=1,
                    rule=rule,
                    confidence=0.98,
                    message=error,
                )
            )
    return findings


# ---------------------------------------------------------------------------
# Check 77: pj-header-guard-spelling
# ---------------------------------------------------------------------------
_OPEN_GUARD_RE = re.compile(r"^#ifndef (\w+)", re.MULTILINE)


def _expected_header_guard(rel: str) -> str:
    path = Path(rel)
    if rel.startswith("Include/internal/"):
        stem = path.stem.removeprefix("pycore_")
        return f"Py_INTERNAL_{stem.upper()}_H"
    if rel == "Python/regcfg/internal.h":
        return "Py_REGCFG_INTERNAL_H"
    name = path.relative_to("Python/jit").with_suffix("").as_posix()
    name = name.replace("backends/x86_64/", "x64/")
    name = name.replace("backends/aarch64/", "aarch64/")
    name = name.replace("/api/jit_", "/api/")
    if name in ("method/api/method", "trace/api/trace"):
        name = name.rsplit("/", 1)[0]
    return "Py_JIT_" + name.replace("/", "_").upper() + "_H"


def check_header_guard_spelling(repo: Path, cache: FileCache) -> list[Finding]:
    """Require every handwritten PyJIT header to use the canonical path-derived
    `#ifndef` / `#define` include guard spelling (STYLE.md §5)."""
    rule = "pj-header-guard-spelling"
    findings: list[Finding] = []
    for rel in cache.style_headers():
        code = cache.code(rel)
        match = _OPEN_GUARD_RE.search(code)
        expected = _expected_header_guard(rel)
        lineno = code.count("\n", 0, match.start()) + 1 if match is not None else 1
        has_define = bool(
            re.search(rf"^#define {re.escape(expected)}\s*$", code, re.MULTILINE)
        )
        if match is None or match.group(1) != expected or not has_define:
            if not is_suppressed(cache.noqa(rel), lineno, rule):
                found = match.group(1) if match is not None else "<missing>"
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            f"header include guard `{found}` does not match "
                            f"canonical `{expected}`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 78: pj-section-divider-style
# ---------------------------------------------------------------------------
_SECTION_START_RE = re.compile(r"^(?:/\*|//)\s*(?:-{3,}|={3,}|\*{3,})")
_SECTION_CANONICAL_RE = re.compile(r"/\* ---- \S(?:.*\S)? ---- \*/")


def check_section_divider_style(repo: Path, cache: FileCache) -> list[Finding]:
    """Require decorative section dividers in handwritten PyJIT C/H files to
    use the canonical `/* ---- Section title ---- */` style (STYLE.md §2)."""
    rule = "pj-section-divider-style"
    findings: list[Finding] = []
    for rel in cache.style_c_h():
        noqa = cache.noqa(rel)
        seen_lines: set[int] = set()
        for lineno, fragment in cache.comment_lines(rel):
            if lineno in seen_lines:
                continue
            text = fragment.strip()
            if _SECTION_START_RE.match(text) and not _SECTION_CANONICAL_RE.fullmatch(
                text
            ):
                seen_lines.add(lineno)
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.96,
                            message=(
                                "non-canonical decorative section divider; "
                                "use `/* ---- Section title ---- */`"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 79: pj-no-patch-ticket-comments
# ---------------------------------------------------------------------------
_PATCH_TICKET_RE = re.compile(
    r"\b(?:"
    r"P[012]-\d+"
    r"|B\d{2}(?=:)"
    r"|Opus[ \t]+B\d+"
    r"|tj95"
    r"|Iter[ \t]+\d{2,}"
    r"|Track[ \t]+\d+[A-Z]"
    r")\b"
)
_STALE_PASS_ORDINAL_RE = re.compile(
    r"(?:\(\s*pass[ \t]+[1-9]\d*\s*\)|\bpass-[3-9]\d*\b)",
    re.IGNORECASE,
)
_PORTING_MILESTONE_RE = re.compile(
    r"(?:"
    r"\bM[1-9][a-z]\b"
    r"|\bM[1-9][ \t]*\((?:iteration|calls)\)"
    r"|\(\s*M[1-9][a-z]?(?:/M[1-9][a-z]?)*\s*\)"
    r"|\b(?:until[ \t]+)?W[1-9]\d*(?=\s*\))"
    r"|\(\s*C1[0-9](?:/C1[0-9])*\s*\)"
    r"|(?:\(|,[ \t]*)A0?[1-9](?=\s*\))"
    r")"
)


def _comment_history_violation(fragment: str) -> str | None:
    m = _ARCH_LAYER_RE.search(fragment)
    if m:
        return (
            f"numbered architectural jargon `{m.group(0)}` in comment; "
            "name the concrete subsystem, IR form, or caller/callee instead"
        )
    m = _PATCH_TICKET_RE.search(fragment)
    if m:
        return (
            f"patch/audit marker `{m.group(0)}` in comment; "
            "keep the invariant and remove the ticket tag"
        )
    m = _STALE_PASS_ORDINAL_RE.search(fragment)
    if m:
        return (
            f"stale pass ordinal `{m.group(0)}` in comment; "
            "name the adjacent pass or ordering dependency instead"
        )
    m = _PORTING_MILESTONE_RE.search(fragment)
    if m:
        tok = m.group(0).strip("(), ")
        return (
            f"porting milestone `{tok}` in comment; "
            "describe the active compatibility or ownership contract instead"
        )
    return None


def check_no_patch_ticket_comments(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid numbered `Layer [123]` jargon, patch/iteration/track tickets,
    stale `(pass N)` ordinals, and porting milestones inside production
    comments (STYLE.md §6)."""
    rule = "pj-no-patch-ticket-comments"
    findings: list[Finding] = []
    for rel in cache.style_all():
        noqa = cache.noqa(rel)
        seen_lines: set[int] = set()
        for lineno, fragment in cache.comment_lines(rel):
            if lineno in seen_lines:
                continue
            msg = _comment_history_violation(fragment)
            if msg is not None:
                seen_lines.add(lineno)
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.97,
                            message=msg,
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 80: pj-no-stale-source-paths
# ---------------------------------------------------------------------------
_LEGACY_SOURCE_PATH_RE = re.compile(
    r"\b(?:"
    r"Include/internal/pycore_(?:trace|jit_\w+)\.h"
    r"|Python/(?:"
    r"(?:method|trace|jit|regcfg"
    r"|jit/backends/x86_64/(?:jit|method|trace)"
    r")_[a-zA-Z0-9_]+"
    r"|jit|regcfg"
    r")\.[ch]"
    r")\b(?!\.\w)"
)
_OBSOLETE_SOURCE_NAMES: dict[str, str] = {
    "trace_pass.c": "Python/jit/trace/passes/pass.c",
    "trace_exit.c": "Python/jit/trace/exit.c",
    "trace_vframe.c": "Python/jit/trace/passes/vframe.c",
    "pycore_jit_views.h": "Python/jit/generated/generated_jit_views.h",
}
_OBSOLETE_SOURCE_NAME_RE = re.compile(
    r"(?<![A-Za-z0-9_/.-])("
    + "|".join(re.escape(name) for name in _OBSOLETE_SOURCE_NAMES)
    + r")\b(?!\.\w)"
)


def check_no_stale_source_paths(repo: Path, cache: FileCache) -> list[Finding]:
    """Catch stale pre-reorg PyJIT source/header paths and obsolete basenames
    referenced in comments or pass templates (STYLE.md §6)."""
    rule = "pj-no-stale-source-paths"
    findings: list[Finding] = []
    missing_cache: dict[str, bool] = {}

    def _source_missing(path: str) -> bool:
        if path not in missing_cache:
            missing_cache[path] = not (repo / path).exists()
        return missing_cache[path]

    for rel in cache.style_all():
        noqa = cache.noqa(rel)
        seen_lines: set[int] = set()
        for lineno, fragment in cache.comment_lines(rel):
            if lineno in seen_lines:
                continue
            missing = [
                m.group(0)
                for m in _LEGACY_SOURCE_PATH_RE.finditer(fragment)
                if _source_missing(m.group(0))
            ]
            obsolete = [
                m.group(1)
                for m in _OBSOLETE_SOURCE_NAME_RE.finditer(fragment)
                if _source_missing(m.group(1))
            ]
            if missing or obsolete:
                seen_lines.add(lineno)
                if not is_suppressed(noqa, lineno, rule):
                    if missing and not obsolete:
                        sample = ", ".join(dict.fromkeys(missing))
                        msg = (
                            f"obsolete source path `{sample}` in comment "
                            "does not exist in checkout"
                        )
                    elif obsolete and not missing:
                        parts = [
                            f"`{name}` (now `{_OBSOLETE_SOURCE_NAMES[name]}`)"
                            for name in dict.fromkeys(obsolete)
                        ]
                        msg = (
                            "obsolete source basename "
                            + ", ".join(parts)
                            + " in comment"
                        )
                    else:
                        sample = ", ".join(dict.fromkeys(missing + obsolete))
                        msg = (
                            f"obsolete source reference `{sample}` in comment "
                            "does not exist in checkout"
                        )
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.99,
                            message=msg,
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 81: pj-no-rop-batch-headings
# ---------------------------------------------------------------------------
_ROP_BATCH_HEADING_RE = re.compile(r"^// (?:Batch )?(?:[12][A-Z]\d*|P\d+): ")


def check_no_rop_batch_headings(repo: Path, cache: FileCache) -> list[Finding]:
    """Remove legacy porting batch headings (`// 1D: `, `// Batch 1C: `,
    `// P4: `) from handwritten `.rop` files (STYLE.md §6)."""
    rule = "pj-no-rop-batch-headings"
    findings: list[Finding] = []
    for rel in cache.style_rop():
        noqa = cache.noqa(rel)
        seen_lines: set[int] = set()
        for lineno, fragment in cache.comment_lines(rel):
            if lineno in seen_lines:
                continue
            m = _ROP_BATCH_HEADING_RE.match(fragment)
            if m:
                seen_lines.add(lineno)
                if not is_suppressed(noqa, lineno, rule):
                    findings.append(
                        Finding(
                            path=rel,
                            line=lineno,
                            rule=rule,
                            confidence=0.98,
                            message=(
                                f"legacy ROP batch heading `{m.group(0).strip()}`; "
                                "replace with a semantic heading or delete if orphan"
                            ),
                        )
                    )
    return findings


# ---------------------------------------------------------------------------
# Check 82: pj-pass-support-gate-include
# ---------------------------------------------------------------------------
_SUPPORT_GATE_RE = re.compile(
    r"^#\s*if(?:def|ndef)?\b.*\b_PY_JIT_SUPPORTED\b",
    re.MULTILINE,
)
_SUPPORT_HEADER_RE = re.compile(r'^\s*#\s*include\s+[<"]pycore_jit_memory\.h[>"]')


def check_pass_support_gate_include(repo: Path, cache: FileCache) -> list[Finding]:
    """Require pass implementations that test `_PY_JIT_SUPPORTED` to explicitly
    include `pycore_jit_memory.h` before that conditional (STYLE.md §3)."""
    rule = "pj-pass-support-gate-include"
    findings: list[Finding] = []
    for rel in cache.style_passes():
        code = cache.code(rel)
        gate = _SUPPORT_GATE_RE.search(code)
        if gate is None:
            continue
        before = code.count("\n", 0, gate.start())
        included = any(
            _SUPPORT_HEADER_RE.match(raw) and stripped.lstrip().startswith("#")
            for raw, stripped in zip(
                cache.raw_lines(rel)[:before],
                cache.code_lines(rel)[:before],
            )
        )
        if not included:
            lineno = before + 1
            if not is_suppressed(cache.noqa(rel), lineno, rule):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "tests `_PY_JIT_SUPPORTED` without explicitly including "
                            "`pycore_jit_memory.h` first"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 83: pj-header-guard-terminator
# ---------------------------------------------------------------------------
def check_header_guard_terminator(repo: Path, cache: FileCache) -> list[Finding]:
    """Require every handwritten PyJIT header to end on its final line with
    `#endif /* !<OPENING_GUARD> */` (STYLE.md §5)."""
    rule = "pj-header-guard-terminator"
    findings: list[Finding] = []
    for rel in cache.style_headers():
        match = _OPEN_GUARD_RE.search(cache.code(rel))
        lines = cache.raw_lines(rel)
        expected = f"#endif /* !{match.group(1)} */" if match is not None else None
        if expected is None or not lines or lines[-1] != expected:
            lineno = max(1, len(lines))
            if not is_suppressed(cache.noqa(rel), lineno, rule):
                want = expected or "#endif /* !<GUARD> */"
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            f"final line does not match closing guard terminator "
                            f"`{want}`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 84: pj-no-raw-cfg-writes-in-passes
# ---------------------------------------------------------------------------
_RAW_CFG_WRITE_RE = re.compile(
    r"(?:->|\.)\s*(?:"
    r"succ\s*\[[^\]]+\]"
    r"|guard_targets\s*\[[^\]]+\]"
    r"|entry_block\s*\[[^\]]+\]"
    r"|no_ext_entry"
    r"|term"
    r"|nsucc"
    r")\s*=(?!=)"
)
_RAW_CFG_WRITE_ALLOW = frozenset({"Python/jit/method/passes/cfg.c"})


def check_no_raw_cfg_writes_in_passes(repo: Path, cache: FileCache) -> list[Finding]:
    """Forbid direct CFG edge, guard-target, entry, and terminator field writes
    in `Python/jit/method/passes/*.c` outside `passes/cfg.c`; all CFG mutations
    must route through `_PyMethodCfg_*` so `cfg_epoch`, target bounds, and
    `MJRegion` exit sealing stay synchronized."""
    rule = "pj-no-raw-cfg-writes-in-passes"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/passes/*.c",)):
        if rel in _RAW_CFG_WRITE_ALLOW or is_generated_file(rel, cache):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if is_suppressed(noqa, lineno, rule):
                continue
            m = _RAW_CFG_WRITE_RE.search(line)
            if m:
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            f"direct CFG field write `{m.group(0).strip()}` outside "
                            "`passes/cfg.c`; route mutations through `_PyMethodCfg_*`"
                        ),
                    )
                )
    return findings


# ---------------------------------------------------------------------------
# Check 85: pj-no-hand-switched-term-in-passes
# ---------------------------------------------------------------------------
_TERM_SWITCH_RE = re.compile(r"\bswitch\s*\([^)]*(?:->|\.)\s*term\b")
_ANY_SWITCH_RE = re.compile(r"\bswitch\s*\(")
_MJ_TERM_CASE_RE = re.compile(r"\bcase\s+MJ_TERM_[A-Z0-9_]+\s*:")
_C_FUNC_DEF_COL0_RE = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)\s*\(")
_C_FUNC_DEF_INLINE_RE = re.compile(
    r"^(?:static\s+|extern\s+|inline\s+|const\s+|struct\s+|enum\s+)*"
    r"[A-Za-z_][A-Za-z0-9_\s\*]*\b([A-Za-z_][A-Za-z0-9_]*)\s*\("
)
_TERM_SWITCH_ALLOW_FILES = frozenset(
    {
        "Python/jit/method/passes/effects.c",
        "Python/jit/method/passes/verify.c",
        "Python/jit/method/passes/cfg.c",
    }
)
_TERM_SWITCH_ALLOW_FUNCS = frozenset(
    {
        ("Python/jit/method/passes/dom.c", "mj_mark_term_uses"),
        ("Python/jit/method/passes/licm.c", "mj_licm_detect_loop_lease"),
        ("Python/jit/method/passes/pea.c", "mj_pea_cold_tgt_exits_ctx"),
    }
)


def _enclosing_c_func(code_lines: list[str], idx: int) -> str | None:
    """Return the enclosing C function name at 0-based line `idx`, if found."""
    for j in range(idx, -1, -1):
        line = code_lines[j]
        if not line or line[0].isspace() or line[0] in ("#", "{", "}"):
            continue
        m = _C_FUNC_DEF_COL0_RE.match(line)
        if m and m.group(1) not in ("if", "for", "while", "switch", "return"):
            return m.group(1)
        m2 = _C_FUNC_DEF_INLINE_RE.match(line)
        if m2 and m2.group(1) not in ("if", "for", "while", "switch", "return"):
            return m2.group(1)
    return None


def check_no_hand_switched_term_in_passes(
    repo: Path, cache: FileCache
) -> list[Finding]:
    """Forbid hand-switched `switch (b->term)` / `case MJ_TERM_*` dispatches
    in `Python/jit/method/passes/*.c` outside `effects.c`, `verify.c`, `cfg.c`,
    and the narrow structural allowlist; query `_PyMethodTermSpec[]` /
    `mj_term_effects()` / `mj_term_nsucc()` instead."""
    rule = "pj-no-hand-switched-term-in-passes"
    findings: list[Finding] = []
    for rel in expand_globs(repo, ("Python/jit/method/passes/*.c",)):
        if rel in _TERM_SWITCH_ALLOW_FILES or is_generated_file(rel, cache):
            continue
        lines = cache.code_lines(rel)
        noqa = cache.noqa(rel)
        i = 0
        while i < len(lines):
            line = lines[i]
            is_term_sw = _TERM_SWITCH_RE.search(line) is not None
            if is_term_sw or _ANY_SWITCH_RE.search(line):
                start = i
                depth = 0
                seen_brace = False
                has_mj_term_case = False
                j = i
                while j < len(lines):
                    l = lines[j]
                    if "{" in l:
                        seen_brace = True
                    depth += l.count("{") - l.count("}")
                    if _MJ_TERM_CASE_RE.search(l):
                        has_mj_term_case = True
                    j += 1
                    if seen_brace and depth <= 0:
                        break
                if is_term_sw or has_mj_term_case:
                    fn = _enclosing_c_func(lines, start)
                    if (
                        (rel, fn) not in _TERM_SWITCH_ALLOW_FUNCS
                        and not is_suppressed(noqa, start + 1, rule)
                    ):
                        findings.append(
                            Finding(
                                path=rel,
                                line=start + 1,
                                rule=rule,
                                confidence=0.98,
                                message=(
                                    "hand-switched `MJTermKind` dispatch in Method-JIT pass; "
                                    "query `_PyMethodTermSpec[]` / `mj_term_effects()` / "
                                    "`mj_term_nsucc()` instead"
                                ),
                            )
                        )
                i = j
            else:
                i += 1
    return findings


# ---------------------------------------------------------------------------
# Check 86: pj-no-monolithic-opt-or-raw-skip-ins
# ---------------------------------------------------------------------------
_MJ_CLOSE_CAN_SWITCH_RE = re.compile(r"\bmj_close_can_switch\b")
_RAW_SKIP_INS_RE = re.compile(r"\bskip_ins\b")


def check_no_monolithic_opt_or_raw_skip_ins(
    repo: Path, cache: FileCache
) -> list[Finding]:
    """Forbid reintroducing monolithic `Python/jit/method/passes/opt.c`,
    deprecated `mj_close_can_switch` in `Python/jit/method/**`, or raw
    `skip_ins` checks in `Python/jit/method/codegen.c` (which must query
    typed `MJStoreDecision` instead)."""
    rule = "pj-no-monolithic-opt-or-raw-skip-ins"
    findings: list[Finding] = []

    opt_rel = "Python/jit/method/passes/opt.c"
    if (repo / opt_rel).is_file():
        if not is_suppressed(cache.noqa(opt_rel), 1, rule):
            findings.append(
                Finding(
                    path=opt_rel,
                    line=1,
                    rule=rule,
                    confidence=1.00,
                    message=(
                        "monolithic `Python/jit/method/passes/opt.c` must not be "
                        "reintroduced; place passes in focused modules under "
                        "`Python/jit/method/passes/`"
                    ),
                )
            )

    for rel in expand_globs(
        repo, ("Python/jit/method/**/*.c", "Python/jit/method/**/*.h")
    ):
        if is_generated_file(rel, cache):
            continue
        if "mj_close_can_switch" not in cache.raw(rel):
            continue
        noqa = cache.noqa(rel)
        for lineno, line in enumerate(cache.code_lines(rel), 1):
            if _MJ_CLOSE_CAN_SWITCH_RE.search(line) and not is_suppressed(
                noqa, lineno, rule
            ):
                findings.append(
                    Finding(
                        path=rel,
                        line=lineno,
                        rule=rule,
                        confidence=1.00,
                        message=(
                            "deprecated `mj_close_can_switch` helper must not be "
                            "reintroduced; query `_PyJitClose_MayInvokeDealloc` / "
                            "`MJEffects` instead"
                        ),
                    )
                )

    cg_rel = "Python/jit/method/codegen.c"
    if (repo / cg_rel).is_file() and "skip_ins" in cache.raw(cg_rel):
        noqa = cache.noqa(cg_rel)
        for lineno, line in enumerate(cache.code_lines(cg_rel), 1):
            if _RAW_SKIP_INS_RE.search(line) and not is_suppressed(noqa, lineno, rule):
                findings.append(
                    Finding(
                        path=cg_rel,
                        line=lineno,
                        rule=rule,
                        confidence=0.99,
                        message=(
                            "raw `skip_ins` reference in `codegen.c`; query typed "
                            "`MJStoreDecision` (`mj_block_store_decision()` / "
                            "`bp->decisions[]`) instead"
                        ),
                    )
                )
    return findings


CHECK_DISPATCH = {
    "pj-raw-x64-outside-asm": check_raw_x64_outside_asm,
    "pj-consumer-policy-in-shared": check_consumer_policy_in_shared,
    "pj-target-leak": check_target_leak,
    "pj-missing-fast-path-debug-parity": check_missing_fast_path_debug_parity,
    "pj-shotgun-op-enum": check_shotgun_op_enum,
    "pj-overloaded-function": check_overloaded_function,
    "pj-rop-init-drift": check_rop_init_drift,
    "pj-include-firewall": check_include_firewall,
    "pj-facade-bloat": check_facade_bloat,
    "pj-header-linkage-and-bloat": check_header_linkage_and_bloat,
    "pj-raw-layout-magic": check_raw_layout_magic,
    "pj-raw-datastack-guard": check_raw_datastack_guard,
    "pj-cfunction-meth-value-boundary": check_cfunction_meth_value_boundary,
    "pj-mimalloc-internals-boundary": check_mimalloc_internals_boundary,
    "pj-api-header-inline-bloat": check_api_header_inline_bloat,
    "pj-declared-field-offsetof": check_declared_field_offsetof,
    "pj-method-policy-location": check_method_policy_location,
    "pj-intrinsic-emit-purity": check_intrinsic_emit_purity,
    "pj-gc-link-boundary": check_gc_link_boundary,
    "pj-no-duplicate-gc-may-be-tracked": check_no_duplicate_gc_may_be_tracked,
    "pj-cold-call-via-helper": check_cold_call_via_helper,
    "pj-entry0-sync-parity": check_entry0_sync_parity,
    "pj-freelist-gc-bits-safety": check_freelist_gc_bits_safety,
    "pj-no-string-field-classify": check_no_string_field_classify,
    "pj-raw-mem-frame-slot-cmask": check_raw_mem_frame_slot_cmask,
    "pj-no-type-name-dispatch": check_no_type_name_dispatch,
    "pj-no-raw-cvalue-rop-helper": check_no_raw_cvalue_rop_helper,
    "pj-no-adhoc-method-intrinsic": check_no_adhoc_method_intrinsic,
    "pj-freelist-uncounted-gc-registry": check_freelist_uncounted_gc_registry,
    "pj-no-direct-type-version-cache": check_no_direct_type_version_cache,
    "pj-bf-getbuffer-no-python": check_bf_getbuffer_no_python,
    "pj-no-hardcoded-nargs": check_no_hardcoded_nargs,
    "pj-no-anon-pyobject-overlay": check_no_anon_pyobject_overlay,
    "pj-freelist-uncounted-single-gateway": check_freelist_uncounted_single_gateway,
    "pj-no-raw-succ-rewire-in-passes": check_no_raw_succ_rewire_in_passes,
    "pj-no-raw-eval-activation-assign": check_no_raw_eval_activation_assign,
    "pj-no-draining-close-in-retire-lowering": check_no_draining_close_in_retire_lowering,
    "pj-no-handcoded-arm-effect-switches": check_no_handcoded_arm_effect_switches,
    "pj-tpl-slot-bounds-and-homeops-boundary": check_tpl_slot_bounds_and_homeops_boundary,
    "pj-no-extern-func-decl-in-c": check_no_extern_func_decl_in_c,
    "pj-declared-field-store-offsetof": check_declared_field_store_offsetof,
    "pj-pass-newblock-dom-invalidation": check_pass_newblock_dom_invalidation,
    "pj-pass-preserves-honesty": check_pass_preserves_honesty,
    "pj-silent-local-cap": check_silent_local_cap,
    "pj-method-use-walk-keeper-aware": check_method_use_walk_keeper_aware,
    "pj-aux-edge-single-source": check_aux_edge_single_source,
    "pj-verify-stage-enum": check_verify_stage_enum,
    "pj-asm-bind-oom-guard": check_asm_bind_oom_guard,
    "pj-liveness-idom-convergence": check_liveness_idom_convergence,
    "pj-no-zero-tls-offset-sentinel": check_no_zero_tls_offset_sentinel,
    "pj-no-group-span-confusion": check_no_group_span_confusion,
    "pj-home-access-single-source": check_home_access_single_source,
    "pj-viter-edge-boundary": check_viter_edge_boundary,
    "pj-no-numeric-viter-role": check_no_numeric_viter_role,
    "pj-indirect-call-hint-abi": check_indirect_call_hint_abi,
    "pj-target-token-parity": check_target_token_parity,
    "pj-no-x86-patchcall5-leak": check_no_x86_patchcall5_leak,
    "pj-compat-raw-setter-ownership": check_compat_raw_setter_ownership,
    "pj-policy-cache-key-collision": check_policy_cache_key_collision,
    "pj-lint-registry-parity": check_lint_registry_parity,
    "pj-hash-mix-unsigned-parity": check_hash_mix_unsigned_parity,
    "pj-set-linear-probes-macro": check_set_linear_probes_macro,
    "pj-nodrain-not-frame-stable": check_nodrain_not_frame_stable,
    "pj-osr-gate-patch-checked": check_osr_gate_patch_checked,
    "pj-set-uses-get-size": check_set_uses_get_size,
    "pj-fixed-sweep-convergence": check_fixed_sweep_convergence,
    "pj-single-frame-observer-api": check_single_frame_observer_api,
    "pj-slotset-no-silent-drop": check_slotset_no_silent_drop,
    "pj-compact-unpack-drain-boundary": check_compact_unpack_drain_boundary,
    "pj-byteswarning-set-unicode": check_byteswarning_set_unicode,
    "pj-buffer-format-nul-guard": check_buffer_format_nul_guard,
    "pj-canonical-slot-alias": check_canonical_slot_alias,
    "pj-complete-hot-edge-walk": check_complete_hot_edge_walk,
    "pj-close-effect-no-bitpack": check_close_effect_no_bitpack,
    "pj-exec-image-no-eager-free": check_exec_image_no_eager_free,
    "pj-file-contract-banner": check_file_contract_banner,
    "pj-header-guard-spelling": check_header_guard_spelling,
    "pj-section-divider-style": check_section_divider_style,
    "pj-no-patch-ticket-comments": check_no_patch_ticket_comments,
    "pj-no-stale-source-paths": check_no_stale_source_paths,
    "pj-no-rop-batch-headings": check_no_rop_batch_headings,
    "pj-pass-support-gate-include": check_pass_support_gate_include,
    "pj-header-guard-terminator": check_header_guard_terminator,
    "pj-no-raw-cfg-writes-in-passes": check_no_raw_cfg_writes_in_passes,
    "pj-no-hand-switched-term-in-passes": check_no_hand_switched_term_in_passes,
    "pj-no-monolithic-opt-or-raw-skip-ins": check_no_monolithic_opt_or_raw_skip_ins,
}


def run_checks(
    repo: Path,
    selected_rules: list[str] | None = None,
    file_filter: tuple[str, ...] | None = None,
) -> tuple[list[Finding], float]:
    t0 = time.perf_counter()
    cache = FileCache(repo, file_filter=file_filter)
    rules = selected_rules if selected_rules else list(ALL_RULES)
    findings: list[Finding] = []
    for r in rules:
        findings.extend(CHECK_DISPATCH[r](repo, cache))
    if file_filter:
        findings = [f for f in findings if _matches_file_filter(f.path, file_filter)]
    findings.sort(key=lambda f: (f.rule, f.path, f.line))
    elapsed = time.perf_counter() - t0
    return findings, elapsed


def _normalize_file_specs(repo: Path, raw_specs: list[str]) -> tuple[str, ...]:
    out: list[str] = []
    for entry in raw_specs:
        for tok in entry.split(","):
            spec = tok.strip()
            if not spec:
                continue
            p = Path(spec)
            if p.is_absolute():
                try:
                    spec = p.resolve().relative_to(repo).as_posix()
                except ValueError:
                    spec = p.as_posix()
            else:
                spec = spec.removeprefix("./")
            out.append(spec)
    return tuple(out)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Fast deterministic mechanical static lint checks for PyJIT runtime trees."
    )
    parser.add_argument(
        "--repo",
        default=DEFAULT_REPO,
        help=f"Path to runtime worktree (default: {DEFAULT_REPO})",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON output",
    )
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Exit with status 1 if any findings are reported",
    )
    parser.add_argument(
        "--rules",
        "--rule",
        dest="rules",
        action="append",
        help="Rule ID(s) to run (comma-separated or repeatable; `style` runs Rules 76-83)",
    )
    parser.add_argument(
        "--files",
        "--file",
        dest="files",
        action="append",
        help="Filter to repo-relative file path(s), directory prefix(es), or glob(s) (comma-separated or repeatable)",
    )
    args = parser.parse_args(argv)

    repo = Path(args.repo).resolve()
    if not (repo / "Python").is_dir():
        print(f"error: runtime repo does not look valid (no Python/ dir): {repo}", file=sys.stderr)
        return 2

    selected: list[str] | None = None
    if args.rules:
        expanded: list[str] = []
        for entry in args.rules:
            for tok in entry.split(","):
                name = tok.strip()
                if not name:
                    continue
                if name == "style":
                    expanded.extend(STYLE_RULES)
                else:
                    expanded.append(name)
        selected = list(dict.fromkeys(expanded))
        unknown = [r for r in selected if r not in CHECK_DISPATCH]
        if unknown:
            print(f"error: unknown rule(s): {', '.join(unknown)}", file=sys.stderr)
            return 2

    file_filter = _normalize_file_specs(repo, args.files) if args.files else None

    findings, elapsed = run_checks(repo, selected, file_filter=file_filter)
    by_rule: dict[str, int] = {r: 0 for r in (selected or ALL_RULES)}
    for f in findings:
        by_rule[f.rule] = by_rule.get(f.rule, 0) + 1

    if args.json:
        payload = {
            "repo": str(repo),
            "elapsed_ms": round(elapsed * 1000.0, 2),
            "total": len(findings),
            "by_rule": by_rule,
            "findings": [asdict(f) for f in findings],
        }
        print(json.dumps(payload, indent=2))
    else:
        for f in findings:
            print(f"{f.path}:{f.line}: {f.rule} ({f.confidence:.2f}) {f.message}")
        summary = ", ".join(f"{k}={v}" for k, v in by_rule.items())
        print(
            f"# lint_static: {len(findings)} findings in {elapsed * 1000:.1f} ms "
            f"[{summary}]",
            file=sys.stderr,
        )

    if args.strict and findings:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
