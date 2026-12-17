"""Behavioral tests for Track 32C:
- Exact bytes & ASCII str traced ForIter.Indexed symmetry
- Guarded 1D memoryview scalar access in Trace-JIT
- Value-native functools._lru_cache_wrapper vectorcall
- Method-JIT PEA through generic CASES ValueCompareTruth and loop headers
"""

import array
import functools
import gc
import math
import signal
import sys
import unittest
import weakref


class MyBytes(bytes):
    pass


class CustomIterBytes(bytes):
    def __iter__(self):
        for b in super().__iter__():
            yield b + 1000


class MyStr(str):
    pass


class CustomIterStr(str):
    def __iter__(self):
        for ch in super().__iter__():
            yield ch.upper()


class Vec3:
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z


class Vec3WithDel:
    destroyed = 0

    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def __del__(self):
        type(self).destroyed += 1


class TestBytesAndAsciiStrTraceIter(unittest.TestCase):
    def test_bytes_exact_lengths_and_values(self):
        def sum_bytes(data):
            total = 0
            for b in data:
                total += b
            return total

        long_b = bytes(i & 255 for i in range(4096))
        expected_long = sum(i & 255 for i in range(4096))
        for _ in range(40):
            self.assertEqual(sum_bytes(long_b), expected_long)
        self.assertEqual(sum_bytes(b""), 0)
        self.assertEqual(sum_bytes(b"\x00"), 0)
        self.assertEqual(sum_bytes(b"\xff"), 255)
        self.assertEqual(sum_bytes(b"abc"), 97 + 98 + 99)

    def test_bytes_subclasses_and_polymorphic_exit(self):
        def collect_sum(seq):
            total = 0
            for x in seq:
                total += x
            return total

        exact = bytes(range(200)) * 5
        expected = sum(range(200)) * 5
        for _ in range(40):
            self.assertEqual(collect_sum(exact), expected)

        # Subclass without custom __iter__ must still guard-exit cleanly.
        self.assertEqual(collect_sum(MyBytes(b"\x01\x02\x03")), 6)
        # Subclass WITH custom __iter__ must honor overridden __iter__.
        self.assertEqual(collect_sum(CustomIterBytes(b"\x01\x02\x03")), 3006)
        # Non-bytes sequence after trace specialization.
        self.assertEqual(collect_sum(bytearray(b"\x04\x05\x06")), 15)
        self.assertEqual(collect_sum([10, 20, 30]), 60)

    def test_bytes_mid_loop_exception_and_break(self):
        def scan_bytes(data, stop_at, fail_at):
            total = 0
            seen = []
            for idx, b in enumerate(data):
                if idx == fail_at:
                    raise ValueError(f"boom:{idx}:{b}")
                if idx == stop_at:
                    break
                total += b
                if idx < 4:
                    seen.append(b)
            return total, seen

        buf = bytes(i & 255 for i in range(2000))
        for _ in range(30):
            tot, seen = scan_bytes(buf, -1, -1)
            self.assertEqual(seen, [0, 1, 2, 3])
            self.assertEqual(tot, sum(buf))

        tot, seen = scan_bytes(buf, 5, -1)
        self.assertEqual(tot, 0 + 1 + 2 + 3 + 4)
        self.assertEqual(seen, [0, 1, 2, 3])

        with self.assertRaisesRegex(ValueError, "boom:17:17"):
            scan_bytes(buf, -1, 17)

    def test_ascii_str_exact_vs_non_ascii_and_subclasses(self):
        def count_matches(s, target):
            n = 0
            for ch in s:
                if ch == target:
                    n += 1
            return n

        ascii_long = ("abcdefg0123456789" * 200)
        for _ in range(40):
            self.assertEqual(count_matches(ascii_long, "a"), 200)
        self.assertEqual(count_matches("", "a"), 0)
        self.assertEqual(count_matches("a", "a"), 1)
        self.assertEqual(count_matches("b", "a"), 0)

        # Latin-1 (1-byte non-ASCII), UCS-2 (2-byte), and UCS-4 (4-byte)
        latin1 = "caf\xe9" * 200
        ucs2 = "\u03b1\u03b2\u03b3a" * 200
        ucs4 = "\U0001f600a\U0001f601" * 200
        self.assertEqual(count_matches(latin1, "\xe9"), 200)
        self.assertEqual(count_matches(latin1, "a"), 200)
        self.assertEqual(count_matches(ucs2, "\u03b2"), 200)
        self.assertEqual(count_matches(ucs2, "a"), 200)
        self.assertEqual(count_matches(ucs4, "\U0001f600"), 200)
        self.assertEqual(count_matches(ucs4, "a"), 200)

        # str subclasses (plain and custom __iter__)
        self.assertEqual(count_matches(MyStr("ababa"), "a"), 3)
        self.assertEqual(count_matches(CustomIterStr("ababa"), "A"), 3)
        self.assertEqual(count_matches(CustomIterStr("ababa"), "a"), 0)

    def test_ascii_str_mid_loop_exception_and_mutation(self):
        def gather_ords(s, fail_ch):
            out = []
            for ch in s:
                if ch == fail_ch:
                    raise RuntimeError("hit")
                out.append(ord(ch))
            return out

        src = "abcdefghij" * 200
        for _ in range(30):
            res = gather_ords(src, "!")
            self.assertEqual(len(res), 2000)
            self.assertEqual(res[0], ord("a"))
            self.assertEqual(res[-1], ord("j"))

        with self.assertRaisesRegex(RuntimeError, "hit"):
            gather_ords(src, "e")


