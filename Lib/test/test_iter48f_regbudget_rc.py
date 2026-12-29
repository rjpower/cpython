"""Tests for Track 48F: unified MJRegBudget callee-saved register allocator
(joint pinned-local + Py_OWNED_MASK selection), codegen-level RC / uncounted
slot / val.AsObject tag-strip efficiency, and multi-use predicate guard/branch
+ ColdCallIfFalse fusion.
"""

import ast
import copy
import gc
import math
import os
import platform
import re
import shutil
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def _run_py(src, *, jit="on", trace="off", annotate=False, perf_map=False,
            malloc_debug=False, timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    if jit == "on":
        env["PYTHON_JIT_WARMUP"] = "512"
    env["PYTHON_TRACE"] = trace
    if annotate:
        env["PYTHON_JIT_ANNOTATE"] = "1"
    else:
        env.pop("PYTHON_JIT_ANNOTATE", None)
    if perf_map:
        env["PYTHON_JIT_PERF_MAP"] = "1"
    else:
        env.pop("PYTHON_JIT_PERF_MAP", None)
    if malloc_debug:
        env["PYTHONMALLOC"] = "debug"
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    cmd = [sys.executable, "-S", "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter48FRegBudgetAndRC(unittest.TestCase):

    @unittest.skipUnless(
        platform.machine() in ("x86_64", "AMD64") and shutil.which("objdump"),
        "x86-64 objdump disassembly inspection",
    )
    def test_regbudget_preserves_owned_mask_on_call_rc_loop_and_gives_all_3_to_numeric(self):
        # Verify the unified MJRegBudget cost model directly in emitted x86-64
        # machine code:
        #   1. A call+RC loop (copy._deepcopy_tuple style) with 4+ local reads
        #      across calls and heavy heap-object RC traffic MUST retain the
        #      pinned Py_OWNED_MASK register (movabs 0xffff000000000003) and
        #      avoid RIP-relative mask tests (<= 2 pinned locals).
        #   2. A pure numeric loop with 3 hot locals and 0 RC traffic MUST get
        #      all 3 callee-saved registers pinned to locals.
        src = r"""
        import copy
        import ctypes
        import os
        import re
        import subprocess
        import tempfile
        import _testinternalcapi as t

        def call_rc_loop(items, memo, d, tag):
            out = []
            seen = 0
            for x in items:
                k = id(x)
                y = memo.get(k)
                if y is None:
                    y = (x, tag, d.get("k", tag))
                    memo[k] = y
                out.append(y)
                if d.get("flag"):
                    seen += len(y)
                else:
                    seen += 1
            return out, seen, tag

        def pure_numeric_loop(n, k):
            x = 1
            y = 2
            z = 3
            for i in range(n):
                x = (x + y + k) ^ (x >> 1)
                y = (y + z + i) ^ (y >> 1)
                z = (z + x + y) ^ (z >> 1)
            return x + y + z

        # Also exercise stdlib copy._deepcopy_tuple directly (Iter 47 regression target).
        sample_tup = ({"a": [1, 2, 3]}, [4, 5, 6], ("x", "y", [7, 8]))
        for _ in range(1200):
            cp = copy.deepcopy(sample_tup)
            assert cp == sample_tup

        items = [[i, i + 1] for i in range(25)]
        d = {"k": "v", "flag": True}
        rc_total = 0
        for _ in range(1200):
            memo = {}
            out, seen, _ = call_rc_loop(items, memo, d, "T")
            rc_total += seen + len(out)

        num_total = 0
        for _ in range(150):
            num_total += pure_numeric_loop(200, 7)

        ann_rc = t.jit_unit_annotations(call_rc_loop.__code__)
        ann_dt = t.jit_unit_annotations(copy._deepcopy_tuple.__code__)
        ann_num = t.jit_unit_annotations(pure_numeric_loop.__code__)

        perf_map = f"/tmp/perf-{os.getpid()}.map"
        by_name = {}
        with open(perf_map) as f:
            for line in f:
                parts = line.strip().split(None, 2)
                if len(parts) == 3:
                    by_name[parts[2]] = (int(parts[0], 16), int(parts[1], 16))
        try:
            os.unlink(perf_map)
        except OSError:
            pass

        def inspect_fn(substr):
            has_mask_seed = False
            rip_mask_tests = 0
            found = False
            with tempfile.NamedTemporaryFile(suffix=".bin") as tf:
                for name, (addr, size) in by_name.items():
                    if not name.startswith("py::jit:") or name.endswith(".cold"):
                        continue
                    if substr not in name:
                        continue
                    found = True
                    raw = ctypes.string_at(addr, size)
                    tf.seek(0)
                    tf.truncate()
                    tf.write(raw)
                    tf.flush()
                    out = subprocess.check_output(
                        ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
                         "-M", "intel", tf.name],
                        text=True,
                    )
                    for line in out.splitlines():
                        if re.search(r"\bmovabs\s+(r15|r14|rbx),0xffff000000000003\b", line):
                            has_mask_seed = True
                        if re.search(r"\btest\s+QWORD PTR \[rip\+", line):
                            rip_mask_tests += 1
            return found, has_mask_seed, rip_mask_tests

        rc_asm = inspect_fn("call_rc_loop")
        dt_asm = inspect_fn("_deepcopy_tuple")
        num_asm = inspect_fn("pure_numeric_loop")
        print(repr((
            rc_total,
            num_total,
            len(ann_rc["pinned_locals"]) if ann_rc else -1,
            len(ann_dt["pinned_locals"]) if ann_dt else -1,
            len(ann_num["pinned_locals"]) if ann_num else -1,
            rc_asm,
            dt_asm,
            num_asm,
        )))
        """
        # Run reference calculation in jit=off without perf-map inspection.
        ref_src = """
        def call_rc_loop(items, memo, d, tag):
            out = []
            seen = 0
            for x in items:
                k = id(x)
                y = memo.get(k)
                if y is None:
                    y = (x, tag, d.get("k", tag))
                    memo[k] = y
                out.append(y)
                if d.get("flag"):
                    seen += len(y)
                else:
                    seen += 1
            return out, seen, tag

        def pure_numeric_loop(n, k):
            x = 1
            y = 2
            z = 3
            for i in range(n):
                x = (x + y + k) ^ (x >> 1)
                y = (y + z + i) ^ (y >> 1)
                z = (z + x + y) ^ (z >> 1)
            return x + y + z

        items = [[i, i + 1] for i in range(25)]
        d = {"k": "v", "flag": True}
        rc_total = 0
        for _ in range(1200):
            memo = {}
            out, seen, _ = call_rc_loop(items, memo, d, "T")
            rc_total += seen + len(out)
        num_total = 0
        for _ in range(150):
            num_total += pure_numeric_loop(200, 7)
        print(repr((rc_total, num_total)))
        """
        p_ref = _run_py(ref_src, jit="off")
        self.assertEqual(p_ref.returncode, 0, p_ref.stderr)
        want_rc, want_num = ast.literal_eval(p_ref.stdout.strip())

        p_on = _run_py(src, jit="on", trace="off", annotate=True, perf_map=True)
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        (got_rc, got_num, n_pin_rc, n_pin_dt, n_pin_num,
         rc_asm, dt_asm, num_asm) = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual((got_rc, got_num), (want_rc, want_num))

        # Both call+RC loops must keep the pinned Py_OWNED_MASK register and
        # avoid the RIP-relative mask test explosion (only list-tracking in
        # lower.c may emit <= 2 RIP-rel tests; Iter 47 emitted 47 and 67).
        self.assertTrue(rc_asm[0], "call_rc_loop must be compiled")
        self.assertTrue(rc_asm[1], f"call_rc_loop lost pinned Py_OWNED_MASK: {rc_asm}")
        self.assertLessEqual(rc_asm[2], 2, f"call_rc_loop emitted RIP-rel mask tests: {rc_asm}")
        self.assertLessEqual(n_pin_rc, 2)

        self.assertTrue(dt_asm[0], "_deepcopy_tuple must be compiled")
        self.assertTrue(dt_asm[1], f"_deepcopy_tuple lost pinned Py_OWNED_MASK: {dt_asm}")
        self.assertLessEqual(dt_asm[2], 2, f"_deepcopy_tuple emitted RIP-rel mask tests: {dt_asm}")
        self.assertLessEqual(n_pin_dt, 2)

        # Pure numeric loop with 0 RC ops must still claim all 3 pinned locals.
        self.assertTrue(num_asm[0], "pure_numeric_loop must be compiled")
        self.assertEqual(n_pin_num, 3, f"numeric loop lost pinned local: {n_pin_num}")
        self.assertFalse(num_asm[1], "numeric loop should not waste a reg on Py_OWNED_MASK")

    def test_rc_immortal_and_mutable_objects_under_malloc_debug(self):
        # Exercises own.Dup / own.Close / always_uncounted_slots / tuple close
        # freelist / val.AsObject tag-strip elision across immortal constants
        # (None, True, False, small ints, interned strings, static types) and
        # mortal heap objects with finalizers under PYTHONMALLOC=debug.
        src = """
        import gc

        destroyed = []

        class Tracked:
            __slots__ = ("val",)
            def __init__(self, val):
                self.val = val
            def __del__(self):
                destroyed.append(self.val)

        IMMORTAL_STR = "interned_immortal_key"

        def exercise_rc(n, flag):
            none_slot = None
            bool_slot = True if flag else False
            type_slot = tuple
            str_slot = IMMORTAL_STR
            acc = 0
            for i in range(n):
                # Immortal / uncounted slots duplicated & closed repeatedly.
                a = none_slot
                b = bool_slot
                c = type_slot
                s = str_slot
                if a is None and (b is True or b is False) and c is tuple:
                    acc += len(s)
                # Fresh counted objects: tuple (freelist close), list, dict, Tracked.
                t = (i, i + 1, a, b)
                lst = [i, s, t]
                d = {"k": i, "t": t}
                obj = Tracked(i)
                acc += t[0] + len(lst) + d["k"] + obj.val
                # Rebind slots with mortal and immortal values alternately.
                tmp = obj if (i & 1) else None
                if tmp is not None:
                    acc += 1
            return acc

        total = 0
        for r in range(60):
            total += exercise_rc(40, (r & 1) == 0)
        gc.collect()
        print(repr((total, len(destroyed), sum(destroyed))))
        """
        p_off = _run_py(src, jit="off", malloc_debug=True)
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        for jit, trace in (("on", "on"), ("always", "off")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace, malloc_debug=True)
                self.assertEqual(p.returncode, 0, p.stderr)
                got = ast.literal_eval(p.stdout.strip())
                self.assertEqual(got, want)

    def test_predicate_guard_branch_and_cold_call_fusion_edge_cases(self):
        # Exercises multi-use predicate guard+branch fusion, ColdCallIfFalse
        # fusion (list append growth), signed vs unsigned integer edges, and
        # IEEE-754 float edge cases (NaN, -0.0, +0.0, +/-inf).
        src = """
        import math

        def int_bounds_and_multi_use(xs, idxs):
            out = []
            acc = 0
            n = len(xs)
            for idx in idxs:
                # FoldFromEnd + repeated bounds guards & branch on same compare,
                # plus list.append exercising ColdCallIfFalse growth path.
                v = xs[idx]
                if idx < n:
                    acc += v
                    if idx < n:
                        out.append(v + 1)
                if idx >= -n and idx < 0:
                    acc ^= (v * 3)
                if 0 <= idx <= 2:
                    acc += 7
            return acc, len(out), sum(out)

        def signed_unsigned_edges(vals):
            r = 0
            for x in vals:
                if x < 0:
                    r += 1
                if x <= 0:
                    r += 2
                if x == 0:
                    r += 4
                if x != 0:
                    r += 8
                if x > 0:
                    r += 16
                if x >= 0:
                    r += 32
                if -1 < x < 2:
                    r += 64
            return r

        def float_edges(pairs):
            bits = []
            for a, b in pairs:
                m = 0
                if a == b:
                    m |= 1
                if a != b:
                    m |= 2
                if a < b:
                    m |= 4
                if a <= b:
                    m |= 8
                if a > b:
                    m |= 16
                if a >= b:
                    m |= 32
                if a:
                    m |= 64
                if not b:
                    m |= 128
                # Guard + branch with NaN/-0.0 preserved across float compares.
                if (a == b) and (a <= b):
                    m |= 256
                if (a < b) or (a > b):
                    m |= 512
                bits.append(m)
            return bits

        xs = list(range(20))
        idxs = [0, 1, 2, 5, 19, -1, -2, -20, 3, 7] * 8
        int_vals = [
            -(1 << 63), -(1 << 49), -(1 << 31), -2, -1, 0, 1, 2,
            (1 << 31) - 1, (1 << 49) - 1, (1 << 62),
        ] * 5
        fvals = [
            float("nan"), -0.0, 0.0, -1.5, 1.5, float("-inf"), float("inf"),
        ]
        fpairs = [(a, b) for a in fvals for b in fvals]

        res1 = res2 = res3 = None
        for _ in range(150):
            res1 = int_bounds_and_multi_use(xs, idxs)
            res2 = signed_unsigned_edges(int_vals)
            res3 = float_edges(fpairs)
        print(repr((res1, res2, res3)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        for jit, trace in (("on", "on"), ("always", "off")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace)
                self.assertEqual(p.returncode, 0, p.stderr)
                got = ast.literal_eval(p.stdout.strip())
                self.assertEqual(got, want)


if __name__ == "__main__":
    unittest.main()
