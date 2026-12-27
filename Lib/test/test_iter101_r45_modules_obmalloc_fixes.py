"""Regression tests for Round-45 Modules/ & Objects/ bug fixes (Iter 101, Track 101B):
- functools.partial and operator.methodcaller forwarding non-str **kwargs to
  dict, frozendict, and METH_VARARGS|METH_KEYWORDS method descriptors matching
  upstream CPython (R45-O03)
- functools._lru_cache_wrapper routing non-str **kwargs through lru_cache_call
  so misses increment and key hashing runs before callee validation across all
  maxsize modes (R45-O04)
- _tkinter tkapp.call() releasing owned single-tuple ref when trace callback
  raises (R45-O07)
- Objects/obmalloc.c py_mimalloc_print_stats() walking PyJIT per-tstate mimalloc
  heaps so sys._debugmallocstats() reflects live allocations (R45-O09)
"""

import functools
import operator
import os
import re
import subprocess
import sys
import unittest


class TestPartialAndMethodcallerNonStrKwargs(unittest.TestCase):
    def test_partial_dict_non_str_kwargs(self):
        p = functools.partial(dict, **{1: 2})
        self.assertEqual(p(), {1: 2})
        self.assertEqual(p(a=3), {1: 2, "a": 3})
        self.assertEqual(p(**{"a": 3}), {1: 2, "a": 3})
        self.assertEqual(p({"x": 9}), {"x": 9, 1: 2})

        # Hot loop to exercise Method & Trace JIT
        for _ in range(60):
            self.assertEqual(p(), {1: 2})

        # Placeholder + non-str kwargs (non-trailing placeholder)
        p_ph = functools.partial(str.format, functools.Placeholder, 1, **{1: 2})
        self.assertEqual(p_ph("{}"), "1")

        # Overlapping key merge preserves partial key order
        p_merge = functools.partial(dict, a=1, **{2: 3})
        res = p_merge(a=4, b=5)
        self.assertEqual(res, {"a": 4, 2: 3, "b": 5})
        self.assertEqual(list(res.keys()), ["a", 2, "b"])

        # Too many positional args still raises TypeError
        with self.assertRaises(TypeError):
            p(1, 2)

        # Mutated partial.keywords with non-str key
        p_mut = functools.partial(dict)
        p_mut.keywords[1] = 2
        self.assertEqual(p_mut(), {1: 2})
        self.assertEqual(p_mut(a=3), {1: 2, "a": 3})

    def test_partial_frozendict_and_method_descr_non_str_kwargs(self):
        pf = functools.partial(frozendict, **{1: 2})
        self.assertEqual(pf(), frozendict({1: 2}))
        self.assertEqual(pf(a=3), frozendict({1: 2, "a": 3}))
        self.assertEqual(pf({"x": 9}), frozendict({"x": 9, 1: 2}))
        with self.assertRaises(TypeError):
            pf(1, 2)

        pfmt = functools.partial(str.format, "{}", 1, **{1: 2})
        self.assertEqual(pfmt(), "1")
        with self.assertRaises(TypeError):
            functools.partial(str.format, **{1: 2})()

    def test_direct_and_subclass_dict_non_str_kwargs_still_reject(self):
        with self.assertRaises(TypeError):
            dict(**{1: 2})
        with self.assertRaises(TypeError):
            frozendict(**{1: 2})
        with self.assertRaises(TypeError):
            functools.partial(dict)(**{1: 2})
        with self.assertRaises(TypeError):
            functools.partial.__call__(functools.partial(dict, **{1: 2}))

        class SubDict(dict):
            pass

        with self.assertRaises(TypeError):
            functools.partial(SubDict, **{1: 2})()
        with self.assertRaises(TypeError):
            functools.partial(dict.update, {}, **{1: 2})()

    def test_methodcaller_dict_frozendict_and_descr_non_str_kwargs(self):
        class SubDict(dict):
            pass

        class C:
            make = dict
            fmake = frozendict
            sub = SubDict
            fmt = staticmethod(str.format)

            def py(self, **kw):
                return kw

        c = C()
        mc = operator.methodcaller("make", **{1: 2})
        self.assertEqual(mc(c), {1: 2})
        for _ in range(60):
            self.assertEqual(mc(c), {1: 2})

        self.assertEqual(
            operator.methodcaller("make", {"x": 9}, **{1: 2})(c),
            {"x": 9, 1: 2},
        )
        self.assertEqual(
            operator.methodcaller("fmake", **{1: 2})(c),
            frozendict({1: 2}),
        )
        self.assertEqual(
            operator.methodcaller("fmt", "{}", 1, **{1: 2})(c),
            "1",
        )
        self.assertEqual(
            operator.methodcaller("format", 1, **{1: 2})("{}"),
            "1",
        )

        with self.assertRaises(TypeError):
            operator.methodcaller("sub", **{1: 2})(c)
        with self.assertRaises(TypeError):
            operator.methodcaller("py", **{1: 2})(c)
        with self.assertRaises(TypeError):
            operator.methodcaller("update", **{1: 2})({})


