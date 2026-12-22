"""Tests for canonical PYJIT_EXTERN helper linkage and Tools/pyjit/check_bolt_layout.py."""

import array
import importlib.util
import math
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOL_PATH = REPO_ROOT / "Tools" / "pyjit" / "check_bolt_layout.py"
GEN_OPS_PATH = REPO_ROOT / "Python" / "jit" / "generated" / "generated_jit_ops.c.h"


def _load_tool():
    spec = importlib.util.spec_from_file_location("check_bolt_layout", TOOL_PATH)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


class TestBoltLayoutToolSynthetic(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = _load_tool()

    def _make_sections(self, *, with_bolt=True):
        lines = [
            "Section Headers:",
            "  [Nr] Name              Type            Address          Off    Size   ES Flg Lk Inf Al",
            "  [ 0]                   NULL            0000000000000000 000000 000000 00      0   0  0",
        ]
        if with_bolt:
            lines.append(
                "  [14] .bolt.org.text    PROGBITS        00000000005ed350 1ed350 7a6b21 00  AX  0   0 16"
            )
            lines.append(
                "  [31] .text             PROGBITS        0000000001000000 c00000 4238b0 00  AX  0   0 2097152"
            )
            lines.append(
                "  [32] .text.cold        PROGBITS        00000000014238c0 10238c0 241285 00  AX  0   0 64"
            )
        else:
            lines.append(
                "  [14] .text             PROGBITS        0000000000400000 001000 500000 00  AX  0   0 16"
            )
        return self.tool.parse_readelf_sections("\n".join(lines))

    def _make_symtab(self, rows):
        lines = [
            "Symbol table '.dynsym' contains 1 entries:",
            "   Num:    Value          Size Type    Bind   Vis      Ndx Name",
            "     0: 0000000000000000     0 NOTYPE  LOCAL  DEFAULT  UND ",
            "",
            f"Symbol table '.symtab' contains {len(rows) + 1} entries:",
            "   Num:    Value          Size Type    Bind   Vis      Ndx Name",
            "     0: 0000000000000000     0 NOTYPE  LOCAL  DEFAULT  UND ",
        ]
        for i, (addr, size, bind, ndx, name) in enumerate(rows, 1):
            lines.append(
                f"{i:6d}: {addr:016x} {size:5d} FUNC    {bind:6s} DEFAULT {ndx:4s} {name}"
            )
        return "\n".join(lines)

    def test_clean_global_bolt_passes_and_ignores_org_and_cold_stubs(self):
        secs = self._make_sections(with_bolt=True)
        symtab = self._make_symtab([
            (0x01010000, 120, "GLOBAL", "31", "_PyRop_CompareTruth"),
            (0x01430000, 40, "LOCAL", "32", "_PyRop_CompareTruth.cold.0"),
            (0x00600000, 5, "LOCAL", "14", "_PyRop_CompareTruth.org.0"),
            (0x01010200, 24, "LOCAL", "31", "_PyRop_CompareTruth.part.0"),
            (0x01020000, 80, "GLOBAL", "31", "_PyRop_SetItem"),
            (0x00610000, 40, "LOCAL", "14", "_PyTraceTest_Args7"),
        ])
        syms = self.tool.parse_readelf_symtab(symtab, secs)
        externs = [
            self.tool.JitExternSpec("_PyRop_CompareTruth", ("arith.ValueCompareTruth",), False),
            self.tool.JitExternSpec("_PyRop_SetItem", ("obj.SetItem",), False),
            self.tool.JitExternSpec("_PyTraceTest_Args7", ("trace.TestArgs7",), True),
        ]
        res = self.tool.audit_binary(
            pathlib.Path("fake-bolt"), externs, sections=secs, symbols=syms
        )
        self.assertTrue(res.linkage_ok())
        self.assertTrue(res.bolt_ok(max_org_text=0))
        self.assertEqual(len(res.global_single), 2)
        self.assertEqual(res.dot_clones, [])
        self.assertEqual(res.multi_defs, [])
        self.assertEqual(res.local_prod, [])
        self.assertEqual(res.core_hot_in_org_text, [])

    def test_detects_lto_dot_clone_and_multi_def(self):
        secs = self._make_sections(with_bolt=True)
        symtab = self._make_symtab([
            (0x01051140, 104, "LOCAL", "31", "_PyRop_CompareTruth"),
            (0x00d12920, 82, "LOCAL", "14", "_PyRop_CompareTruth.9674"),
        ])
        syms = self.tool.parse_readelf_symtab(symtab, secs)
        externs = [
            self.tool.JitExternSpec("_PyRop_CompareTruth", ("arith.ValueCompareTruth",), False),
        ]
        res = self.tool.audit_binary(
            pathlib.Path("fake-bolt"), externs, sections=secs, symbols=syms
        )
        self.assertFalse(res.linkage_ok())
        self.assertFalse(res.bolt_ok())
        self.assertEqual([s for s, _ in res.dot_clones], ["_PyRop_CompareTruth"])
        self.assertEqual([s for s, _ in res.multi_defs], ["_PyRop_CompareTruth"])
        self.assertEqual([s for s, _ in res.local_prod], ["_PyRop_CompareTruth"])
        self.assertEqual([s for s, _ in res.core_hot_in_org_text], ["_PyRop_CompareTruth"])

    def test_detects_local_production_extern(self):
        secs = self._make_sections(with_bolt=False)
        symtab = self._make_symtab([
            (0x00410000, 64, "LOCAL", "14", "_PyRop_SetItem"),
        ])
        syms = self.tool.parse_readelf_symtab(symtab, secs)
        externs = [
            self.tool.JitExternSpec("_PyRop_SetItem", ("obj.SetItem",), False),
        ]
        res = self.tool.audit_binary(
            pathlib.Path("fake-release"), externs, sections=secs, symbols=syms
        )
        self.assertFalse(res.linkage_ok())
        self.assertEqual([s for s, _ in res.local_prod], ["_PyRop_SetItem"])

    def test_detects_core_hot_demoted_to_bolt_org_text(self):
        secs = self._make_sections(with_bolt=True)
        symtab = self._make_symtab([
            (0x00d0f5c0, 32, "GLOBAL", "14", "_PyRop_SetItem"),
            (0x01001000, 64, "GLOBAL", "31", "_PyRop_CompareTruth"),
        ])
        syms = self.tool.parse_readelf_symtab(symtab, secs)
        externs = [
            self.tool.JitExternSpec("_PyRop_SetItem", ("obj.SetItem",), False),
            self.tool.JitExternSpec("_PyRop_CompareTruth", ("arith.ValueCompareTruth",), False),
        ]
        res = self.tool.audit_binary(
            pathlib.Path("fake-bolt"), externs, sections=secs, symbols=syms
        )
        self.assertTrue(res.linkage_ok())
        self.assertFalse(res.bolt_ok())
        self.assertEqual([s for s, _ in res.core_hot_in_org_text], ["_PyRop_SetItem"])

    def test_detects_missing_symbol(self):
        secs = self._make_sections(with_bolt=False)
        syms = self.tool.parse_readelf_symtab(self._make_symtab([]), secs)
        externs = [
            self.tool.JitExternSpec("_PyRop_CompareTruth", ("arith.ValueCompareTruth",), False),
        ]
        res = self.tool.audit_binary(
            pathlib.Path("fake"), externs, sections=secs, symbols=syms
        )
        self.assertFalse(res.linkage_ok())
        self.assertEqual(res.missing, ["_PyRop_CompareTruth"])

    def test_detects_static_inline_header_definition(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            hdr = root / "Include" / "internal" / "pycore_fake.h"
            hdr.parent.mkdir(parents=True)
            hdr.write_text(
                "static inline int\n_PyRop_FakeHelper(int x)\n{\n    return x + 1;\n}\n",
                encoding="utf-8",
            )
            externs = [
                self.tool.JitExternSpec("_PyRop_FakeHelper", ("fake.Op",), False),
                self.tool.JitExternSpec("_PyRop_GoodHelper", ("good.Op",), False),
            ]
            hits = self.tool.find_static_inline_header_externs(root, externs)
            self.assertIn("_PyRop_FakeHelper", hits)
            self.assertNotIn("_PyRop_GoodHelper", hits)


class TestLiveExternLinkageInvariant(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tool = _load_tool()

    def test_zero_static_inline_jit_externs_in_repo_headers(self):
        self.assertTrue(GEN_OPS_PATH.is_file(), f"missing {GEN_OPS_PATH}")
        externs = self.tool.parse_jit_op_externs(GEN_OPS_PATH)
        self.assertGreaterEqual(len(externs), 300)
        hits = self.tool.find_static_inline_header_externs(REPO_ROOT, externs)
        self.assertEqual(
            hits,
            {},
            f"Found _PyJit_Ops externs defined static inline in headers: {hits}",
        )

    def test_cli_check_headers_passes(self):
        proc = subprocess.run(
            [sys.executable, str(TOOL_PATH), "--check-headers", "--repo-root", str(REPO_ROOT)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("RESULT: PASS", proc.stdout)

    @unittest.skipUnless(
        sys.platform.startswith("linux") and shutil.which("readelf") is not None,
        "ELF readelf check requires Linux with readelf",
    )
    def test_live_python_binary_has_zero_local_or_cloned_jit_externs(self):
        exe = pathlib.Path(sys.executable)
        # Verify the running binary has a .symtab (unstripped build binary)
        sym_check = subprocess.run(
            ["readelf", "-SW", str(exe)],
            capture_output=True,
            text=True,
            check=False,
        )
        if sym_check.returncode != 0 or ".symtab" not in sym_check.stdout:
            self.skipTest("Running binary is stripped or non-ELF")
        proc = subprocess.run(
            [
                sys.executable,
                str(TOOL_PATH),
                "--check-linkage",
                str(exe),
                "--generated-ops",
                str(GEN_OPS_PATH),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("local_prod=0 dot_clones=0 multi_defs=0 missing=0", proc.stdout)
        self.assertIn("RESULT: PASS", proc.stdout)


class TestPromotedHelpersRuntimeBehavior(unittest.TestCase):
    """Exercise promoted PYJIT_EXTERN helpers under both normal and observing execution."""

    def test_numeric_compare_math_slice_attr_and_buffer_helpers(self):
        class CustomNum:
            def __init__(self, v):
                self.v = v

            def __lt__(self, other):
                return self.v < other.v

            def get(self):
                return self.v

        class Container:
            def __init__(self):
                self.data = {}

            def __setitem__(self, k, v):
                self.data[k] = v

            def __getitem__(self, k):
                return self.data[k]

        nums = [CustomNum(i % 7) for i in range(64)]
        c = Container()
        arr = array.array("d", [0.0] * 64)
        lst = list(range(64))

        total = 0.0
        for i in range(64):
            if nums[i] < CustomNum(4):
                c[i] = nums[i].get()
            else:
                c[i] = 0
            s = math.sin(i * 0.1) + math.cos(i * 0.1)
            arr[i] = s
            total += arr[i] + len(lst[i : i + 3]) + c[i]
        self.assertTrue(math.isfinite(total))
        self.assertEqual(c[3], 3)
        self.assertEqual(c[5], 0)

    def test_generator_entry_and_observing_trace_mode(self):
        def inner(n):
            for i in range(n):
                yield i * 2

        def outer(n):
            yield from inner(n)

        self.assertEqual(list(outer(10)), [i * 2 for i in range(10)])

        events = []

        def tracer(frame, event, arg):
            if frame.f_code.co_name in ("inner", "outer") and event == "call":
                events.append(frame.f_code.co_name)
            return tracer

        old = sys.gettrace()
        sys.settrace(tracer)
        try:
            res = list(outer(5))
        finally:
            sys.settrace(old)
        self.assertEqual(res, [0, 2, 4, 6, 8])
        self.assertIn("outer", events)
        self.assertIn("inner", events)


if __name__ == "__main__":
    unittest.main()