class TestMemoryview1DTraceAccess(unittest.TestCase):
    def test_formats_read_and_write(self):
        def sum_1d(mv):
            total = 0
            n = len(mv)
            for i in range(n):
                total += mv[i]
            return total

        def scale_write_1d(mv, delta):
            n = len(mv)
            for i in range(n):
                mv[i] = mv[i] + delta

        # 'B' (uint8)
        ba = bytearray(i & 127 for i in range(1000))
        mv_B = memoryview(ba)
        for _ in range(30):
            self.assertEqual(sum_1d(mv_B), sum(i & 127 for i in range(1000)))
        scale_write_1d(mv_B, 1)
        self.assertEqual(mv_B[0], 1)
        self.assertEqual(mv_B[127], 128)

        # 'b' (int8)
        arr_b = array.array("b", ((i % 20) - 10 for i in range(1000)))
        mv_b = memoryview(arr_b)
        for _ in range(30):
            self.assertEqual(sum_1d(mv_b), sum((i % 20) - 10 for i in range(1000)))
        scale_write_1d(mv_b, 2)
        self.assertEqual(arr_b[0], -8)

        # 'i' (int32)
        arr_i = array.array("i", (i - 500 for i in range(1000)))
        mv_i = memoryview(arr_i)
        for _ in range(30):
            self.assertEqual(sum_1d(mv_i), sum(i - 500 for i in range(1000)))
        scale_write_1d(mv_i, 3)
        self.assertEqual(arr_i[0], -497)

        # 'q' (int64)
        arr_q = array.array("q", (i * 100000 for i in range(1000)))
        mv_q = memoryview(arr_q)
        for _ in range(30):
            self.assertEqual(sum_1d(mv_q), sum(i * 100000 for i in range(1000)))
        scale_write_1d(mv_q, -5)
        self.assertEqual(arr_q[0], -5)

        # 'd' (float64)
        arr_d = array.array("d", (i * 0.25 for i in range(1000)))
        mv_d = memoryview(arr_d)
        for _ in range(30):
            self.assertAlmostEqual(sum_1d(mv_d), sum(i * 0.25 for i in range(1000)))
        scale_write_1d(mv_d, 0.5)
        self.assertAlmostEqual(arr_d[0], 0.5)

        # 'f' (float32)
        arr_f = array.array("f", (i * 0.5 for i in range(1000)))
        mv_f = memoryview(arr_f)
        for _ in range(30):
            self.assertAlmostEqual(sum_1d(mv_f), sum(i * 0.5 for i in range(1000)))
        scale_write_1d(mv_f, 1.0)
        self.assertAlmostEqual(arr_f[0], 1.0)

    def test_readonly_and_strided_slices(self):
        def sum_mv(mv):
            s = 0
            for i in range(len(mv)):
                s += mv[i]
            return s

        def write_mv(mv):
            for i in range(len(mv)):
                mv[i] = 1

        ro = memoryview(bytes(range(200)) * 4)
        for _ in range(30):
            self.assertEqual(sum_mv(ro), sum(range(200)) * 4)

        # Writable warmed then read-only passed must raise TypeError.
        w = memoryview(bytearray(500))
        for _ in range(30):
            write_mv(w)
        with self.assertRaises(TypeError):
            write_mv(ro)
        with self.assertRaises(TypeError):
            write_mv(w.toreadonly())

        # Non-contiguous positive and negative strides across B, q, d
        arr_q = array.array("q", range(1000))
        mv_q = memoryview(arr_q)
        for sl in (mv_q[::2], mv_q[1::3], mv_q[::-1], mv_q[::-2]):
            expected = sum(sl.tolist())
            for _ in range(25):
                self.assertEqual(sum_mv(sl), expected)

        arr_d = array.array("d", (i * 0.5 for i in range(1000)))
        mv_d = memoryview(arr_d)
        for sl in (mv_d[::3], mv_d[::-2]):
            expected = sum(sl.tolist())
            for _ in range(25):
                self.assertAlmostEqual(sum_mv(sl), expected)

    def test_polymorphic_format_change_release_and_bounds(self):
        def read_loop(mv):
            s = 0
            for i in range(len(mv)):
                s += mv[i]
            return s

        # Specialize on 'B', then switch to 'i', 'q', 'd', 'f', 'h', and 2D!
        mv_B = memoryview(bytearray(i & 63 for i in range(600)))
        for _ in range(35):
            self.assertEqual(read_loop(mv_B), sum(i & 63 for i in range(600)))

        for code, vals in [
            ("i", list(range(-300, 300))),
            ("q", [i * 10 for i in range(600)]),
            ("d", [i * 0.5 for i in range(600)]),
            ("f", [i * 0.25 for i in range(600)]),
            ("h", list(range(-300, 300))),
        ]:
            mv = memoryview(array.array(code, vals))
            self.assertAlmostEqual(read_loop(mv), sum(vals))

        # Mid-loop release raises ValueError
        def read_with_release(mv, rel_at):
            total = 0
            for i in range(1000):
                if i == rel_at:
                    mv.release()
                total += mv[i]
            return total

        mv_ok = memoryview(bytearray(1000))
        for _ in range(30):
            self.assertEqual(read_with_release(mv_ok, -1), 0)
        mv_rel = memoryview(bytearray(1000))
        with self.assertRaises(ValueError):
            read_with_release(mv_rel, 150)

        # Out-of-bounds positive & negative index raises IndexError
        def read_indices(mv, indices):
            total = 0
            for idx in indices:
                total += mv[idx]
            return total

        mv_idx = memoryview(array.array("q", range(100)))
        valid = [i % 100 for i in range(1000)]
        for _ in range(30):
            self.assertEqual(read_indices(mv_idx, valid), sum(valid))
        self.assertEqual(read_indices(mv_idx, [-1, -100]), 99 + 0)
        with self.assertRaises(IndexError):
            read_indices(mv_idx, [0, 1, 100])
        with self.assertRaises(IndexError):
            read_indices(mv_idx, [0, -101])


