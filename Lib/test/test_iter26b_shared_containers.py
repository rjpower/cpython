"""Tests for Iter 26B:
- Shared Dict SetItem (_PyJitIntrinsic_EmitDictSetItem* + F4 next_slot threading)
- Shared Native Buffer Scalar Get/Set (JIT-M & JIT-T) & deletion of JIT-T policy blacklists
- Inline-int set.__contains__ & set.add fast paths (including True/False/1.0/-1 collisions)
- Adaptive u16 dict hotness (int dicts hot, str dicts cold)
- sympy_expand TRACE=on anti-thrash (fast 32-exit unlink + polymorphic ForIter.Generic pre-filter)
"""

import array
import gc
import math
import os
import subprocess
import sys
import unittest
import weakref


def _run_py(code, extra_env=None):
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestIter26bSharedDictSetItem(unittest.TestCase):
    def test_dict_setitem_str_and_int_u8_u16_overwrite_and_insert(self):
        def fill_and_overwrite_int(n):
            d = {}
            for i in range(n):
                d[i] = i * 3
            total = 0
            for i in range(n):
                d[i] = d[i] + 1
                total += d[i]
            return d, total

        def fill_and_overwrite_str(keys):
            d = {}
            for i, k in enumerate(keys):
                d[k] = i
            total = 0
            for i, k in enumerate(keys):
                d[k] = d[k] + 2
                total += d[k]
            return d, total

        # Small (u8, log2 <= 7) and large (u16, log2 >= 8)
        for n in (12, 80, 400):
            d, total = fill_and_overwrite_int(n)
            self.assertEqual(len(d), n)
            self.assertEqual(total, sum(i * 3 + 1 for i in range(n)))
            keys = [f"k{i}" for i in range(n)]
            ds, totals = fill_and_overwrite_str(keys)
            self.assertEqual(len(ds), n)
            self.assertEqual(totals, sum(i + 2 for i in range(n)))

    def test_dict_setitem_gc_tracking_and_refcounts(self):
        class Node:
            pass

        def store_into(d, k, v):
            d[k] = v

        # Untracked dict receiving a GC-tracked value must become GC-tracked.
        for _ in range(400):
            d = {"a": 1}
            n = Node()
            n.back = d
            store_into(d, "a", n)
            self.assertTrue(gc.is_tracked(d))
            ref = weakref.ref(n)
            del d, n
            gc.collect()
            self.assertIsNone(ref())

        # Empty-slot insert of GC-tracked value into untracked dict.
        for _ in range(400):
            d = {"a": 1}
            n = Node()
            n.back = d
            store_into(d, "b", n)
            self.assertTrue(gc.is_tracked(d))
            ref = weakref.ref(n)
            del d, n
            gc.collect()
            self.assertIsNone(ref())

        # Overwriting a heap value releases the previous value cleanly.
        d = {0: Node(), 1: Node()}
        refs = []
        for i in range(400):
            nxt = Node()
            refs.append(weakref.ref(d[i & 1]))
            store_into(d, i & 1, nxt)
        gc.collect()
        for r in refs:
            self.assertIsNone(r())

    def test_dict_setitem_edge_cases(self):
        def put(d, k, v):
            d[k] = v

        # Bool/float/int equality & -1 hash
        d = {True: "bool", 0: "zero", -1: "neg1"}
        for _ in range(300):
            put(d, 1, "one")
            put(d, False, "false")
            put(d, -1, "neg1_new")
        self.assertEqual(d[True], "one")
        self.assertIs(next(k for k in d if k == 1), True)
        self.assertEqual(d[0], "false")
        self.assertEqual(d[-1], "neg1_new")

        # Subclass with custom __setitem__
        log = []

        class SubDict(dict):
            def __setitem__(self, k, v):
                log.append((k, v))
                super().__setitem__(k, v)

        sd = SubDict()
        for i in range(200):
            put(sd, i, i * 2)
        self.assertEqual(len(log), 200)
        self.assertEqual(sd[199], 398)

        # Unhashable key still raises TypeError
        plain = {}
        for i in range(200):
            put(plain, i, i)
        with self.assertRaises(TypeError):
            put(plain, [], 1)

    def test_dict_setitem_compiles_in_trace_jit_without_blacklist(self):
        code = """
def run():
    d = {i: i for i in range(300)}
    total = 0
    for _ in range(300):
        for i in range(300):
            d[i] = d[i] + 1
    for i in range(300):
        total += d[i]
    # Also test BuildMap non-empty + empty-slot insert inside loop
    s_acc = 0
    for i in range(400):
        t = {"a": i}
        t["b"] = i + 1
        s_acc += t["a"] + t["b"]
    return total, s_acc

t, s = run()
assert t == sum(i + 300 for i in range(300)), t
assert s == sum(2 * i + 1 for i in range(400)), s
print("OK")
"""
        for trace_mode in ("on", "always"):
            res = _run_py(code, {
                "PYTHON_JIT": "always",
                "PYTHON_TRACE": trace_mode,
                "PYTHON_TRACE_DUMP": "summary",
            })
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("OK", res.stdout)
            if trace_mode == "on":
                # Confirm dict-setitem loop is no longer blacklisted by policy.c
                self.assertIn("roots_compiled=", res.stderr)
                self.assertNotIn("roots_compiled=0", res.stderr, res.stderr)
                self.assertNotIn("exits=", res.stderr, res.stderr)


