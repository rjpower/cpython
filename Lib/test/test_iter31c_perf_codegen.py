"""Behavioral & compiler-metadata tests for Iter 31C optimizations:
- Recovery-aware dead frame-store & zero-fill elimination + sunk temp copies
- P0-9 f_locals / __del__ / exception / deopt soundness
- Post-dom_opt RC elision with mixed int/float/heap locals
- Late cleanup (Guard(Const #1) folding, FloatWord->AsDouble round trips, local CSE)
- Generalized read-only 2D MemoryView LICM (branches, const rows, strides, release/resize)
- Power-of-two //, %, constant << and >> exact Python semantics & edge cases
- Native structured block/span annotations (_testinternalcapi.jit_unit_annotations)
- Real Trace-JIT machine code export (_testinternalcapi.trace_unit_bytes)
"""

import array
import gc
import json
import math
import os
import subprocess
import sys
import unittest

from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")


class TestDeadFrameStoreAndSunkCopies(unittest.TestCase):
    def test_seam_dp_sunk_copies_and_midloop_bounds_exception(self):
        """Sunk temp copies must materialize exact frame state on mid-loop IndexError."""
        def kernel(energy_mv, dp_mv, bt_mv, h, w, extra_j):
            for j in range(w):
                dp_mv[0, j] = energy_mv[0, j]
            for i in range(1, h):
                pm = i - 1
                for j in range(1, w - 1 + extra_j):
                    a = dp_mv[pm, j - 1]
                    b = dp_mv[pm, j]
                    c = dp_mv[pm, j + 1]
                    if a <= b:
                        if a <= c:
                            best = a
                            d = -1
                        else:
                            best = c
                            d = 1
                    else:
                        if b <= c:
                            best = b
                            d = 0
                        else:
                            best = c
                            d = 1
                    dp_mv[i, j] = energy_mv[i, j] + best
                    bt_mv[i, j] = d
            return dp_mv[h - 1, w // 2]

        h, w = 8, 12
        e = memoryview(array.array("d", [float((k * 5 + 1) % 13) for k in range(h * w)])).cast("B").cast("d", shape=[h, w])
        d = memoryview(array.array("d", [0.0] * (h * w))).cast("B").cast("d", shape=[h, w])
        b = memoryview(array.array("i", [0] * (h * w))).cast("B").cast("i", shape=[h, w])

        # Warm up to Tier 2.
        ref = None
        for _ in range(80):
            ref = kernel(e, d, b, h, w, 0)
        self.assertGreater(ref, 0.0)

        # Trigger bounds guard failure mid-loop on dp_mv[pm, j + 1] (j == w - 1).
        with self.assertRaises(IndexError):
            kernel(e, d, b, h, w, 1)

        # Verify subsequent normal call still computes exact same result.
        d2 = memoryview(array.array("d", [0.0] * (h * w))).cast("B").cast("d", shape=[h, w])
        b2 = memoryview(array.array("i", [0] * (h * w))).cast("B").cast("i", shape=[h, w])
        self.assertEqual(kernel(e, d2, b2, h, w, 0), ref)

    def test_midloop_type_deopt_and_body_gate_diversion(self):
        """Passing a custom mapping object after warming on 2D memoryview must deopt cleanly."""
        class GridProxy:
            def __init__(self, rows, cols):
                self.data = [[float(r * cols + c) for c in range(cols)] for r in range(rows)]
                self.writes = 0

            def __getitem__(self, key):
                r, c = key
                return self.data[r][c]

            def __setitem__(self, key, val):
                r, c = key
                self.data[r][c] = val
                self.writes += 1

        def step(src, dst, h, w):
            total = 0.0
            for i in range(1, h):
                pm = i - 1
                for j in range(1, w - 1):
                    v = src[pm, j - 1] + src[pm, j] + src[pm, j + 1]
                    dst[i, j] = v
                    total += v
            return total

        h, w = 6, 8
        s_mv = memoryview(array.array("d", [float(k) for k in range(h * w)])).cast("B").cast("d", shape=[h, w])
        d_mv = memoryview(array.array("d", [0.0] * (h * w))).cast("B").cast("d", shape=[h, w])
        expected = 0.0
        for _ in range(80):
            expected = step(s_mv, d_mv, h, w)

        s_proxy = GridProxy(h, w)
        d_proxy = GridProxy(h, w)
        got = step(s_proxy, d_proxy, h, w)
        self.assertEqual(got, expected)
        self.assertEqual(d_proxy.writes, (h - 1) * (w - 2))

    def test_flocals_at_cold_exit_and_del_finalizer_p0_9(self):
        """P0-9: f_locals observed from a called helper or __del__ finalizer must be exact."""
        observed = []

        class Watcher:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                # Inspect caller's f_locals when own.Close triggers __del__.
                f = sys._getframe(1)
                if "acc" in f.f_locals and "i" in f.f_locals:
                    observed.append((self.tag, f.f_locals["i"], f.f_locals["acc"]))

        def inspect_caller():
            f = sys._getframe(1)
            return (f.f_locals["i"], f.f_locals["acc"], f.f_locals["tmp"])

        def loop_with_close_and_cold_exit(n, trigger_del_at, trigger_call_at):
            acc = 0
            tmp = 0
            holder = 0
            snap = None
            for i in range(n):
                tmp = i * 3 + 1
                acc += tmp
                if i == trigger_del_at:
                    holder = Watcher(i)
                elif i == trigger_del_at + 1:
                    # Overwriting holder runs own.Close -> Watcher.__del__!
                    holder = 0
                if i == trigger_call_at:
                    snap = inspect_caller()
            return acc, snap

        for _ in range(60):
            acc, snap = loop_with_close_and_cold_exit(20, -10, -10)
            self.assertIsNone(snap)

        observed.clear()
        acc, snap = loop_with_close_and_cold_exit(20, 7, 12)
        gc.collect()
        self.assertEqual(snap, (12, sum(k * 3 + 1 for k in range(13)), 12 * 3 + 1))
        self.assertEqual(len(observed), 1)
        self.assertEqual(observed[0], (7, 8, sum(k * 3 + 1 for k in range(9))))

    def test_exception_handler_reads_local_after_store(self):
        """Dead-store elimination must preserve locals read in except handlers."""
        def fn(xs):
            last = -1
            acc = 0
            try:
                for x in xs:
                    last = x
                    acc += 100 // x
            except ZeroDivisionError:
                return ("div0", last, acc)
            return ("ok", last, acc)

        for _ in range(60):
            self.assertEqual(fn([1, 2, 4, 5]), ("ok", 5, 195))
        self.assertEqual(fn([1, 2, 0, 5]), ("div0", 0, 150))


class TestPostDomRcElisionAndLateCleanup(unittest.TestCase):
    def test_mixed_int_float_heap_rc_safety(self):
        """Post-dom_opt RC elision must remain exact with mixed int/float/heap locals."""
        def mixed_loop(items):
            acc_int = 0
            acc_flt = 0.0
            last_obj = None
            for idx, val in enumerate(items):
                if isinstance(val, int):
                    acc_int += val + (idx & 7)
                elif isinstance(val, float):
                    acc_flt += val * 1.25
                else:
                    last_obj = (idx, val)
            return acc_int, acc_flt, last_obj

        payload = [1, 2.5, "a", 1 << 60, -3.75, [1, 2], 7, float("nan")]
        for _ in range(80):
            ai, af, lo = mixed_loop(payload[:7])
            self.assertEqual(ai, 1 + 0 + (1 << 60) + 3 + 7 + 6)
            self.assertAlmostEqual(af, (2.5 - 3.75) * 1.25)
            self.assertEqual(lo, (5, [1, 2]))
        ai, af, lo = mixed_loop(payload)
        self.assertTrue(math.isnan(af))

    def test_floatword_asdouble_roundtrip_special_values(self):
        """Folding val.AsDouble(val.FloatWord(x)) -> x must preserve -0.0, NaN, inf."""
        def fop(a, b):
            x = a + b
            y = x * 1.0
            return y

        for _ in range(80):
            self.assertEqual(fop(1.5, 2.25), 3.75)

        neg_zero = fop(-0.0, -0.0)
        self.assertEqual(neg_zero, 0.0)
        self.assertEqual(math.copysign(1.0, neg_zero), -1.0)

        nan_val = fop(float("nan"), 1.0)
        self.assertTrue(math.isnan(nan_val))

        inf_val = fop(float("inf"), 1.0)
        self.assertTrue(math.isinf(inf_val) and inf_val > 0)

        ninf_val = fop(float("-inf"), 1.0)
        self.assertTrue(math.isinf(ninf_val) and ninf_val < 0)

    def test_repeated_bounds_normalization_and_cse(self):
        """Local CSE of FoldFromEnd and IsObject must keep negative/OOB indexing exact."""
        def sum_pairs(arr, idx):
            a = arr[idx]
            b = arr[idx]
            return a + b

        xs = [10, 20, 30, 40, 50]
        for _ in range(80):
            self.assertEqual(sum_pairs(xs, 2), 60)
            self.assertEqual(sum_pairs(xs, -1), 100)
            self.assertEqual(sum_pairs(xs, -5), 20)
        with self.assertRaises(IndexError):
            sum_pairs(xs, 5)
        with self.assertRaises(IndexError):
            sum_pairs(xs, -6)


class TestReadOnly2DMemoryViewLICM(unittest.TestCase):
    def test_readonly_bytes_2d_view_conditional_and_const_row(self):
        """Read-only 2D memoryview LICM in branches and with constant row indices."""
        def scan_ro(mv, h, w, use_alt):
            acc = 0
            for i in range(h):
                for j in range(w):
                    if use_alt:
                        acc += mv[0, j]
                    else:
                        acc += mv[i, j]
            return acc

        h, w = 8, 12
        raw = bytes((k * 13 + 7) & 0xFF for k in range(h * w))
        mv = memoryview(raw).cast("B", shape=[h, w])
        self.assertTrue(mv.readonly)

        exp_full = sum(raw)
        exp_row0 = sum(raw[:w]) * h
        for _ in range(80):
            self.assertEqual(scan_ro(mv, h, w, False), exp_full)
            self.assertEqual(scan_ro(mv, h, w, True), exp_row0)

    def test_strided_and_transposed_2d_views(self):
        """Non-contiguous / strided / sliced 2D views must produce exact values."""
        def sum2d(mv, h, w):
            s = 0.0
            for i in range(h):
                for j in range(w):
                    s += mv[i, j]
            return s

        base = memoryview(array.array("d", [float(k) for k in range(16 * 16)])).cast("B").cast("d", shape=[16, 16])
        for _ in range(80):
            self.assertEqual(sum2d(base, 16, 16), sum(float(k) for k in range(256)))

        # Slice along axis 0 (strided rows) and pass to warmed function.
        sub = base[::2]
        expected_sub = sum(float(r * 16 + c) for r in range(0, 16, 2) for c in range(16))
        self.assertEqual(sum2d(sub, 8, 16), expected_sub)

        # Different format ('i') and different shape must deopt cleanly.
        int_mv = memoryview(array.array("i", list(range(24)))).cast("B").cast("i", shape=[4, 6])
        self.assertEqual(sum2d(int_mv, 4, 6), float(sum(range(24))))

    def test_memoryview_release_midloop_and_resize_guard(self):
        """Releasing a memoryview mid-loop must raise ValueError; resizing must fail while exported."""
        def read_with_callback(mv, w, cb):
            s = 0
            for j in range(w):
                if j == 3:
                    cb()
                s += mv[0, j]
            return s

        buf = bytearray(range(32))
        mv = memoryview(buf).cast("B", shape=[2, 16])
        for _ in range(80):
            self.assertEqual(read_with_callback(mv, 16, lambda: None), sum(range(16)))

        # Exporting prevents resizing the underlying bytearray.
        with self.assertRaises(BufferError):
            buf.append(99)

        # Releasing mid-loop must be caught on the next access!
        with self.assertRaises(ValueError):
            read_with_callback(mv, 16, mv.release)

        # After release, resizing succeeds and a new smaller view raises IndexError if OOB.
        buf.append(99)
        mv2 = memoryview(buf[:16]).cast("B", shape=[2, 8])
        with self.assertRaises(IndexError):
            read_with_callback(mv2, 16, lambda: None)


class TestPowerOfTwoStrengthReduction(unittest.TestCase):
    def test_floordiv_mod_lshift_rshift_edge_cases(self):
        """Power-of-2 //, %, constant << and >> must match Python semantics on all edges."""
        def fdiv2(x): return x // 2
        def fdiv8(x): return x // 8
        def fdiv1(x): return x // 1
        def fdiv2_49(x): return x // (1 << 49)
        def fmod2(x): return x % 2
        def fmod8(x): return x % 8
        def fmod1(x): return x % 1
        def flsh0(x): return x << 0
        def flsh1(x): return x << 1
        def flsh5(x): return x << 5
        def flsh50(x): return x << 50
        def flsh60(x): return x << 60
        def frsh0(x): return x >> 0
        def frsh1(x): return x >> 1
        def frsh5(x): return x >> 5
        def frsh50(x): return x >> 50
        def frsh100(x): return x >> 100

        INT51_MAX = (1 << 50) - 1
        INT51_MIN = -(1 << 50)
        vals = [
            0, 1, -1, 2, -2, 3, -3, 4, -4, 7, -7, 8, -8, 9, -9,
            15, -15, 16, -16, 17, -17,
            (1 << 45) - 1, -(1 << 45), -(1 << 45) - 1,
            (1 << 49) - 1, 1 << 49, -(1 << 49), -(1 << 49) - 1,
            INT51_MAX - 1, INT51_MAX, INT51_MAX + 1,
            INT51_MIN + 1, INT51_MIN, INT51_MIN - 1,
            (1 << 62), -(1 << 62) - 3, (1 << 80) + 12345, -(1 << 80) - 12345,
        ]

        # Warm up on inline ints first so JIT specializes every function.
        for _ in range(80):
            for x in (0, 1, -1, 7, -7, 100, -100):
                fdiv2(x); fdiv8(x); fdiv1(x); fdiv2_49(x)
                fmod2(x); fmod8(x); fmod1(x)
                flsh0(x); flsh1(x); flsh5(x); flsh50(0); flsh60(0)
                frsh0(x); frsh1(x); frsh5(x); frsh50(x); frsh100(x)

        # Verify against dynamic/reference operations across ALL edge values.
        for x in vals:
            two = int("2")
            eight = int("8")
            one = int("1")
            p49 = 1 << int("49")
            self.assertEqual(fdiv2(x), x // two, f"{x} // 2")
            self.assertEqual(fdiv8(x), x // eight, f"{x} // 8")
            self.assertEqual(fdiv1(x), x // one, f"{x} // 1")
            self.assertEqual(fdiv2_49(x), x // p49, f"{x} // 2**49")
            self.assertEqual(fmod2(x), x % two, f"{x} % 2")
            self.assertEqual(fmod8(x), x % eight, f"{x} % 8")
            self.assertEqual(fmod1(x), x % one, f"{x} % 1")
            self.assertEqual(flsh0(x), x << int("0"), f"{x} << 0")
            self.assertEqual(flsh1(x), x << int("1"), f"{x} << 1")
            self.assertEqual(flsh5(x), x << int("5"), f"{x} << 5")
            self.assertEqual(flsh50(x), x << int("50"), f"{x} << 50")
            self.assertEqual(flsh60(x), x << int("60"), f"{x} << 60")
            self.assertEqual(frsh0(x), x >> int("0"), f"{x} >> 0")
            self.assertEqual(frsh1(x), x >> int("1"), f"{x} >> 1")
            self.assertEqual(frsh5(x), x >> int("5"), f"{x} >> 5")
            self.assertEqual(frsh50(x), x >> int("50"), f"{x} >> 50")
            self.assertEqual(frsh100(x), x >> int("100"), f"{x} >> 100")

    def test_negative_shift_raises_and_custom_dunder_deopts(self):
        def bad_lsh(x): return x << -1
        def bad_rsh(x): return x >> -1
        def custom_div(x): return x // 2

        for _ in range(40):
            with self.assertRaises(ValueError):
                bad_lsh(5)
            with self.assertRaises(ValueError):
                bad_rsh(5)
            self.assertEqual(custom_div(10), 5)

        class CustomInt:
            def __floordiv__(self, other):
                return ("custom", other)

        self.assertEqual(custom_div(CustomInt()), ("custom", 2))


class TestNativeAnnotationsAndTraceBytes(unittest.TestCase):
    def _run_child(self, code_str, extra_env=None):
        env = os.environ.copy()
        env.pop("PYTHON_JIT_ANNOTATE", None)
        if extra_env:
            env.update(extra_env)
        proc = subprocess.run(
            [sys.executable, "-c", code_str],
            env=env, capture_output=True, text=True, timeout=60,
        )
        self.assertEqual(proc.returncode, 0, f"stderr:\n{proc.stderr}\nstdout:\n{proc.stdout}")
        return proc.stdout.strip()

    def test_annotations_off_by_default(self):
        """With PYTHON_JIT_ANNOTATE unset, jit_unit_annotations must return None."""
        out = self._run_child(
            "import json, _testinternalcapi\n"
            "def f(n):\n"
            "    s = 0\n"
            "    for i in range(n): s += i >> 1\n"
            "    return s\n"
            "for _ in range(100): f(30)\n"
            "print(json.dumps(_testinternalcapi.jit_unit_annotations(f.__code__)))\n",
            extra_env={"PYTHON_JIT": "always"},
        )
        self.assertEqual(json.loads(out), None)

    def test_annotations_schema_and_semantic_notes(self):
        """With PYTHON_JIT_ANNOTATE=1, jit_unit_annotations returns full block & span metadata."""
        out = self._run_child(
            "import array, json, _testinternalcapi\n"
            "def seam(e, d, h, w):\n"
            "    for i in range(1, h):\n"
            "        pm = i - 1\n"
            "        for j in range(1, w - 1):\n"
            "            a = d[pm, j - 1]\n"
            "            b = d[pm, j]\n"
            "            d[i, j] = e[i, j] + (a if a <= b else b)\n"
            "def make_rec(k, v):\n"
            "    return {'id': k, 'val': v >> 1, 'flag': 1}\n"
            "h, w = 8, 12\n"
            "e = memoryview(array.array('d', [float(k % 7) for k in range(h*w)])).cast('B').cast('d', shape=[h, w])\n"
            "d = memoryview(array.array('d', [0.0]*(h*w))).cast('B').cast('d', shape=[h, w])\n"
            "for _ in range(500):\n"
            "    seam(e, d, h, w)\n"
            "    make_rec(7, 42)\n"
            "a1 = _testinternalcapi.jit_unit_annotations(seam.__code__)\n"
            "a2 = _testinternalcapi.jit_unit_annotations(make_rec.__code__)\n"
            "print(json.dumps({'seam': a1, 'rec': a2}))\n",
            extra_env={"PYTHON_JIT": "on", "PYTHON_JIT_ANNOTATE": "1"},
        )
        data = json.loads(out)
        seam = data["seam"]
        self.assertIsNotNone(seam)
        self.assertEqual(seam["schema_version"], 1)
        self.assertGreater(seam["hot_bytes"], 0)
        self.assertGreater(seam["hot_addr"], 0)
        self.assertIn(seam["tier"], (1, 2))
        self.assertIn("dead_stores_elided", seam["stats"])
        self.assertIn("sunk_temp_copies", seam["stats"])
        self.assertGreater(len(seam["blocks"]), 0)
        self.assertGreater(len(seam["spans"]), 0)

        valid_roles = {
            "prologue", "body", "loop_header", "loop_body",
            "loop_latch", "guard_exit", "cold_deopt", "epilogue",
        }
        valid_span_roles = {
            "frame_sync", "template_slot", "alloc_spill",
            "data_access", "abi_call", "control", "alu",
        }
        seen_roles = set()
        seen_notes = set()
        for blk in seam["blocks"]:
            for key in ("bid", "is_cold", "role", "loop_depth", "hot_off_start",
                        "hot_off_end", "off_start", "off_end", "rop_pc_start",
                        "rop_pc_end", "annotations"):
                self.assertIn(key, blk)
            self.assertIn(blk["role"], valid_roles)
            seen_roles.add(blk["role"])
            self.assertGreaterEqual(blk["off_end"], blk["off_start"])
            if not blk["is_cold"]:
                self.assertEqual(blk["hot_off_start"], blk["off_start"])
                self.assertEqual(blk["hot_off_end"], blk["off_end"])
            else:
                self.assertIsNone(blk["hot_off_start"])
            seen_notes.update(blk["annotations"])

        self.assertIn("prologue", seen_roles)
        self.assertIn("loop_header", seen_roles)
        self.assertIn("loop_body", seen_roles)
        self.assertIn("hoisted 2D memoryview bounds", seen_notes)
        self.assertIn("unboxed f64 arithmetic", seen_notes)
        self.assertIn("dead frame store elided", seen_notes)

        seen_span_roles = set()
        for sp in seam["spans"]:
            for key in ("bid", "is_cold", "off_start", "off_end", "role", "op", "slot"):
                self.assertIn(key, sp)
            self.assertIn(sp["role"], valid_span_roles)
            self.assertGreater(sp["off_end"], sp["off_start"])
            seen_span_roles.add(sp["role"])
        self.assertIn("frame_sync", seen_span_roles)
        self.assertIn("data_access", seen_span_roles)

        rec = data["rec"]
        if rec is not None:
            rec_notes = {n for blk in rec["blocks"] for n in blk["annotations"]}
            self.assertIn("const power-of-2 shift/div", rec_notes)

    def test_trace_unit_bytes_schema(self):
        """_testinternalcapi.trace_unit_bytes exports real linked Trace-JIT machine code."""
        out = self._run_child(
            "import json, _testinternalcapi\n"
            "def eval_A(i, j):\n"
            "    return 1.0 / (((i + j) * (i + j + 1) >> 1) + i + 1)\n"
            "def part_A_times_u(i, u):\n"
            "    s = 0.0\n"
            "    for j, u_j in enumerate(u):\n"
            "        s += eval_A(i, j) * u_j\n"
            "    return s\n"
            "def untraced():\n"
            "    return 1\n"
            "u = [1.0] * 130\n"
            "for i in range(160):\n"
            "    part_A_times_u(i, u)\n"
            "tb = _testinternalcapi.trace_unit_bytes(part_A_times_u.__code__)\n"
            "tb_none = _testinternalcapi.trace_unit_bytes(untraced.__code__)\n"
            "assert tb is not None, 'expected linked trace'\n"
            "assert tb_none is None\n"
            "assert isinstance(tb['code_bytes'], bytes)\n"
            "assert len(tb['code_bytes']) == tb['code_size'] > 0\n"
            "assert isinstance(tb['cold_bytes'], bytes)\n"
            "assert len(tb['cold_bytes']) == tb['cold_size']\n"
            "assert tb['base_addr'] > 0 and tb['entry_pc'] >= tb['base_addr']\n"
            "tb2 = _testinternalcapi.trace_unit_bytes(part_A_times_u.__code__, tb['word'])\n"
            "assert tb2['code_bytes'] == tb['code_bytes']\n"
            "print(json.dumps({\n"
            "    'word': tb['word'], 'anchor': tb['anchor'],\n"
            "    'code_size': tb['code_size'], 'cold_size': tb['cold_size'],\n"
            "    'nexits': len(tb['exits']), 'name': tb['name'],\n"
            "    'exit0_keys': sorted(tb['exits'][0].keys()) if tb['exits'] else [],\n"
            "}))\n",
            extra_env={"PYTHON_JIT": "on", "PYTHON_JIT_WARMUP": "512", "PYTHON_TRACE": "on"},
        )
        info = json.loads(out)
        self.assertGreater(info["code_size"], 64)
        self.assertGreater(info["nexits"], 0)
        self.assertIn("part_A_times_u", info["name"])
        for key in ("id", "word", "kind", "count", "linked", "stub_addr", "stub_off"):
            self.assertIn(key, info["exit0_keys"])


if __name__ == "__main__":
    unittest.main()
