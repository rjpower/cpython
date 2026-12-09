"""Regression tests for PyJIT C/runtime fast paths."""

from collections import deque
import ctypes
import functools
import gc
import sys
import unittest


class StrSub(str):
    pass


class CustomDeque(deque):
    def __iter__(self):
        for item in super().__iter__():
            yield item.upper()


class DequeJoinFastPathTests(unittest.TestCase):
    def test_empty_and_singleton_deques(self):
        self.assertEqual("".join(deque()), "")
        self.assertEqual(",".join(deque()), "")
        self.assertEqual("--".join(deque()), "")
        self.assertEqual("\u00e9".join(deque()), "")
        self.assertEqual(StrSub(",").join(deque()), "")

        s = "hello"
        res = ",".join(deque([s]))
        self.assertEqual(res, "hello")
        self.assertIs(type(res), str)

        sub = StrSub("world")
        res_sub = ",".join(deque([sub]))
        self.assertEqual(res_sub, "world")
        self.assertIs(type(res_sub), str)

        res_u = ",".join(deque(["caf\u00e9"]))
        self.assertEqual(res_u, "caf\u00e9")

        with self.assertRaises(TypeError):
            ",".join(deque([123]))

    def test_multi_block_and_rotated_deques(self):
        for sep in ("", ",", "::", " | "):
            parts = [f"item{i}" if i % 5 else "" for i in range(200)]
            d = deque(parts)
            d.rotate(37)
            expected = sep.join(list(d))
            self.assertEqual(sep.join(d), expected)

            d2 = deque(parts[:15])
            d2.popleft()
            d2.popleft()
            d2.append("tail_longer_than_16_chars_0123456789")
            self.assertEqual(sep.join(d2), sep.join(list(d2)))

    def test_all_empty_strings(self):
        d = deque(["", "", "", ""])
        self.assertEqual("".join(d), "")
        self.assertEqual(",".join(d), ",,,")

    def test_fallback_on_non_ascii_subclass_and_non_str(self):
        d_unicode = deque(["ascii", "caf\u00e9", "end"])
        self.assertEqual("-".join(d_unicode), "ascii-caf\u00e9-end")
        self.assertEqual("\u2014".join(deque(["a", "b", "c"])), "a\u2014b\u2014c")

        d_sub = deque(["a", StrSub("b"), "c"])
        self.assertEqual(",".join(d_sub), "a,b,c")
        self.assertIs(type(",".join(d_sub)), str)

        d_bad = deque(["a", "b", 42])
        with self.assertRaises(TypeError):
            ",".join(d_bad)

    def test_deque_subclass_respects_custom_iter(self):
        cd = CustomDeque(["a", "b", "c"])
        self.assertEqual(",".join(cd), "A,B,C")
        self.assertEqual("".join(CustomDeque(["x"])), "X")
        self.assertEqual("".join(CustomDeque()), "")

    def test_capi_unicode_join_separator_validation(self):
        py_join_null = ctypes.pythonapi.PyUnicode_Join
        py_join_null.argtypes = [ctypes.c_void_p, ctypes.py_object]
        py_join_null.restype = ctypes.py_object

        # NULL separator defaults to space in C-API PyUnicode_Join
        self.assertEqual(py_join_null(None, deque(["a", "b", "c"])), "a b c")
        self.assertEqual(py_join_null(None, deque(["solo"])), "solo")
        self.assertEqual(py_join_null(None, deque()), "")

        # Non-str separator must fall back to CPython's standard handling
        py_join_obj = ctypes.pythonapi.PyUnicode_Join
        py_join_obj.argtypes = [ctypes.py_object, ctypes.py_object]
        py_join_obj.restype = ctypes.py_object

        bad_sep = object()
        with self.assertRaises(TypeError):
            py_join_obj(bad_sep, deque(["a", "b"]))
        self.assertEqual(py_join_obj(bad_sep, deque()), "")
        self.assertEqual(py_join_obj(bad_sep, deque(["solo"])), "solo")
        # Same check for list/tuple fast paths
        with self.assertRaises(TypeError):
            py_join_obj(bad_sep, ["a", "b"])
        self.assertEqual(py_join_obj(bad_sep, []), "")
        self.assertEqual(py_join_obj(bad_sep, ("solo",)), "solo")