class TestIter26bSharedBufferScalar(unittest.TestCase):
    def test_bytes_bytearray_memoryview_array_all_formats(self):
        b = bytes(range(256))
        ba = bytearray(range(256))
        arr_d = array.array("d", [float(i) * 0.5 for i in range(256)])
        arr_q = array.array("q", [i * 100000 - 50000 for i in range(256)])
        arr_i = array.array("i", [i * 10 - 1000 for i in range(256)])
        arr_b = array.array("B", list(range(256)))

        mv_d = memoryview(arr_d)
        mv_q = memoryview(arr_q)
        mv_i = memoryview(arr_i)
        mv_b = memoryview(arr_b)

        def sum_bytes(buf):
            s = 0
            for i in range(len(buf)):
                s += buf[i]
            return s

        def scale_ba(buf):
            for i in range(len(buf)):
                buf[i] = (buf[i] + 3) & 0xFF

        def sum_and_bump_mv_d(mv):
            s = 0.0
            for i in range(len(mv)):
                v = mv[i]
                s += v
                mv[i] = v + 1.0
            return s

        def sum_and_bump_mv_int(mv):
            s = 0
            for i in range(len(mv)):
                v = mv[i]
                s += v
                mv[i] = v + 1
            return s

        for _ in range(10):
            self.assertEqual(sum_bytes(b), sum(range(256)))
        scale_ba(ba)
        self.assertEqual(list(ba[:5]), [3, 4, 5, 6, 7])
        self.assertEqual(sum_bytes(ba), sum((i + 3) & 0xFF for i in range(256)))

        exp_d = sum(float(i) * 0.5 for i in range(256))
        self.assertAlmostEqual(sum_and_bump_mv_d(mv_d), exp_d)
        self.assertAlmostEqual(mv_d[0], 1.0)
        self.assertAlmostEqual(mv_d[10], 6.0)

        exp_q = sum(i * 100000 - 50000 for i in range(256))
        self.assertEqual(sum_and_bump_mv_int(mv_q), exp_q)
        self.assertEqual(mv_q[0], -49999)

        exp_i = sum(i * 10 - 1000 for i in range(256))
        self.assertEqual(sum_and_bump_mv_int(mv_i), exp_i)
        self.assertEqual(mv_i[0], -999)

        # 2D memoryview ('d' and 'i')
        raw2d_d = array.array("d", [float(i) for i in range(64)])
        mv2d_d = memoryview(raw2d_d).cast("B").cast("d", shape=(8, 8))
        for r in range(8):
            for c in range(8):
                mv2d_d[r, c] = mv2d_d[r, c] * 2.0 + 0.5
        self.assertAlmostEqual(mv2d_d[3, 5], (3 * 8 + 5) * 2.0 + 0.5)

        # array.array direct indexing
        for _ in range(4):
            s = 0
            for i in range(len(arr_i)):
                s += arr_i[i]
                arr_i[i] = arr_i[i] + 1
            self.assertIsInstance(s, int)

        # Fallback edge cases: negative indices, OOB, overflow, NaN, readonly, released
        self.assertEqual(b[-1], 255)
        ba[-1] = 42
        self.assertEqual(ba[-1], 42)
        with self.assertRaises(IndexError):
            _ = b[256]
        with self.assertRaises(ValueError):
            ba[0] = 256
        with self.assertRaises(ValueError):
            ba[0] = -1
        with self.assertRaises(ValueError):
            mv_i[0] = 1 << 40
        with self.assertRaises(ValueError):
            mv_b[0] = 300
        mv_d[0] = 42  # int stored into 'd' memoryview
        self.assertEqual(mv_d[0], 42.0)
        mv_d[1] = float("nan")
        self.assertTrue(math.isnan(mv_d[1]))
        ro_mv = memoryview(b)
        with self.assertRaises(TypeError):
            ro_mv[0] = 1
        rel_mv = memoryview(bytearray(4))
        rel_mv.release()
        with self.assertRaises(ValueError):
            _ = rel_mv[0]

    def test_buffer_loops_compile_in_trace_jit_without_blacklist(self):
        code = """
import array

def run_buffers():
    b = bytes(i & 0xFF for i in range(512))
    ba = bytearray(512)
    s = 0
    for _ in range(100):
        for i in range(512):
            v = b[i]
            ba[i] = (v + 1) & 0xFF
            s += ba[i]

    arr = array.array("d", [float(i) for i in range(512)])
    mv = memoryview(arr)
    fsum = 0.0
    for _ in range(100):
        for i in range(512):
            x = mv[i]
            fsum += x
            mv[i] = x + 0.25

    arr_i = array.array("i", list(range(512)))
    isum = 0
    for _ in range(100):
        for i in range(512):
            v = arr_i[i]
            isum += v
            arr_i[i] = v + 1

    return s, fsum, isum

s, fsum, isum = run_buffers()
assert s == 100 * sum(((i & 0xFF) + 1) & 0xFF for i in range(512)), s
assert abs(fsum - sum(100 * float(i) + 0.25 * (99 * 100 // 2) for i in range(512))) < 1e-6, fsum
assert isum == sum(100 * i + (99 * 100 // 2) for i in range(512)), isum
print("OK")
"""
        for trace_mode in ("on", "always"):
            res = _run_py(code, {
                "PYTHON_JIT": "always",
                "PYTHON_TRACE": trace_mode,
                "PYTHON_TRACE_DUMP": "summary",
            })
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("OK", res.stdout)
            if trace_mode == "on":
                # Confirm native buffer loops are no longer blacklisted by policy.c
                self.assertIn("roots_compiled=3", res.stderr, res.stderr)
                self.assertNotIn("exits=", res.stderr, res.stderr)