class TestLruCacheNonStrKwargsSemantics(unittest.TestCase):
    def test_misses_increment_and_unhashable_key_checked_first(self):
        for maxsize in (0, None, 8, 128):
            for typed in (False, True):
                with self.subTest(maxsize=maxsize, typed=typed):
                    @functools.lru_cache(maxsize=maxsize, typed=typed)
                    def cf(*a, **kw):
                        return kw

                    with self.assertRaises(TypeError):
                        cf(**{1: 2})
                    self.assertEqual(cf.cache_info().misses, 1)

                    with self.assertRaises(TypeError) as cm:
                        cf([], **{1: 2})
                    if maxsize == 0:
                        self.assertEqual(cf.cache_info().misses, 2)
                    else:
                        self.assertIn("unhashable", str(cm.exception))
                        self.assertEqual(cf.cache_info().misses, 1)

    def test_lru_cache_partial_bound_method_and_dict(self):
        @functools.lru_cache(maxsize=8)
        def cf(*a, **kw):
            return kw

        with self.assertRaises(TypeError):
            functools.partial(cf, **{1: 2})()
        self.assertEqual(cf.cache_info().misses, 1)

        fdict = functools.lru_cache(maxsize=8)(dict)
        with self.assertRaises(TypeError):
            fdict(**{1: 2})
        self.assertEqual(fdict.cache_info().misses, 1)

        class A:
            @functools.lru_cache(maxsize=8)
            def m(self, *a, **kw):
                return kw

        with self.assertRaises(TypeError):
            A().m(**{1: 2})
        self.assertEqual(A.m.cache_info().misses, 0)

    def test_lru_cache_tp_call_callable_and_hot_fast_path(self):
        for maxsize in (0, None, 128):
            f = functools.lru_cache(maxsize=maxsize)("{}".format)
            self.assertEqual(f(1, **{1: 2}), "1")
            self.assertEqual(f(1, **{1: 2}), "1")

        @functools.lru_cache(maxsize=32)
        def fib(n, scale=1):
            return n * scale

        total = 0
        for i in range(60):
            total += fib(i % 10, scale=2)
        self.assertEqual(total, sum((i % 10) * 2 for i in range(60)))
        self.assertEqual(fib.cache_info().misses, 10)
        self.assertEqual(fib.cache_info().hits, 50)


class TestTkinterTraceRefcount(unittest.TestCase):
    def test_tkapp_call_single_tuple_trace_exception_no_refleak(self):
        try:
            import tkinter
        except ImportError:
            self.skipTest("tkinter not available")

        tk = tkinter.Tcl().tk

        def boom(*args):
            raise RuntimeError("trace")

        cmd = tuple(["set", "x", "1"])
        before = sys.getrefcount(cmd)

        tk.settrace(boom)
        try:
            for _ in range(500):
                with self.assertRaises(RuntimeError):
                    tk.call(cmd)
        finally:
            tk.settrace(None)

        self.assertEqual(sys.getrefcount(cmd) - before, 0)


class TestMimallocDebugMallocStats(unittest.TestCase):
    def test_debugmallocstats_counts_live_mimalloc_allocations(self):
        child = (
            "import sys\n"
            "sys._debugmallocstats()\n"
            "before = sys.getallocatedblocks()\n"
            "keep = [object() for _ in range(200_000)]\n"
            "print(sys.getallocatedblocks() - before)\n"
            "sys._debugmallocstats()\n"
        )
        env = os.environ.copy()
        env["PYTHONMALLOC"] = "mimalloc"
        p = subprocess.run(
            [sys.executable, "-c", child],
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        blocks = [int(n) for n in re.findall(r"Allocated Blocks:\s*(\d+)", p.stderr)]
        self.assertEqual(len(blocks), 2, p.stderr)
        g_blocks = int(p.stdout.strip())
        g_stats = blocks[1] - blocks[0]
        self.assertGreater(g_blocks, 150_000)
        self.assertGreater(g_stats, 150_000)


if __name__ == "__main__":
    unittest.main()