class TestValueNativeLruCache(unittest.TestCase):
    def test_unhashable_args(self):
        @functools.lru_cache(maxsize=32)
        def f1(x):
            return x

        @functools.lru_cache(maxsize=None)
        def f2(x, y):
            return (x, y)

        @functools.lru_cache(maxsize=0)
        def f0(x):
            return x

        for _ in range(40):
            self.assertEqual(f1(1), 1)
            self.assertEqual(f2(1, 2), (1, 2))
            self.assertEqual(f0(3), 3)

        for bad in ([1, 2], {"a": 1}, {1, 2}):
            with self.assertRaises(TypeError):
                f1(bad)
            # maxsize=0 is uncached and passes unhashable args straight through.
            self.assertEqual(f0(bad), bad)
        with self.assertRaises(TypeError):
            f2(1, [2])
        with self.assertRaises(TypeError):
            f2({"k": 1}, 2)

    def test_typed_true_and_false_and_subclasses(self):
        class MyInt(int):
            pass

        class MyFloat(float):
            pass

        class MyText(str):
            pass

        calls = []

        @functools.lru_cache(maxsize=64, typed=True)
        def ft(x):
            calls.append((type(x), x))
            return (type(x).__name__, x)

        @functools.lru_cache(maxsize=64, typed=False)
        def fu(x):
            return (type(x).__name__, x)

        # Warm up
        for _ in range(40):
            self.assertEqual(ft(1), ("int", 1))
            self.assertEqual(ft(1.0), ("float", 1.0))
            self.assertEqual(ft(True), ("bool", True))
            self.assertEqual(ft(MyInt(1)), ("MyInt", 1))
            self.assertEqual(ft(MyFloat(1.0)), ("MyFloat", 1.0))
            self.assertEqual(ft("hi"), ("str", "hi"))
            self.assertEqual(ft(MyText("hi")), ("MyText", "hi"))

        info = ft.cache_info()
        self.assertEqual(info.misses, 7)
        self.assertEqual(info.hits, 7 * 39)
        self.assertEqual(ft.cache_parameters(), {"maxsize": 64, "typed": True})

        # Untyped 1-arg uses CPython's {int, str} fasttype key optimization:
        # exact int `1` has bare key `1`, while `1.0`, `True`, `MyInt(1)` use
        # 1-tuple keys `(1.0,) == (True,) == (MyInt(1),)`.
        self.assertEqual(fu(1), ("int", 1))
        self.assertEqual(fu(1.0), ("float", 1.0))
        for _ in range(30):
            self.assertEqual(fu(1), ("int", 1))
            self.assertEqual(fu(1.0), ("float", 1.0))
            self.assertEqual(fu(True), ("float", 1.0))
            self.assertEqual(fu(MyInt(1)), ("float", 1.0))
        self.assertEqual(fu.cache_info().misses, 2)
        self.assertEqual(fu.cache_info().hits, 120)

        # Untyped multi-arg treats 1, 1.0, True, MyInt(1) as equal keys
        @functools.lru_cache(maxsize=64, typed=False)
        def fu2(a, b):
            return (type(a).__name__, type(b).__name__, a, b)

        self.assertEqual(fu2(1, 2), ("int", "int", 1, 2))
        for _ in range(30):
            self.assertEqual(fu2(1.0, 2.0), ("int", "int", 1, 2))
            self.assertEqual(fu2(True, MyInt(2)), ("int", "int", 1, 2))
        self.assertEqual(fu2.cache_info().misses, 1)
        self.assertEqual(fu2.cache_info().hits, 60)

        # Multi-arg typed=True
        @functools.lru_cache(maxsize=64, typed=True)
        def ft2(a, b):
            return (type(a).__name__, type(b).__name__, a, b)

        for _ in range(30):
            self.assertEqual(ft2(1, 2.0), ("int", "float", 1, 2.0))
            self.assertEqual(ft2(1.0, 2), ("float", "int", 1.0, 2))
            self.assertEqual(ft2(1, 2), ("int", "int", 1, 2))
        self.assertEqual(ft2.cache_info().misses, 3)

    def test_maxsize_modes_and_lru_eviction(self):
        # maxsize=0: never caches
        n0 = 0

        @functools.lru_cache(maxsize=0)
        def zero_fn(x):
            nonlocal n0
            n0 += 1
            return x * 2

        for _ in range(40):
            self.assertEqual(zero_fn(7), 14)
        self.assertEqual(n0, 40)
        self.assertEqual(zero_fn.cache_info(), (0, 40, 0, 0))

        # maxsize=None: unbounded
        @functools.lru_cache(maxsize=None)
        def inf_fn(x, y):
            return x + y

        for i in range(100):
            self.assertEqual(inf_fn(i, i + 1), 2 * i + 1)
        for i in range(100):
            self.assertEqual(inf_fn(i, i + 1), 2 * i + 1)
        self.assertEqual(inf_fn.cache_info(), (100, 100, None, 100))
        inf_fn.cache_clear()
        self.assertEqual(inf_fn.cache_info(), (0, 0, None, 0))

        # Small bounded LRU eviction order
        seen = []

        @functools.lru_cache(maxsize=3)
        def lru3(x):
            seen.append(x)
            return x * 10

        self.assertEqual(lru3(1), 10)
        self.assertEqual(lru3(2), 20)
        self.assertEqual(lru3(3), 30)
        # Touch 1 so 2 becomes least recently used
        self.assertEqual(lru3(1), 10)
        self.assertEqual(lru3(4), 40)  # evicts 2
        self.assertEqual(lru3(1), 10)  # hit
        self.assertEqual(lru3(3), 30)  # hit
        self.assertEqual(lru3(4), 40)  # hit
        self.assertEqual(lru3(2), 20)  # miss (was evicted), evicts 1
        self.assertEqual(seen, [1, 2, 3, 4, 2])
        self.assertEqual(lru3.cache_info(), (4, 5, 3, 3))

    def test_kwargs_recursion_and_exceptions(self):
        @functools.lru_cache(maxsize=64)
        def fib(n):
            if n < 2:
                return n
            return fib(n - 1) + fib(n - 2)

        for _ in range(20):
            self.assertEqual(fib(30), 832040)

        # Keyword args + positional args + typed
        @functools.lru_cache(maxsize=32, typed=True)
        def kwfn(a, b=10):
            return (a, b)

        for _ in range(30):
            self.assertEqual(kwfn(1), (1, 10))
            self.assertEqual(kwfn(1, b=10), (1, 10))
            self.assertEqual(kwfn(a=1, b=10), (1, 10))
            self.assertEqual(kwfn(1, 10), (1, 10))
        # Different call shapes produce distinct cache keys per CPython spec
        self.assertEqual(kwfn.cache_info().misses, 4)

        # Re-entrant eviction on tiny cache
        @functools.lru_cache(maxsize=2)
        def reent(n):
            if n <= 0:
                return 0
            return n + reent(n - 1)

        for _ in range(30):
            self.assertEqual(reent(15), 120)

        # Exceptions are never cached
        attempts = 0

        @functools.lru_cache(maxsize=16)
        def flaky(x):
            nonlocal attempts
            attempts += 1
            if x < 0:
                raise ValueError("neg")
            return x + 1

        for _ in range(20):
            self.assertEqual(flaky(5), 6)
            with self.assertRaises(ValueError):
                flaky(-1)
        self.assertEqual(attempts, 21)
        self.assertEqual(flaky.cache_info().hits, 19)

    def test_inline_int51_float_nan_negzero_keys(self):
        @functools.lru_cache(maxsize=128)
        def ident(x):
            return x

        int51_hi = (1 << 49) - 1
        int51_lo = -(1 << 49)
        big_hi = 1 << 80
        big_lo = -(1 << 80)
        vals = [0, -1, 1, int51_hi, int51_lo, int51_hi + 1, int51_lo - 1,
                big_hi, big_lo, 0.5, -1.25, math.inf, -math.inf]
        for _ in range(30):
            for v in vals:
                self.assertEqual(ident(v), v)
        self.assertEqual(ident.cache_info().misses, len(vals))

        # -0.0 and +0.0 compare equal and have equal hashes
        ident.cache_clear()
        r0 = ident(-0.0)
        self.assertEqual(math.copysign(1.0, r0), -1.0)
        r1 = ident(0.0)
        self.assertEqual(math.copysign(1.0, r1), -1.0)
        self.assertEqual(ident.cache_info().hits, 1)

        # NaN: same object identity hits, distinct NaN objects miss
        ident.cache_clear()
        nan1 = float("nan")
        nan2 = float("nan")
        self.assertIs(ident(nan1), nan1)
        self.assertIs(ident(nan1), nan1)
        self.assertIs(ident(nan2), nan2)
        self.assertEqual(ident.cache_info().hits, 1)
        self.assertEqual(ident.cache_info().misses, 2)

    def test_weakref_and_gc_safety(self):
        class Node:
            pass

        @functools.lru_cache(maxsize=2)
        def hold(k):
            n = Node()
            n.k = k
            return n

        n1 = hold(1)
        w1 = weakref.ref(n1)
        del n1
        self.assertIsNotNone(w1())

        # Evict key 1
        hold(2)
        hold(3)
        gc.collect()
        self.assertIsNone(w1())

        # Clear remaining entries
        n2 = hold(2)
        w2 = weakref.ref(n2)
        del n2
        hold.cache_clear()
        gc.collect()
        self.assertIsNone(w2())

        # Reference cycle through cached value collected once wrapper dies
        def make_cycle():
            @functools.lru_cache(maxsize=8)
            def cyc(x):
                return cyc
            self.assertIs(cyc(1), cyc)
            return weakref.ref(cyc)

        wcyc = make_cycle()
        gc.collect()
        self.assertIsNone(wcyc())