class TestIter26bInlineIntSetFastPaths(unittest.TestCase):
    def test_set_contains_inline_int_and_collisions(self):
        def check_const_small(x):
            return x in frozenset((0, 1, 5, 63))

        def check_const_128(x):
            return x in frozenset((0, 7, 64, 127))

        def check_runtime(s, x):
            return x in s

        # Warm up constant frozenset bitmaps (0..63 and 0..127)
        for _ in range(400):
            self.assertTrue(check_const_small(0))
            self.assertTrue(check_const_small(1))
            self.assertTrue(check_const_small(63))
            self.assertFalse(check_const_small(2))
            self.assertFalse(check_const_small(64))
            self.assertFalse(check_const_small(-1))
            self.assertTrue(check_const_small(True))
            self.assertTrue(check_const_small(False))
            self.assertTrue(check_const_small(1.0))
            self.assertTrue(check_const_128(0))
            self.assertTrue(check_const_128(64))
            self.assertTrue(check_const_128(127))
            self.assertFalse(check_const_128(128))
            self.assertFalse(check_const_128(-1))

        # Runtime set & frozenset (probe 0, probe 1, large table, dummies)
        big = set(range(0, 1000, 2))
        fbig = frozenset(big)
        for _ in range(5):
            hits = 0
            for i in range(1000):
                if check_runtime(big, i):
                    hits += 1
            self.assertEqual(hits, 500)
            fhits = 0
            for i in range(1000):
                if check_runtime(fbig, i):
                    fhits += 1
            self.assertEqual(fhits, 500)

        # Required collision & negative-int edge cases!
        s_true = {True}
        s_float = {1.0}
        s_false = {False}
        s_neg1 = {-1}
        s_one = {1}
        for _ in range(400):
            self.assertTrue(check_runtime(s_true, 1))
            self.assertTrue(check_runtime(s_float, 1))
            self.assertTrue(check_runtime(s_false, 0))
            self.assertTrue(check_runtime(s_neg1, -1))
            self.assertFalse(check_runtime(s_neg1, -2))
            self.assertTrue(check_runtime(s_one, True))
            self.assertTrue(check_runtime(s_one, 1.0))

        # Dummy-slot linear probe soundness
        s_dum = set(range(64))
        for i in range(0, 64, 2):
            s_dum.discard(i)
        for _ in range(20):
            for i in range(64):
                self.assertEqual(check_runtime(s_dum, i), (i % 2) == 1)
            self.assertTrue(check_runtime(s_dum, True))
            self.assertFalse(check_runtime(s_dum, False))

    def test_set_add_inline_int_and_collisions(self):
        def add_one(s, k):
            s.add(k)

        # Fill large integer set (triggers probe 0, probe 1, and resizes)
        s = set()
        for i in range(1200):
            add_one(s, i)
        self.assertEqual(len(s), 1200)
        for i in range(1200):
            self.assertIn(i, s)

        # Adding duplicate keys must be a no-op
        for i in range(1200):
            add_one(s, i)
        self.assertEqual(len(s), 1200)

        # Hash-equal collisions MUST bail to C and NOT insert duplicates!
        for _ in range(400):
            st = {True}
            add_one(st, 1)
            self.assertEqual(len(st), 1)
            self.assertIs(type(next(iter(st))), bool)

            sf = {1.0}
            add_one(sf, 1)
            self.assertEqual(len(sf), 1)
            self.assertIs(type(next(iter(sf))), float)

            sz = {False}
            add_one(sz, 0)
            self.assertEqual(len(sz), 1)
            self.assertIs(type(next(iter(sz))), bool)

            sn = set()
            add_one(sn, -1)
            self.assertEqual(len(sn), 1)
            self.assertIn(-1, sn)

    def test_set_add_in_trace_jit(self):
        code = """
def build_int_set(n):
    s = set()
    for i in range(n):
        s.add(i)
    return s

def build_str_set(items):
    s = set()
    for x in items:
        s.add(x)
    return s

s1 = build_int_set(800)
assert len(s1) == 800 and 799 in s1 and 0 in s1
s2 = build_str_set([f"v{i}" for i in range(400)])
assert len(s2) == 400 and "v399" in s2
# Collision check inside hot loop
for _ in range(300):
    st = {True}
    st.add(1)
    assert len(st) == 1 and type(next(iter(st))) is bool
print("OK")
"""
        for trace_mode in ("on", "always"):
            res = _run_py(code, {
                "PYTHON_JIT": "always",
                "PYTHON_TRACE": trace_mode,
            })
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn("OK", res.stdout)