class VectorCallJitDirectTests(unittest.TestCase):
    def test_vectorcall_c_to_jit_arities_and_consts(self):
        def f0():
            return 42

        def f1_odd_const(x):
            return x + 17

        def f2_even_const(x, y):
            return (x + 1) * (y + 2)

        def f3(a, b, c):
            return a + b + c

        def f4(a, b, c, d):
            return a * b + c * d

        for _ in range(200):
            self.assertEqual(f0(), 42)
            self.assertEqual(f1_odd_const(3), 20)
            self.assertEqual(f2_even_const(2, 3), 15)
            self.assertEqual(f3(1, 2, 3), 6)
            self.assertEqual(f4(2, 3, 4, 5), 26)

        self.assertEqual(list(map(f1_odd_const, range(20))), [i + 17 for i in range(20)])
        self.assertEqual(
            list(map(f2_even_const, range(10), range(10))),
            [(i + 1) * (i + 2) for i in range(10)],
        )
        self.assertEqual(
            list(map(f3, range(10), range(10), range(10))),
            [3 * i for i in range(10)],
        )
        self.assertEqual(
            list(map(f4, range(10), range(10), range(10), range(10))),
            [2 * i * i for i in range(10)],
        )
        self.assertEqual(functools.reduce(f2_even_const, [1, 2, 3]), 45)

    def test_vectorcall_jit_direct_exception_and_recursion(self):
        def boom(x):
            if x == 15:
                raise ValueError("boom")
            return x + 1

        for _ in range(100):
            boom(0)
        with self.assertRaises(ValueError):
            list(map(boom, range(20)))

        def rec(n):
            if n <= 0:
                return 0
            return list(map(rec, (n - 1,)))[0] + 1

        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(80)
            with self.assertRaises(RecursionError):
                rec(200)
        finally:
            sys.setrecursionlimit(old_limit)


class DeallocAndFastPathTests(unittest.TestCase):
    def test_deep_nested_container_trashcan_dealloc(self):
        # Exercises deep GC dealloc unwinding and trashcan deposit/drain.
        node = []
        for _ in range(50000):
            node = [node]
        del node
        gc.collect()

        d = {}
        for _ in range(20000):
            d = {"next": d}
        del d
        gc.collect()

    def test_unicode_dealloc_paths(self):
        # Short ASCII (freelist), long ASCII (> 32B direct free), non-ASCII,
        # mortal interned, and str subclass.
        for i in range(200):
            _ = f"s{i}"
            _ = "x" * (40 + (i % 64))
            _ = f"caf\u00e9_{i}"
            _ = StrSub(f"sub_{i}")
            _ = sys.intern(f"mortal_intern_{i}_{'z' * 20}")
        gc.collect()

    def test_member_and_getset_descriptors(self):
        s = slice(1, 10, 2)
        self.assertEqual((s.start, s.stop, s.step), (1, 10, 2))
        r = range(3, 15, 3)
        self.assertEqual((r.start, r.stop, r.step), (3, 15, 3))

        class Box:
            __slots__ = ("a", "b")

            def __init__(self, a):
                self.a = a

            def method(self):
                return self.a

        b = Box(7)
        self.assertEqual(b.a, 7)
        self.assertIs(b.__class__, Box)
        self.assertEqual(b.method(), 7)
        self.assertEqual(getattr(b, "b", "missing"), "missing")
        with self.assertRaises(AttributeError):
            _ = b.b

    def test_call_bind_dict_destinations(self):
        def target(a, b=2, *, c=3, **kw):
            return (a, b, c, kw)

        def only_varkw(**kw):
            return kw

        # Combined unicode dict with deletions & non-interned key
        kw = {"b": 20, "drop": 99, "extra": 40}
        del kw["drop"]
        non_interned_c = "".join(["c"])
        kw[non_interned_c] = 30
        self.assertEqual(target(*(1,), **kw), (1, 20, 30, {"extra": 40}))
        self.assertEqual(only_varkw(**kw), {"b": 20, "c": 30, "extra": 40})

        # Split-table instance __dict__ passed as **kwargs
        class Holder:
            def __init__(self):
                self.b = 22
                self.c = 33

        h = Holder()
        self.assertEqual(target(*(1,), **h.__dict__), (1, 22, 33, {}))

        # Error cases must preserve TypeError semantics
        with self.assertRaises(TypeError):
            target(*(1,), **{"a": 9})
        with self.assertRaises(TypeError):
            target(*(1,), **{1: "bad_key"})

        def no_varkw(a, b=2):
            return a + b

        with self.assertRaises(TypeError):
            no_varkw(*(1,), **{"unexpected": 5})

    def test_large_dict_iter_and_general_key_lookup(self):
        d = {f"k{i}": i for i in range(500)}
        for i in range(0, 500, 7):
            del d[f"k{i}"]
        self.assertEqual(list(d.keys()), [k for k in d])
        self.assertEqual(list(reversed(d.keys())), list(d.keys())[::-1])
        self.assertEqual(list(d.items()), [(k, d[k]) for k in d])

        # General-key dict with non-interned Unicode lookup
        gd = {1: "one", "alpha": "first", (2, 3): "tuple"}
        for _ in range(50):
            probe = "".join(["al", "pha"])
            self.assertEqual(gd[probe], "first")
            self.assertIn(probe, gd)


if __name__ == "__main__":
    unittest.main()
