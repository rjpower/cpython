"""Soundness regression tests for Method JIT optimizer, PEA, and typed close."""

import gc
import textwrap
import unittest
from test.support import script_helper

import sys

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


def run_code(code, *, jit="on", trace="off", extra_args=()):
    args = [*extra_args, "-c", textwrap.dedent(code)]
    res = script_helper.assert_python_ok(
        *args,
        PYTHON_JIT=jit,
        PYTHON_TRACE=trace,
        __isolated=False,
    )
    return res.out.decode().strip(), res.err.decode()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitOptSoundness(unittest.TestCase):

    def test_heap_cse_invalidated_by_list_slot1_store(self):
        """P0-1: mem.Store64 at offset 8 (ob_item[1]) must invalidate heap CSE
        and must not poison st->rtp with non-type constants."""
        code = """
            def mutate_list_const(a, b):
                x = a[1]
                b[1] = 999
                y = a[1]
                b[1] = None
                z = a[1]
                b[1] = "fresh_" + str(x)
                w = a[1]
                return (x, y, z, w)

            def mutate_list_dynamic(a, b, v):
                x = a[1]
                b[1] = v
                y = a[1]
                return x, y

            for i in range(1200):
                lst = [10, i, 30]
                x, y, z, w = mutate_list_const(lst, lst)
                assert x == i, (i, x)
                assert y == 999, (i, y)
                assert z is None, (i, z)
                assert w == f"fresh_{i}", (i, w)

                lst2 = [1, i, 3]
                p, q = mutate_list_dynamic(lst2, lst2, i + 7)
                assert p == i and q == i + 7, (i, p, q)
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_heap_cse_invalidated_by_inline_values_slot1_store(self):
        """P0-1: inline-values slot 1 store (offset +8) must invalidate heap CSE
        on aliased instances and preserve exact type facts."""
        code = """
            class Box:
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            def swap_slot1_const(x, y):
                before = x.b
                y.b = 42
                mid = x.b
                y.b = None
                after = x.b
                y.b = "val_" + str(before)
                final = x.b
                return before, mid, after, final

            def swap_slot1_dyn(x, y, v):
                before = x.b
                y.b = v
                after = x.b
                return before, after

            for i in range(1200):
                b = Box(0, i)
                r0, r1, r2, r3 = swap_slot1_const(b, b)
                assert r0 == i, (i, r0)
                assert r1 == 42, (i, r1)
                assert r2 is None, (i, r2)
                assert r3 == f"val_{i}", (i, r3)

                b2 = Box(1, i)
                p, q = swap_slot1_dyn(b2, b2, i * 3 + 1)
                assert p == i and q == i * 3 + 1, (i, p, q)
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_pea_typed_close_bitmask_and_finalizer_drain(self):
        """P1-1: own.Close bitmask checks in PEA must handle typed close hints
        combined with _PyJIT_CLOSE_NODRAIN without dropping drain guards or
        leaking container type hints onto element closes."""
        code = """
            class Tracker:
                destroyed = 0
                def __del__(self):
                    Tracker.destroyed += 1

            def work(n, trigger_del):
                s = "abc_" + str(n)
                t = (n, n + 1)
                # Sunk temporary tuple/list alongside typed str/tuple closes
                pair = (s, t)
                lst = [Tracker() if trigger_del else n, s]
                a = pair[0]
                b = pair[1][1]
                k = len(lst)
                # Trigger close of lst holding Tracker while s/t have typed close hints
                lst = None
                return len(a) + b + k

            total = 0
            for i in range(1200):
                total += work(i, (i % 50) == 0)
            assert Tracker.destroyed == 24, Tracker.destroyed
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_pea_ob_size_rep_preservation(self):
        """P1-4: PEA folding of mem.Load64(obj, ob_size) preserves rep."""
        code = """
            def f_tuple(a, b, c):
                t = (a, b, c)
                n = len(t)
                if n == 3:
                    return t[0] + t[1] + t[2] + n
                return -1

            def f_list(a, b):
                xs = [a, b]
                n = len(xs)
                if n == 2:
                    return xs[0] + xs[1] + n
                return -1

            for i in range(1200):
                assert f_tuple(i, i + 1, i + 2) == 3 * i + 6
                assert f_list(i, i + 5) == 2 * i + 7
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_typed_close_freelist_tuples_and_unicode(self):
        """Verify typed close freelist stubs across 1/2/3-tuples, aliased elements,
        subclasses, short/medium ASCII strings, and finalizers."""
        code = """
            class MyTuple(tuple):
                pass

            class MyStr(str):
                pass

            class Fin:
                hits = 0
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    Fin.hits += 1

            def make_and_drop(i):
                o1 = [i]
                o2 = [i + 1]
                o3 = [i + 2]
                # 1-tuple, 2-tuple, 3-tuple with distinct & aliased objects
                t1 = (o1,)
                t2 = (o1, o2)
                t2_same = (o1, o1)
                t3 = (o1, o2, o3)
                t3_ab = (o1, o1, o2)
                t3_bc = (o1, o2, o2)
                t3_ac = (o1, o2, o1)
                t3_all = (o1, o1, o1)
                # 1/2/3-tuples with uncounted elements
                u1 = (i,)
                u2 = (i, i + 1)
                u3 = (i, i + 1, i + 2)
                # 1/2/3-tuples whose elements die with the tuple (refcnt == 1)
                d1 = (Fin(1),)
                d2 = (Fin(2), Fin(3))
                d3 = (Fin(4), Fin(5), Fin(6))
                # Short 48B (len <= 15) and 64B (len 16..31) ASCII strings
                s48 = "k" + str(i)
                s64 = "prefix_0123456789_" + str(i)
                sbig = "x" * 50 + str(i)
                res = (
                    t1[0][0] + t2[1][0] + t2_same[0][0]
                    + t3[2][0] + t3_ab[1][0] + t3_bc[2][0]
                    + t3_ac[2][0] + t3_all[2][0]
                    + u1[0] + u2[1] + u3[2]
                    + d1[0].v + d2[1].v + d3[2].v
                    + len(s48) + len(s64) + len(sbig)
                )
                return res

            for i in range(1000):
                _ = make_and_drop(i)
            assert Fin.hits == 6000, Fin.hits

            # Subclasses must not be mis-recycled into exact-type freelists
            for i in range(600):
                mt = MyTuple((i, i + 1))
                ms = MyStr("s" + str(i))
                assert type(mt) is MyTuple
                assert type(ms) is MyStr
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()