class TestIter26bAntiThrash(unittest.TestCase):
    def test_polymorphic_generic_foriter_call_rejected_without_thrash(self):
        code = """
class IterWrap:
    def __init__(self, items):
        self._it = iter(items)
    def __iter__(self):
        return self
    def __next__(self):
        return next(self._it)

def f0(): return 0
def f1(): return 1
def f2(): return 2
def f3(): return 3
def f4(): return 4

funcs = [f0, f1, f2, f3, f4] * 60

def dispatch_loop(seq):
    last = None
    for fn in IterWrap(seq):
        last = fn()
    return last

for _ in range(30):
    assert dispatch_loop(funcs) == 4
print("OK")
"""
        res = _run_py(code, {
            "PYTHON_JIT": "always",
            "PYTHON_TRACE": "on",
            "PYTHON_TRACE_DUMP": "summary",
        })
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("OK", res.stdout)
        # Should be rejected pre-admission without compiling/unlinking a thrashing tree
        self.assertIn("roots_compiled=0", res.stderr, res.stderr)
        self.assertIn("active_trees=0", res.stderr, res.stderr)

    def test_fast_thrash_unlink_at_32_exits_for_inlined_root(self):
        code = """
import _testinternalcapi as t

def inner(k):
    if k == 0:
        return 1
    if k == 1:
        return 2
    if k == 2:
        return 3
    if k == 3:
        return 4
    if k == 4:
        return 5
    return 6

def thrash_inlined(seq):
    s = 0
    for x in seq:
        s += inner(x)
    return s

# Warm up on homogeneous seq so root compiles with inlined inner(), then feed
# rotating values so every iteration exits before completing (0 iters/exit).
for _ in range(10):
    thrash_inlined([0] * 100)

seq = [1, 2, 3, 4, 5] * 20
for _ in range(5):
    thrash_inlined(seq)

aborts = t.trace_aborts()
assert aborts.get("thrash", 0) >= 1, aborts
print("OK")
"""
        res = _run_py(code, {
            "PYTHON_JIT": "always",
            "PYTHON_TRACE": "on",
            "PYTHON_TRACE_DUMP": "summary",
        })
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("OK", res.stdout)
        self.assertIn("unlinks: exits=1", res.stderr, res.stderr)


if __name__ == "__main__":
    unittest.main()