class TestPeaCompareCasesAndLoopHeaders(unittest.TestCase):
    def test_cases_compare_all_ops_and_edge_values(self):
        def f_lt(a, b, c):
            v = Vec3(a, b, c)
            disc = v.x * v.x - 4.0 * v.y * v.z
            if disc < 0:
                return -1.0
            return v.x + v.y + v.z

        def f_le(a, b, c):
            v = Vec3(a, b, c)
            disc = v.x - v.y
            if disc <= 0:
                return -1.0
            return v.x + v.y + v.z

        def f_eq(a, b, c):
            v = Vec3(a, b, c)
            if v.x == 0:
                return 0.0
            return v.x + v.y + v.z

        def f_ne(a, b, c):
            v = Vec3(a, b, c)
            if v.x != 0:
                return v.x + v.y + v.z
            return -99.0

        def f_gt(a, b, c):
            v = Vec3(a, b, c)
            if v.x > 0:
                return v.x + v.y + v.z
            return -2.0

        def f_ge(a, b, c):
            v = Vec3(a, b, c)
            if v.x >= 0:
                return v.x + v.y + v.z
            return -3.0

        for _ in range(50):
            self.assertEqual(f_lt(1.0, 2.0, 3.0), -1.0)
            self.assertEqual(f_lt(10.0, 1.0, 1.0), 12.0)
            self.assertEqual(f_le(1.0, 1.0, 3.0), -1.0)
            self.assertEqual(f_le(2.0, 1.0, 3.0), 6.0)
            self.assertEqual(f_eq(0.0, 2.0, 3.0), 0.0)
            self.assertEqual(f_eq(-0.0, 2.0, 3.0), 0.0)
            self.assertEqual(f_eq(1.0, 2.0, 3.0), 6.0)
            self.assertEqual(f_ne(1.0, 2.0, 3.0), 6.0)
            self.assertEqual(f_ne(0.0, 2.0, 3.0), -99.0)
            self.assertEqual(f_gt(1.0, 2.0, 3.0), 6.0)
            self.assertEqual(f_gt(0.0, 2.0, 3.0), -2.0)
            self.assertEqual(f_ge(0.0, 2.0, 3.0), 5.0)
            self.assertEqual(f_ge(-0.5, 2.0, 3.0), -3.0)

        # NaN semantics
        nan = float("nan")
        self.assertTrue(math.isnan(f_lt(nan, 1.0, 1.0)))
        self.assertTrue(math.isnan(f_le(nan, 1.0, 1.0)))
        self.assertTrue(math.isnan(f_eq(nan, 1.0, 1.0)))
        self.assertTrue(math.isnan(f_ne(nan, 1.0, 1.0)))
        self.assertEqual(f_gt(nan, 1.0, 1.0), -2.0)
        self.assertEqual(f_ge(nan, 1.0, 1.0), -3.0)

        # Big ints (> int51) take the cold fallback safely
        big = 1 << 80
        self.assertEqual(f_gt(big, 1, 2), big + 3)
        self.assertEqual(f_gt(-big, 1, 2), -2.0)

    def test_cases_compare_custom_lt_raise_escape_and_mutate(self):
        escaped = []

        class CustomCmp:
            def __init__(self, val, mode):
                self.val = val
                self.mode = mode

            def __lt__(self, other):
                frame = sys._getframe(1)
                v = frame.f_locals["v"]
                if not isinstance(v, Vec3):
                    raise AssertionError(f"expected Vec3, got {v!r}")
                if self.mode == "escape":
                    escaped.append(v)
                    return self.val < other
                if self.mode == "mutate":
                    v.x = 100.0
                    return False
                if self.mode == "raise":
                    raise RuntimeError("custom-lt-boom")
                return self.val < other

        def f_custom(a, b, c):
            v = Vec3(a, b, c)
            disc = v.x
            if disc < 0:
                return -1.0
            return v.x + v.y + v.z

        for _ in range(50):
            self.assertEqual(f_custom(2.0, 3.0, 4.0), 9.0)
            self.assertEqual(f_custom(-2.0, 3.0, 4.0), -1.0)

        self.assertEqual(f_custom(CustomCmp(-5, "escape"), 3.0, 4.0), -1.0)
        self.assertEqual(len(escaped), 1)
        self.assertIsInstance(escaped[0], Vec3)
        self.assertEqual((escaped[0].y, escaped[0].z), (3.0, 4.0))

        self.assertEqual(f_custom(CustomCmp(5, "mutate"), 3.0, 4.0), 107.0)

        with self.assertRaisesRegex(RuntimeError, "custom-lt-boom"):
            f_custom(CustomCmp(5, "raise"), 3.0, 4.0)

    def test_loop_header_pea_for_and_while_variants(self):
        def f_for_const(n):
            s = 0.0
            for i in range(n):
                z = Vec3(1.0, 2.0, 3.0)
                s += z.x + z.y + z.z
            return s

        def f_for_expr(n):
            s = 0.0
            for i in range(n):
                z = Vec3(i, i + 1, i + 2)
                s += z.x + z.y + z.z
            return s

        def f_while_expr(n):
            s = 0.0
            i = 0
            while i < n:
                z = Vec3(i, i + 1, i + 2)
                s += z.x + z.y + z.z
                i += 1
            return s

        for _ in range(50):
            self.assertEqual(f_for_const(0), 0.0)
            self.assertEqual(f_for_const(1), 6.0)
            self.assertEqual(f_for_const(200), 1200.0)
            self.assertEqual(f_for_expr(0), 0.0)
            self.assertEqual(f_for_expr(1), 3.0)
            self.assertEqual(f_for_expr(200), float(sum(3 * i + 3 for i in range(200))))
            self.assertEqual(f_while_expr(0), 0.0)
            self.assertEqual(f_while_expr(1), 3.0)
            self.assertEqual(f_while_expr(200), float(sum(3 * i + 3 for i in range(200))))

    def test_loop_header_pea_escape_exception_flocals_and_gc(self):
        # 1. Object escaping on rare branch
        def f_escape(n, esc_at):
            s = 0
            out = None
            for i in range(n):
                z = Vec3(i, i + 1, i + 2)
                if i == esc_at:
                    out = z
                s += z.x + z.y + z.z
            return s, out

        for _ in range(50):
            self.assertEqual(f_escape(20, -1), (sum(3 * i + 3 for i in range(20)), None))
        s, out = f_escape(20, 11)
        self.assertEqual(s, sum(3 * i + 3 for i in range(20)))
        self.assertIsInstance(out, Vec3)
        self.assertEqual((out.x, out.y, out.z), (11, 12, 13))

        # 2. Mid-loop exception preserves previous iteration's z (or pre-loop sentinel)
        def f_exc(n, boom_at):
            z = "sentinel"
            s = 0
            try:
                for i in range(n):
                    if i == boom_at:
                        1 / 0
                    z = Vec3(i, i + 1, i + 2)
                    s += z.x + z.y + z.z
            except ZeroDivisionError:
                return s, z
            return s, "ok"

        for _ in range(50):
            self.assertEqual(f_exc(15, -1), (sum(3 * i + 3 for i in range(15)), "ok"))
        self.assertEqual(f_exc(15, 0), (0, "sentinel"))
        s, prev = f_exc(15, 6)
        self.assertEqual(s, sum(3 * i + 3 for i in range(6)))
        self.assertIsInstance(prev, Vec3)
        self.assertEqual((prev.x, prev.y, prev.z), (5, 6, 7))

        # 3. f_locals inspection inside loop
        def f_inspect(n, at):
            s = 0
            seen = None
            for i in range(n):
                z = Vec3(i, i + 1, i + 2)
                if i == at:
                    seen = sys._getframe().f_locals["z"]
                s += z.x + z.y + z.z
            return s, seen

        for _ in range(50):
            self.assertEqual(f_inspect(15, -1)[1], None)
        _, seen = f_inspect(15, 9)
        self.assertIsInstance(seen, Vec3)
        self.assertEqual((seen.x, seen.y, seen.z), (9, 10, 11))

        # 4. __del__ on attribute objects and on class itself
        finalized = []

        class Tracked:
            def __init__(self, k):
                self.k = k

            def __del__(self):
                finalized.append(self.k)

        def f_tracked(n):
            s = 0
            for i in range(n):
                z = Vec3(Tracked(i), i + 1, i + 2)
                s += z.x.k + z.y + z.z
            return s

        for _ in range(40):
            finalized.clear()
            self.assertEqual(f_tracked(12), sum(3 * i + 3 for i in range(12)))
            gc.collect()
            self.assertEqual(sorted(finalized), list(range(12)))

        Vec3WithDel.destroyed = 0

        def f_del_cls(n):
            s = 0
            for i in range(n):
                z = Vec3WithDel(i, i + 1, i + 2)
                s += z.x + z.y + z.z
            return s

        for _ in range(30):
            self.assertEqual(f_del_cls(10), 165)
        gc.collect()
        self.assertEqual(Vec3WithDel.destroyed, 300)

    def test_loop_header_pea_signal_materialization(self):
        if not hasattr(signal, "SIGALRM") or not hasattr(signal, "setitimer"):
            self.skipTest("SIGALRM/setitimer unavailable")

        observed = []

        def handler(signum, frame):
            if frame.f_code.co_name == "f_sig":
                z = frame.f_locals.get("z")
                if isinstance(z, Vec3):
                    observed.append((z.x, z.y, z.z))

        def f_sig(n):
            s = 0.0
            for i in range(n):
                z = Vec3(i, i + 1, i + 2)
                s += z.x + z.y + z.z
            return s

        for _ in range(50):
            self.assertEqual(f_sig(10), 165.0)

        old = signal.signal(signal.SIGALRM, handler)
        try:
            signal.setitimer(signal.ITIMER_REAL, 0.002, 0.002)
            res = f_sig(150000)
            signal.setitimer(signal.ITIMER_REAL, 0)
        finally:
            signal.signal(signal.SIGALRM, old)

        expected = float(sum(3 * i + 3 for i in range(150000)))
        self.assertEqual(res, expected)
        for x, y, z in observed:
            self.assertEqual(y, x + 1)
            self.assertEqual(z, x + 2)


if __name__ == "__main__":
    unittest.main()
