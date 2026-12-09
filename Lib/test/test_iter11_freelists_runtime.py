import gc
import sys
import tracemalloc
import types
import unittest
import weakref

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


class TestIter11FreelistsAndRuntime(unittest.TestCase):
    def _assert_gc_verify_clean(self):
        if _testinternalcapi is not None and hasattr(_testinternalcapi, "gc_verify"):
            holes = _testinternalcapi.gc_verify()
            if holes is not None:
                self.assertEqual(holes, [])

    def test_getset_trampoline_fast_path(self):
        class MyComplex(complex):
            pass

        z = complex(3.5, -2.25)
        mz = MyComplex(1.0, 2.0)
        e = ValueError("a", "b")
        total = 0.0
        for _ in range(200):
            total += z.real + z.imag + mz.real + mz.imag
            self.assertEqual(e.args, ("a", "b"))
        self.assertAlmostEqual(total, 200 * (3.5 - 2.25 + 1.0 + 2.0))

    def test_dictiter_capture_unicode_and_general(self):
        for n in (0, 1, 2, 3, 4, 5, 8, 64, 500):
            du = {f"k{i}": i for i in range(n)}
            self.assertEqual(list(du.items()), [(f"k{i}", i) for i in range(n)])
            self.assertEqual(
                list(reversed(du.items())),
                [(f"k{i}", i) for i in range(n - 1, -1, -1)],
            )
            dg = {i: f"v{i}" for i in range(n)}
            self.assertEqual(list(dg.items()), [(i, f"v{i}") for i in range(n)])
            self.assertEqual(
                list(reversed(dg.keys())),
                list(range(n - 1, -1, -1)),
            )

    def test_function_freelist_lifecycle(self):
        refs = []
        for i in range(200):
            def make_fn(x):
                def inner(y=1, *, z=2):
                    """doc"""
                    return x + y + z
                return inner
            fn = make_fn(i)
            refs.append(weakref.ref(fn))
            self.assertEqual(fn(), i + 3)
            self.assertEqual(fn.__doc__, "doc")
            self.assertEqual(fn.__name__, "inner")
            self.assertEqual(fn.__defaults__, (1,))
            self.assertEqual(fn.__kwdefaults__, {"z": 2})
            fn.custom_attr = i
            self.assertEqual(fn.custom_attr, i)
            del fn

        gc.collect()
        self.assertTrue(all(r() is None for r in refs))
        self._assert_gc_verify_clean()

    def test_cfunction_non_gc_skip_and_cycle_safety(self):
        # Bound methods on non-GC objects (str, bytes, int) skip GC tracking
        # while still deallocating cleanly and reusing the freelist.
        s = "hello world"
        methods = [s.upper for _ in range(100)]
        for m in methods:
            self.assertEqual(m(), "HELLO WORLD")
            self.assertIsNone(m.__module__)
        if not hasattr(sys, "_is_gil_enabled") or sys._is_gil_enabled():
            self.assertFalse(gc.is_tracked(s.upper))
            self.assertFalse(gc.is_tracked((42).bit_length))
            self.assertFalse(gc.is_tracked(b"abc".hex))
        del methods

        # Bound method on a GC container participates in cycles and must be collected.
        class WeakList(list):
            pass

        lst = WeakList()
        m_gc = lst.append
        self.assertTrue(gc.is_tracked(m_gc))
        lst.append(m_gc)
        wr_lst = weakref.ref(lst)
        wr_m = weakref.ref(m_gc)
        del lst, m_gc
        gc.collect()
        self.assertIsNone(wr_lst())
        self.assertIsNone(wr_m())

        # Mutating __module__ on an initially-untracked CFunction must track it
        # so cycles through __module__ are collected.
        m_str = "abc".upper
        holder = [m_str]
        m_str.__module__ = holder
        self.assertTrue(gc.is_tracked(m_str))
        self.assertIs(m_str.__module__, holder)
        wr_m_str = weakref.ref(m_str)
        del holder, m_str
        gc.collect()
        self.assertIsNone(wr_m_str())

        # Deleting __module__ restores None.
        m2 = "xyz".lower
        m2.__module__ = "custom_mod"
        self.assertEqual(m2.__module__, "custom_mod")
        del m2.__module__
        self.assertIsNone(m2.__module__)

        self._assert_gc_verify_clean()

    def test_small_alloc_and_tracemalloc(self):
        tracemalloc.start()
        try:
            objs = []
            for sz in range(1, 200):
                objs.append(bytearray(sz))
                objs.append("x" * sz)
                objs.append([sz] * (sz % 7))
            snap = tracemalloc.take_snapshot()
            self.assertGreater(len(snap.traces), 0)
            del objs
        finally:
            tracemalloc.stop()
        gc.collect()
        self._assert_gc_verify_clean()

    def test_list_dealloc_unroll_and_order(self):
        class Tracked:
            def __init__(self, idx, log):
                self.idx = idx
                self.log = log

            def __del__(self):
                self.log.append(self.idx)

        class SubList(list):
            pass

        for cls in (list, SubList):
            for n in (0, 1, 2, 3, 4, 5, 12):
                log = []
                lst = cls([Tracked(i, log) for i in range(n)])
                del lst
                self.assertEqual(log, list(range(n - 1, -1, -1)))

        # Spilled embedded list (grow past inline cap 4, then shrink to 1/2/3).
        for final_n in (0, 1, 2, 3):
            log = []
            lst = [Tracked(i, log) for i in range(10)]
            del lst[final_n:]
            log.clear()
            del lst
            self.assertEqual(log, list(range(final_n - 1, -1, -1)))

    def test_dict_fast_hash_and_large_unicode_probing(self):
        # Exercise u8, u16 (<4096 and >=4096), and u32 unicode dicts.
        for size in (10, 500, 5000, 35000):
            keys = [f"node_{i:06d}" for i in range(size)]
            d = {k: i for i, k in enumerate(keys)}
            # Probe hits with identical keys
            for i in range(0, size, max(1, size // 200)):
                k = keys[i]
                self.assertEqual(d[k], i)
                self.assertEqual(d.get(k), i)
                self.assertIn(k, d)
            # Probe hits with non-identical equal keys
            for i in range(0, min(size, 50)):
                k_copy = "node_" + f"{i:06d}"
                self.assertEqual(d[k_copy], i)
                self.assertIn((k_copy, i), d.items())
            # Probe misses and deletions (dummies)
            self.assertNotIn("missing_key_xyz", d)
            self.assertIsNone(d.get("missing_key_xyz"))
            for i in range(0, min(size, 20)):
                self.assertEqual(d.pop(keys[i]), i)
            for i in range(0, min(size, 20)):
                self.assertNotIn(keys[i], d)
                self.assertEqual(d.setdefault(keys[i], i + 100), i + 100)
                self.assertEqual(d[keys[i]], i + 100)

        # Inline int keys and unhashable key error handling
        di = {i: i * 2 for i in range(64)}
        for i in range(64):
            self.assertEqual(di[i], i * 2)
            self.assertEqual(di.setdefault(i, -1), i * 2)
        del di[10]
        self.assertEqual(di.pop(11), 22)
        with self.assertRaises(TypeError):
            _ = di[[]]
        with self.assertRaises(TypeError):
            di.setdefault([], 1)
        with self.assertRaises(TypeError):
            di.pop([])
        with self.assertRaises(TypeError):
            del di[[]]

    def test_call_native_and_bind_dict_destinations(self):
        def target(a, /, b, c=10, *, d=20, **hints):
            return (a, b, c, d, sorted(hints.items()))

        # Interned parameter keys + interned **hints keys
        for _ in range(100):
            kw = {"b": 2, "d": 4, "extra_a": 1, "extra_b": 2}
            self.assertEqual(
                target(1, **kw),
                (1, 2, 10, 4, [("extra_a", 1), ("extra_b", 2)]),
            )

        # Non-interned equal string key matching parameter
        non_interned_c = "".join(["c"]) + ""
        self.assertEqual(
            target(1, b=2, **{non_interned_c: 99, "hint_" + str(1): 7}),
            (1, 2, 99, 20, [("hint_1", 7)]),
        )

        # Pos-only name goes to **hints when **kwargs is present.
        self.assertEqual(
            target(1, b=2, **{"a": 9}),
            (1, 2, 10, 20, [("a", 9)]),
        )

        # Duplicate / pos-only (no **kwargs) / unexpected keyword errors
        with self.assertRaises(TypeError):
            target(1, 2, **{"b": 3})

        def posonly_no_varkw(a, /, b=1):
            return a + b

        with self.assertRaises(TypeError):
            posonly_no_varkw(1, **{"a": 9})

        def no_varkw(x, y=1):
            return x + y

        with self.assertRaises(TypeError):
            no_varkw(1, **{"z": 2})

        # Split-table dict (instance __dict__) as **kwargs
        class Bag:
            def __init__(self):
                self.b = 5
                self.c = 6
                self.hint = 7

        bag = Bag()
        self.assertEqual(target(1, **bag.__dict__), (1, 5, 6, 20, [("hint", 7)]))

        # MethodType wrapping a native callable (exercises !has_self && PyMethod_Type)
        bound_native = types.MethodType(str.upper, "hello")
        self.assertEqual(bound_native(), "HELLO")
        with self.assertRaises(TypeError):
            types.MethodType(123, object())

        # Various native calls through _PyRop_CallNative
        fns = [len, str.upper, abs, "abc".replace]
        self.assertEqual(fns[0]([1, 2, 3]), 3)
        self.assertEqual(fns[1]("hi"), "HI")
        self.assertEqual(fns[2](-7), 7)
        self.assertEqual(fns[3]("b", "B"), "aBc")

    def test_ir_assemble_direct_and_except_and_delegation(self):
        # Small function without exceptions (direct _PyCodeIR assembly path)
        ns = {}
        exec("def f_simple(a, b, c):\n    return (a + b) * c\n", ns)
        self.assertEqual(ns["f_simple"](2, 3, 4), 20)

        # Function with try/except/finally (non-direct path)
        exec(
            "def f_exc(x):\n"
            "    try:\n"
            "        return 10 // x\n"
            "    except ZeroDivisionError:\n"
            "        return -1\n",
            ns,
        )
        self.assertEqual(ns["f_exc"](2), 5)
        self.assertEqual(ns["f_exc"](0), -1)

        # Large function (> 128 IR words)
        body = "\n".join(f"    x = x + {i}" for i in range(1, 150))
        exec(f"def f_large(x):\n{body}\n    return x\n", ns)
        self.assertEqual(ns["f_large"](0), sum(range(1, 150)))

        # Generator delegation loop (check_delegation_loops on direct IR)
        exec(
            "def inner(n):\n"
            "    for i in range(n):\n"
            "        yield i\n"
            "def outer(n):\n"
            "    yield from inner(n)\n",
            ns,
        )
        self.assertEqual(list(ns["outer"](5)), [0, 1, 2, 3, 4])

        # Generator expression (RESUME_AT_GEN_EXPR_START -> first_traceable)
        exec("def f_genexpr(n):\n    return sum(i * i for i in range(n))\n", ns)
        self.assertEqual(ns["f_genexpr"](10), sum(i * i for i in range(10)))


if __name__ == "__main__":
    unittest.main()
