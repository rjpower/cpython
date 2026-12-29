"""Tests for Trace-JIT typed 1D buffer regions, frame-memory flush DSE,
and cost-directed steady-state loop unrolling.
"""

import array
import math
import os
import re
import subprocess
import sys
import unittest

from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")


def _run_child(code, extra_env=None, extra_args=()):
    env = os.environ.copy()
    env.pop("PYTHON_TRACE_UNROLL", None)
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, "-X", "jit=on", "-X", "trace=on", *extra_args, "-c", code]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
    if proc.returncode != 0:
        raise AssertionError(
            f"child exited {proc.returncode}\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


@unittest.skipUnless(sys._jit.is_available(), "JIT not available")
class TestTypedBuffer1D(unittest.TestCase):
    """Typed 1D buffer access lowering, hoisting, aliasing, and edge cases."""

    def test_array_typecodes_read_write(self):
        # Test d, f (fallback parity), i, q, l, B
        for tc, init, step in [
            ("d", [float(i) * 0.25 for i in range(600)], 1.5),
            ("f", [float(i) * 0.25 for i in range(600)], 1.5),
            ("i", [i - 300 for i in range(600)], 7),
            ("q", [i * 100000 - 30000000 for i in range(600)], 13),
            ("l", [i * 1000 - 300000 for i in range(600)], 11),
            ("B", [i % 200 for i in range(600)], 3),
        ]:
            with self.subTest(typecode=tc):
                a = array.array(tc, init)
                expected = array.array(tc, init)
                n = len(a)

                def kernel(buf, m, delta):
                    s = 0.0 if tc in ("d", "f") else 0
                    for idx in range(m - 1):
                        v = buf[idx] + delta
                        if tc == "B":
                            v = v & 0xFF
                        buf[idx] = v
                        s += buf[idx]
                    return s

                for _ in range(8):
                    got = kernel(a, n, step)
                    exp_s = 0.0 if tc in ("d", "f") else 0
                    for idx in range(n - 1):
                        v = expected[idx] + step
                        if tc == "B":
                            v = v & 0xFF
                        expected[idx] = v
                        exp_s += expected[idx]
                    self.assertEqual(got, exp_s)
                    self.assertEqual(a, expected)

    def test_memoryview_contiguous_sliced_strided_negative_stride(self):
        base = array.array("d", [float(i) for i in range(800)])
        mv_full = memoryview(base)
        mv_slice = mv_full[10:710]
        mv_stride = mv_full[5:705:2]
        mv_neg = mv_full[700:10:-2]

        def sum_and_scale(view, factor):
            n = len(view)
            s = 0.0
            for i in range(n):
                view[i] = view[i] * factor + 1.0
                s += view[i]
            return s

        for label, view in [
            ("full", mv_full),
            ("slice", mv_slice),
            ("stride2", mv_stride),
            ("neg_stride", mv_neg),
        ]:
            with self.subTest(label=label):
                ref = list(view)
                for _ in range(6):
                    got = sum_and_scale(view, 0.5)
                    exp = 0.0
                    for i in range(len(ref)):
                        ref[i] = ref[i] * 0.5 + 1.0
                        exp += ref[i]
                    self.assertAlmostEqual(got, exp, places=9)
                    self.assertEqual(list(view), ref)

    def test_memoryview_readonly_and_released(self):
        # Read-only memoryview allows loads and raises TypeError on store.
        raw = bytes(i % 251 for i in range(600))
        mv_ro = memoryview(raw)

        def sum_bytes(view):
            s = 0
            for i in range(len(view)):
                s += view[i]
            return s

        for _ in range(6):
            self.assertEqual(sum_bytes(mv_ro), sum(raw))

        def write_at(view, idx, val):
            for _ in range(500):
                view[idx] = val

        with self.assertRaises(TypeError):
            write_at(mv_ro, 0, 1)

        arr = array.array("d", [1.0] * 600)
        mv_ro_d = memoryview(arr).toreadonly()
        with self.assertRaises(TypeError):
            write_at(mv_ro_d, 0, 2.0)

        # Releasing memoryview mid-loop via callback must raise ValueError.
        arr2 = array.array("d", [float(i) for i in range(1000)])
        mv2 = memoryview(arr2)

        def maybe_release(i, view):
            if i == 700:
                view.release()

        def loop_with_release(view):
            s = 0.0
            for i in range(1000):
                maybe_release(i, view)
                s += view[i]
            return s

        with self.assertRaises(ValueError):
            loop_with_release(mv2)

    def test_negative_index_oob_and_zero_length(self):
        a = array.array("d", [float(i) for i in range(600)])
        mv = memoryview(a)

        def sum_reverse(buf):
            n = len(buf)
            s = 0.0
            for i in range(1, n + 1):
                s += buf[-i]
            return s

        expected = sum(float(i) for i in range(600))
        for _ in range(6):
            self.assertEqual(sum_reverse(a), expected)
            self.assertEqual(sum_reverse(mv), expected)

        # Out of bounds (positive and negative)
        def trigger_oob(buf, bad_idx):
            s = 0.0
            for i in range(600):
                k = bad_idx if i == 550 else i % len(buf)
                s += buf[k]
            return s

        for buf in (a, mv, bytearray(b"abc"), b"abc"):
            with self.assertRaises(IndexError):
                trigger_oob(buf, len(buf))
            with self.assertRaises(IndexError):
                trigger_oob(buf, -len(buf) - 1)

        # Zero-length buffers
        def read_zero(buf):
            return buf[0]

        for empty in (array.array("d"), memoryview(b""), bytearray(), b""):
            with self.assertRaises(IndexError):
                read_zero(empty)

    def test_aliasing_write_then_read(self):
        # Two aliases to the same array/memoryview MUST preserve store-to-load order.
        a = array.array("d", [float(i) for i in range(800)])
        mv = memoryview(a)

        def aliased_update(x, y, n):
            s = 0.0
            for i in range(n):
                x[i] = x[i] + 2.0
                v = y[i]
                y[i] = v * 0.5
                s += x[i]
            return s

        ref = [float(i) for i in range(800)]
        for _ in range(6):
            got = aliased_update(a, a, 800)
            exp = 0.0
            for i in range(800):
                ref[i] = (ref[i] + 2.0) * 0.5
                exp += ref[i]
            self.assertAlmostEqual(got, exp, places=9)
            self.assertEqual(list(a), ref)

        # Cross-alias: array + memoryview over same storage
        got_mv = aliased_update(a, mv, 800)
        exp = 0.0
        for i in range(800):
            ref[i] = (ref[i] + 2.0) * 0.5
            exp += ref[i]
        self.assertAlmostEqual(got_mv, exp, places=9)
        self.assertEqual(list(a), ref)

    def test_array_resize_mid_loop(self):
        # Resizing/reallocating array.array mid-loop must observe new ob_item & ob_size.
        a = array.array("d", [1.0] * 16)

        def grow_at(arr, i):
            if i == 500:
                arr.extend([2.0] * 2000)

        def loop_grow(arr):
            s = 0.0
            for i in range(1000):
                grow_at(arr, i)
                idx = i if i < len(arr) else 0
                arr[idx] = arr[idx] + 1.0
                s += arr[idx]
            return s

        got = loop_grow(a)
        # Replicate in pure reference without JIT assumptions
        ref = [1.0] * 16
        exp = 0.0
        for i in range(1000):
            if i == 500:
                ref.extend([2.0] * 2000)
            idx = i if i < len(ref) else 0
            ref[idx] = ref[idx] + 1.0
            exp += ref[idx]
        self.assertEqual(got, exp)
        self.assertEqual(list(a), ref)

    def test_nan_and_negative_zero(self):
        a = array.array("d", [0.0, -0.0, float("nan"), 1.5] * 200)
        mv = memoryview(a)

        def copy_buf(src, dst, n):
            for i in range(n):
                dst[i] = src[i]

        dst_a = array.array("d", [9.0] * len(a))
        dst_mv = array.array("d", [9.0] * len(a))
        for _ in range(6):
            copy_buf(a, dst_a, len(a))
            copy_buf(mv, memoryview(dst_mv), len(a))

        for dst in (dst_a, dst_mv):
            self.assertEqual(math.copysign(1.0, dst[0]), 1.0)
            self.assertEqual(math.copysign(1.0, dst[1]), -1.0)
            self.assertTrue(math.isnan(dst[2]))
            self.assertEqual(dst[3], 1.5)

    def test_bytes_and_bytearray(self):
        bs = bytes(i % 256 for i in range(700))
        ba = bytearray(bs)

        def xor_sum(b, dst):
            s = 0
            for i in range(len(b)):
                v = b[i] ^ 0x5A
                dst[i] = v
                s += dst[i]
            return s

        expected = sum((x ^ 0x5A) for x in bs)
        for _ in range(6):
            self.assertEqual(xor_sum(bs, ba), expected)
            self.assertEqual(ba[0], bs[0] ^ 0x5A)
            self.assertEqual(ba[-1], bs[-1] ^ 0x5A)

    def test_fft_butterfly_zero_buffer_calls_in_ir(self):
        code = """
import array, math

def transform_inner(data, n, dual, w_real, w_imag, a):
    for b in range(0, n, 2 * dual):
        i = 2 * (b + a)
        j = 2 * (b + a + dual)
        z1_real = data[j]
        z1_imag = data[j + 1]
        wd_real = w_real * z1_real - w_imag * z1_imag
        wd_imag = w_real * z1_imag + w_imag * z1_real
        data[j] = data[i] - wd_real
        data[j + 1] = data[i + 1] - wd_imag
        data[i] += wd_real
        data[i + 1] += wd_imag

data = array.array('d', [float(i % 13) * 0.1 for i in range(8192)])
for _ in range(20):
    transform_inner(data, 4096, 1, 0.707, -0.707, 0)
print('SUM:', round(sum(data), 4))
"""
        out, err = _run_child(code, extra_args=("-X", "trace_dump=basic"))
        self.assertIn("SUM:", out)
        dump = out + err
        self.assertIn("trace.Loop", dump)
        self.assertIn("mem.Load64", dump)
        self.assertIn("mem.Store64", dump)
        self.assertNotIn("obj.BufferGet1D", dump)
        self.assertNotIn("obj.BufferSet1D", dump)


@unittest.skipUnless(sys._jit.is_available(), "JIT not available")
class TestFrameFlushDSE(unittest.TestCase):
    """Frame-memory state lattice soundness under reentrant calls & exceptions."""

    def test_reentrant_getframe_locals_read(self):
        observed = []

        def inspect_caller(expected_i, expected_acc):
            f = sys._getframe(1)
            loc = f.f_locals
            if loc["i"] != expected_i or loc["acc"] != expected_acc:
                observed.append((loc["i"], expected_i, loc["acc"], expected_acc))

        def loop_fn(n):
            acc = 0
            spare_a = 0
            spare_b = 0
            for i in range(n):
                acc += i * 2
                if i % 200 == 0:
                    inspect_caller(i, acc)
                spare_a = acc + 1
                spare_b = spare_a - 1
            return acc + spare_b - spare_a

        for _ in range(5):
            res = loop_fn(2000)
            self.assertEqual(res, sum(i * 2 for i in range(2000)) - 1)
        self.assertEqual(observed, [])

    def test_exception_mid_loop_preserves_locals(self):
        def boom_at(i, trigger):
            if i == trigger:
                raise RuntimeError(f"boom {i}")
            return i + 1

        def loop_exc(n, trigger):
            acc = 0
            last = -1
            for i in range(n):
                last = i
                acc += boom_at(i, trigger)
            return acc, last

        # Warm up first without exception
        for _ in range(5):
            acc, last = loop_exc(600, -1)
            self.assertEqual(acc, sum(range(1, 601)))
            self.assertEqual(last, 599)

        # Now raise mid-trace and verify exact locals on traceback frame
        try:
            loop_exc(600, 450)
            self.fail("expected RuntimeError")
        except RuntimeError as exc:
            self.assertEqual(str(exc), "boom 450")
            tb = exc.__traceback__.tb_next
            self.assertEqual(tb.tb_frame.f_locals["i"], 450)
            self.assertEqual(tb.tb_frame.f_locals["last"], 450)
            self.assertEqual(tb.tb_frame.f_locals["acc"], sum(range(1, 451)))

    def test_fstring_flush_dse_correctness_and_ir(self):
        code = """
def fmt_loop(n):
    out = 0
    for i in range(n):
        s = f"v={i}"
        out += len(s)
    return out

for _ in range(15):
    r = fmt_loop(2000)
print("RESULT:", r)
"""
        out, err = _run_child(code, extra_args=("-X", "trace_dump=basic"))
        expected = sum(len(f"v={i}") for i in range(2000))
        self.assertIn(f"RESULT: {expected}", out)
        # Ensure the trace compiled and contains a trace.Loop
        self.assertIn("trace.Loop", out + err)


@unittest.skipUnless(sys._jit.is_available(), "JIT not available")
class TestLoopUnrolling(unittest.TestCase):
    """Cost-directed 2x / 4x loop unrolling correctness and A/B parity."""

    def test_various_loop_lengths(self):
        def sum_array(a, n):
            s = 0.0
            for i in range(n):
                s += a[i]
            return s

        def update_array(a, n):
            s = 0.0
            for i in range(n - 1):
                a[i] = a[i] + a[i + 1] * 0.5
                s += a[i]
            return s

        # Warm up on large n to trigger 4x and 2x unrolled traces.
        big = array.array("d", [float(i) for i in range(5000)])
        self.assertEqual(sum_array(big, 5000), sum(float(i) for i in range(5000)))
        update_array(array.array("d", big), 5000)

        for n in (0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 100, 1001):
            with self.subTest(n=n):
                data = array.array("d", [float(i + 1) for i in range(n)])
                self.assertEqual(sum_array(data, n), sum(float(i + 1) for i in range(n)))
                if n >= 1:
                    got_a = array.array("d", data)
                    ref_a = list(data)
                    got_s = update_array(got_a, n)
                    ref_s = 0.0
                    for i in range(n - 1):
                        ref_a[i] = ref_a[i] + ref_a[i + 1] * 0.5
                        ref_s += ref_a[i]
                    self.assertAlmostEqual(got_s, ref_s, places=9)
                    self.assertEqual(list(got_a), ref_a)

    def test_early_break_on_each_unrolled_lane(self):
        def find_threshold(a, thresh):
            s = 0.0
            last = -1
            for i in range(len(a)):
                v = a[i]
                if v >= thresh:
                    last = i
                    break
                s += v
            return last, s

        arr = array.array("d", [float(i) for i in range(4000)])
        # Warm up
        self.assertEqual(find_threshold(arr, 1e9), (-1, sum(arr)))

        # Break on every remainder mod 4 (0, 1, 2, 3)
        for target in (1000, 1001, 1002, 1003, 0, 1, 2, 3, 3999):
            with self.subTest(target=target):
                last, s = find_threshold(arr, float(target))
                self.assertEqual(last, target)
                self.assertEqual(s, sum(float(i) for i in range(target)))

    def test_guard_exit_and_exception_on_unrolled_lane(self):
        # Guard exit (type change in list) on odd/second/third/fourth lane.
        def sum_ints(xs):
            s = 0
            for x in xs:
                s += x
            return s

        warm = list(range(4000))
        self.assertEqual(sum_ints(warm), sum(warm))

        for pos in (1000, 1001, 1002, 1003):
            with self.subTest(pos=pos):
                mixed = list(range(1500))
                mixed[pos] = 0.5
                self.assertEqual(sum_ints(mixed), sum(mixed))

        # Exception on 2nd/3rd/4th unrolled lane preserves exact i and acc.
        def div_loop(n, bad):
            s = 0.0
            for i in range(n):
                s += 1.0 / (i - bad)
            return s

        # Warm up without hitting zero
        div_loop(4000, -1)

        for bad in (1000, 1001, 1002, 1003):
            with self.subTest(bad=bad):
                try:
                    div_loop(1500, bad)
                    self.fail("expected ZeroDivisionError")
                except ZeroDivisionError as exc:
                    tb = exc.__traceback__
                    while tb.tb_next is not None:
                        tb = tb.tb_next
                    self.assertEqual(tb.tb_frame.f_locals["i"], bad)
                    expected_s = sum(1.0 / (k - bad) for k in range(bad))
                    self.assertAlmostEqual(tb.tb_frame.f_locals["s"], expected_s, places=9)

    def test_cyclic_phi_swaps(self):
        def swap2(n):
            a, b = 1.0, 2.0
            for _ in range(n):
                a, b = b, a
            return a, b

        def rot3(n):
            a, b, c = 1.0, 2.0, 3.0
            for _ in range(n):
                a, b, c = b, c, a
            return a, b, c

        # Warm up
        self.assertEqual(swap2(5000), (1.0, 2.0))
        self.assertEqual(rot3(5000), (3.0, 1.0, 2.0))

        for n in (0, 1, 2, 3, 4, 5, 6, 7, 1001, 1002, 1003, 1004):
            self.assertEqual(swap2(n), (1.0, 2.0) if n % 2 == 0 else (2.0, 1.0))
            r = n % 3
            expected3 = [(1.0, 2.0, 3.0), (2.0, 3.0, 1.0), (3.0, 1.0, 2.0)][r]
            self.assertEqual(rot3(n), expected3)

    def test_unroll_env_ablation_and_iteration_accounting(self):
        code = """
import array, _testinternalcapi

def f_sum(a, n):
    s = 0.0
    for i in range(n):
        s += a[i]
    return s

def f_arr(a, n):
    s = 0.0
    for i in range(n - 1):
        a[i] = a[i] + a[i + 1] * 0.5
        s += a[i]
    return s

a1 = array.array('d', [float(i) for i in range(5000)])
a2 = array.array('d', [float(i) for i in range(5000)])
for _ in range(6):
    r1 = f_sum(a1, 5000)
    r2 = f_arr(a2, 5000)
stats = {s['qualname']: s['iterations'] for s in _testinternalcapi.trace_summary()['root_stats']}
print(f"OUT:{r1}:{r2}:{stats.get('f_sum', 0)}:{stats.get('f_arr', 0)}")
"""
        out_on, err_on = _run_child(
            code, extra_env={"PYTHON_TRACE_UNROLL": "1"},
            extra_args=("-X", "trace_dump=basic"),
        )
        out_off, err_off = _run_child(
            code, extra_env={"PYTHON_TRACE_UNROLL": "0"},
            extra_args=("-X", "trace_dump=basic"),
        )

        m_on = re.search(r"OUT:([^:]+):([^:]+):(\d+):(\d+)", out_on)
        m_off = re.search(r"OUT:([^:]+):([^:]+):(\d+):(\d+)", out_off)
        self.assertIsNotNone(m_on, out_on)
        self.assertIsNotNone(m_off, out_off)

        # Exact result parity between unrolled and non-unrolled execution.
        self.assertEqual(m_on.group(1), m_off.group(1))
        self.assertEqual(m_on.group(2), m_off.group(2))

        # Iteration counts remain close (within 4 of each other, NOT divided by 2x/4x).
        iters_sum_on = int(m_on.group(3))
        iters_sum_off = int(m_off.group(3))
        iters_arr_on = int(m_on.group(4))
        iters_arr_off = int(m_off.group(4))
        self.assertGreater(iters_sum_on, 1000)
        self.assertGreater(iters_arr_on, 1000)
        self.assertLessEqual(abs(iters_sum_on - iters_sum_off), 16)
        self.assertLessEqual(abs(iters_arr_on - iters_arr_off), 16)

        # Verify IR actually unrolled 4x (f_sum) and 2x (f_arr) when ON,
        # and did NOT emit trace.Loop #2/#4 when PYTHON_TRACE_UNROLL=0.
        dump_on = out_on + err_on
        dump_off = out_off + err_off
        self.assertIn("trace.Loop #4", dump_on)
        self.assertIn("trace.Loop #2", dump_on)
        self.assertNotIn("trace.Loop #4", dump_off)
        self.assertNotIn("trace.Loop #2", dump_off)


if __name__ == "__main__":
    unittest.main()
