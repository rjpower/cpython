"""Tests for Track 57B:
1. Trace-JIT enumerate(<non-list>) compilation & parity (fixing b8be64c1dfa
   unsettled case-edge refusal on bytes, tuple, str, range, dict, generator,
   large start index, counted objects, and uncounted lists).
2. Build-time rop_check.py static case-trail invariant rejecting macros with
   unrecorded or cold-bypass branches reaching non-cold cases() exits.
3. Shared IR Stage-2 analysis cores: _PyJitIR_MarkDead (Trace + Method DCE)
   and JitCseTable (Trace fold + Method late_cleanup hashed pure-op CSE).
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import textwrap
import unittest

from test.support import import_helper


REPO_ROOT = Path(__file__).resolve().parents[2]
CASES_GEN_DIR = REPO_ROOT / "Tools" / "cases_generator"


def _run_py(code, extra_env=None, x_opts=()):
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable]
    for opt in x_opts:
        cmd.extend(["-X", opt])
    cmd.extend(["-c", textwrap.dedent(code)])
    proc = subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


class TestTraceEnumerateNonListAndList(unittest.TestCase):
    """Verify enumerate() over non-list iterables and lists compiles on trace
    with zero 'not settled by the log' refusals and preserves exact behavior."""

    def test_enumerate_all_iterable_kinds_zero_refusals(self):
        script = """
        import json

        def sum_enum_bytes(data):
            total = 0
            for i, b in enumerate(data):
                total += i * 3 + b
            return total

        def sum_enum_tuple(data):
            total = 0
            for i, x in enumerate(data):
                total += i + x
            return total

        def sum_enum_str(data):
            total = 0
            for i, ch in enumerate(data):
                total += i + ord(ch)
            return total

        def sum_enum_range(n):
            total = 0
            for i, x in enumerate(range(n)):
                total += i + x
            return total

        def sum_enum_list_ints(data):
            total = 0
            for i, x in enumerate(data):
                total += i + x
            return total

        class Box:
            __slots__ = ("v",)
            def __init__(self, v):
                self.v = v

        def sum_enum_list_objs(data):
            total = 0
            for i, x in enumerate(data):
                total += i + x.v
            return total

        def sum_enum_gen(n):
            total = 0
            for i, x in enumerate(k * 2 for k in range(n)):
                total += i + x
            return total

        def sum_enum_large_start(data):
            total = 0
            for i, x in enumerate(data, start=1 << 60):
                total += (i & 0xFF) + x
            return total

        bdata = bytes(range(200))
        tdata = tuple(range(200))
        sdata = "abcdef0123456789" * 15
        ldata = list(range(200))
        odata = [Box(k) for k in range(200)]

        res = {}
        for _ in range(8):
            res["bytes"] = sum_enum_bytes(bdata)
            res["tuple"] = sum_enum_tuple(tdata)
            res["str"] = sum_enum_str(sdata)
            res["range"] = sum_enum_range(200)
            res["list_ints"] = sum_enum_list_ints(ldata)
            res["list_objs"] = sum_enum_list_objs(odata)
            res["gen"] = sum_enum_gen(200)
            res["large_start"] = sum_enum_large_start(ldata)
        print(json.dumps(res))
        """
        stdout, stderr = _run_py(
            script,
            extra_env={"PYTHON_JIT": "on", "PYTHON_TRACE": "always"},
            x_opts=("trace_dump=basic",),
        )
        self.assertNotIn("not settled by the log", stderr)
        self.assertNotIn("pytrace-trace refused", stderr)

        data = json.loads(stdout.strip())
        self.assertEqual(data["bytes"], sum(i * 3 + b for i, b in enumerate(bytes(range(200)))))
        self.assertEqual(data["tuple"], sum(i + x for i, x in enumerate(tuple(range(200)))))
        sdata = "abcdef0123456789" * 15
        self.assertEqual(data["str"], sum(i + ord(ch) for i, ch in enumerate(sdata)))
        self.assertEqual(data["range"], sum(i + x for i, x in enumerate(range(200))))
        self.assertEqual(data["list_ints"], sum(i + x for i, x in enumerate(range(200))))
        self.assertEqual(data["list_objs"], sum(i + x for i, x in enumerate(range(200))))
        self.assertEqual(data["gen"], sum(i + k * 2 for i, k in enumerate(range(200))))
        self.assertEqual(
            data["large_start"],
            sum(((i & 0xFF) + x) for i, x in enumerate(range(200), start=1 << 60)),
        )

    def test_enumerate_list_uncounted_stays_tuple_sunk(self):
        script = """
        import _testinternalcapi as t

        def sum_list(xs):
            acc = 0
            for i, x in enumerate(xs):
                acc += i + x
            return acc

        t.trace_configure(5, 0)
        xs = list(range(100))
        res = sum_list(xs)
        assert res == sum(i + x for i, x in enumerate(xs)), res
        """
        _, stderr = _run_py(
            script,
            extra_env={"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
            x_opts=("trace_dump=basic",),
        )
        self.assertNotIn("not settled by the log", stderr)
        self.assertNotIn("pytrace-trace refused", stderr)

    def test_enumerate_polymorphic_list_and_bytes_same_function(self):
        script = """
        def walk(seq):
            acc = 0
            for i, x in enumerate(seq):
                acc += i + x
            return acc

        xs = list(range(150))
        bs = bytes(range(150))
        ts = tuple(range(150))
        want = sum(i + x for i, x in enumerate(xs))
        for _ in range(10):
            assert walk(xs) == want
            assert walk(bs) == want
            assert walk(ts) == want
        """
        _, stderr = _run_py(
            script,
            extra_env={"PYTHON_JIT": "on", "PYTHON_TRACE": "always"},
            x_opts=("trace_dump=basic",),
        )
        self.assertNotIn("not settled by the log", stderr)


class TestRopCheckMacroCaseTrailInvariant(unittest.TestCase):
    """Verify rop_check.py statically rejects macros with unrecorded or
    cold-bypass branches reaching non-cold cases() exits."""

    def _check_synthetic_rop(self, snippet):
        with import_helper.DirsOnSysPath(str(CASES_GEN_DIR)):
            import rop_check
            import rop_syntax

            base_files = [rop_syntax.parse_file(p) for p in rop_check.source_files()]
            extra = rop_syntax.parse(textwrap.dedent(snippet), "<synthetic_test.rop>")
            return rop_check.load_files(base_files + [extra])

    def test_rejects_cold_branch_bypassing_trail_to_noncold_case(self):
        # Reproduces the exact b8be64c1dfa bug pattern: a cold edge reaches
        # non-cold other() while bypassing a downstream trail-recorded branch.
        prog = self._check_synthetic_rop(
            """
            macro obj.SynthBadColdBypass(%it: B)
              cases(item(%v: B), other())
              effects(reads)
              feedback()
              requires(obj.IsExact(it, enumerate))
            {
            ^entry:
              %e = obj.As %it, Enumerate : Obj<Enumerate>
              %sit = obj.LoadField %e, Enumerate.sit : Obj<Object>
              %exact_li = obj.ExactListIterObject %sit : Bool
              cf.Branch %exact_li -> ^Check, cold ^Other
            ^Check:
              %unc = val.IsUncounted %it : Bool
              cf.Branch %unc -> ^Hit, ^Other
            ^Hit:
              cf.Exit item(%it)
            ^Other:
              cf.Exit other
            }
            """
        )
        msgs = [d.message for d in prog.diagnostics if d.definition == "obj.SynthBadColdBypass"]
        self.assertTrue(
            any("case-trail invariant" in m and "cold branch" in m for m in msgs),
            f"expected cold-bypass case-trail diagnostic, got: {msgs}",
        )

    def test_rejects_unrecorded_noncold_branch_to_overlapping_cases(self):
        # A non-cold branch on an unrecorded non-fact condition reaching
        # overlapping non-cold cases must be rejected at rop_check time.
        prog = self._check_synthetic_rop(
            """
            macro obj.SynthBadUnrecorded(%l: Obj<List>)
              cases(item(%v: Size), other())
              effects(reads)
              feedback()
            {
            ^entry:
              %sz = obj.LoadField %l, List.size : Size
              %big = arith.LtU %sz, 10 : Bool
              cf.Branch %big -> ^Check, ^Other
            ^Check:
              %zero = arith.Eq %sz, 0 : Bool
              cf.Branch %zero -> ^Hit, ^Other
            ^Hit:
              cf.Exit item(%sz)
            ^Other:
              cf.Exit other
            }
            """
        )
        msgs = [d.message for d in prog.diagnostics if d.definition == "obj.SynthBadUnrecorded"]
        self.assertTrue(
            any("case-trail invariant" in m and "without a trail-recorded" in m for m in msgs),
            f"expected unrecorded non-cold branch diagnostic, got: {msgs}",
        )

    def test_real_rop_tree_has_zero_diagnostics(self):
        with import_helper.DirsOnSysPath(str(CASES_GEN_DIR)):
            import rop_check

            prog = rop_check.load(rop_check.source_files())
            self.assertEqual(prog.diagnostics, ())


class TestSharedMarkDeadAndCseTable(unittest.TestCase):
    """Verify shared _PyJitIR_MarkDead and JitCseTable parity across both tiers."""

    def test_method_late_cleanup_hashed_cse_large_block_and_commutative(self):
        # Exercise Method-JIT late_cleanup pure-op CSE across >128 pure ops in a
        # single straight-line block (triggering JitCseTable growth beyond the
        # 256-slot inline stack buffer) including commutative pairs (a+b vs b+a).
        lines = ["def big_pure_block(a, b, c):"]
        for i in range(90):
            lines.append(f"    x{i} = (a + {i}) ^ (b + {i})")
        # Repeat expressions far past the old 64-entry scan window and with
        # commuted operands to verify full-block O(1) hashed CSE parity.
        for i in range(90):
            lines.append(f"    y{i} = ({i} + b) ^ ({i} + a)")
        lines.append("    return " + " + ".join(f"(x{i} - y{i})" for i in range(90)) + " + c")
        code = "\n".join(lines) + "\nfor k in range(20):\n    assert big_pure_block(k, k + 3, 7) == 7\n"
        _run_py(code, extra_env={"PYTHON_JIT": "always", "PYTHON_TRACE": "off"})

    def test_trace_dce_and_cse_parity(self):
        script = """
        def workload(n):
            acc = 0
            for i in range(n):
                # Redundant pure computations (CSE) and dead temps (DCE)
                a = i * 3 + 1
                b = i * 3 + 1
                dead_tmp = (a ^ 0x55) + (b * 7)
                acc += a + b
            return acc

        want = sum(2 * (i * 3 + 1) for i in range(300))
        for _ in range(8):
            assert workload(300) == want
        """
        _, stderr = _run_py(
            script,
            extra_env={"PYTHON_JIT": "on", "PYTHON_TRACE": "always"},
            x_opts=("trace_dump=basic",),
        )
        self.assertNotIn("pytrace-trace refused", stderr)

    def test_both_tiers_use_shared_markdead_and_cse_table(self):
        trace_dce = (REPO_ROOT / "Python/jit/trace/passes/dce.c").read_text()
        method_pass = (REPO_ROOT / "Python/jit/method/passes/pass.c").read_text()
        trace_fold = (REPO_ROOT / "Python/jit/trace/passes/fold.c").read_text()
        method_late = (REPO_ROOT / "Python/jit/method/passes/late_cleanup.c").read_text()

        self.assertIn("_PyJitIR_MarkDead(", trace_dce)
        self.assertIn("_PyJitIR_MarkDead(", method_pass)
        self.assertIn("_PyJitCse_Find(", trace_fold)
        self.assertIn("_PyJitCse_Slot(", trace_fold)
        self.assertIn("_PyJitCse_Slot(", method_late)
        # Old duplicated CSE helpers must be gone.
        self.assertNotIn("hash_ins(", trace_fold)
        self.assertNotIn("mj_late_ins_equal(", method_late)


if __name__ == "__main__":
    unittest.main()
