"""Tests for P8A: polymorphic exact calls, Call.Generic PyMethod_Type in-place
push, MaterializeKwargs.Pending, CallEx/residual ops, and Span<O> builders.
"""

import ast
import gc
import sys
import textwrap
import unittest
import weakref

from test.support import import_helper, ir_dis as dis, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")


TRACE_PRELUDE = """
import gc
import sys
import weakref
import _testinternalcapi as t

t.trace_configure(-1, 0)

def probe(fn, *args, **kwargs):
    result = fn(*args, **kwargs)
    out = t.trace_compile_last()
    full = t.trace_compile_last(True)
    log = t.trace_last_log()
    return dict(
        result=result,
        status=log["status"],
        why=out["why"],
        instructions=out["instructions"],
        trace=out["trace"],
        full=full["trace"],
    )
"""


def run_trace_child(source):
    script = textwrap.dedent(TRACE_PRELUDE) + textwrap.dedent(source)
    res = script_helper.assert_python_ok(
        "-c", script,
        PYTHON_JIT="always", PYTHON_TRACE="always",
        __isolated=False,
    )
    return ast.literal_eval(res.out.decode().splitlines()[-1])


def adaptive_call_arms(fn):
    return [
        dis.declared_arm(w.arm)
        for w in dis.get_instructions(fn, adaptive=True)
        if w.arm.startswith("Call.")
    ]


class CallGenericPyMethodAndMegaTests(unittest.TestCase):
    def test_megamorphic_pymethod_in_place_deep_recursion(self):
        """Megamorphic Call.Generic pushing PyMethod_Type frames in-place
        must not consume C stack frames."""
        script = textwrap.dedent("""
            import sys
            sys.setrecursionlimit(5000)

            class Runner:
                def __init__(self, tag):
                    self.tag = tag
                def m0(self, n, cbs):
                    return 0 if n <= 0 else cbs[n % len(cbs)](n - 1, cbs)
                def m1(self, n, cbs):
                    return 0 if n <= 0 else cbs[n % len(cbs)](n - 1, cbs)
                def m2(self, n, cbs):
                    return 0 if n <= 0 else cbs[n % len(cbs)](n - 1, cbs)
                def m3(self, n, cbs):
                    return 0 if n <= 0 else cbs[n % len(cbs)](n - 1, cbs)
                def m4(self, n, cbs):
                    return 0 if n <= 0 else cbs[n % len(cbs)](n - 1, cbs)
                def m5(self, n, cbs):
                    return 0 if n <= 0 else cbs[n % len(cbs)](n - 1, cbs)

            r = Runner(1)
            cbs = [r.m0, r.m1, r.m2, r.m3, r.m4, r.m5]
            # Warm up into FB_MEGA, then recurse 2500 frames deep.
            for _ in range(50):
                assert cbs[0](12, cbs) == 0
            assert cbs[0](2500, cbs) == 0
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="on", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")

    def test_megamorphic_pymethod_exceptions_and_refcounts(self):
        class Holder:
            def __init__(self, v):
                self.v = v
            def f0(self, x): return self.v + x
            def f1(self, x): return self.v + x + 1
            def f2(self, x): return self.v + x + 2
            def f3(self, x): return self.v + x + 3
            def f4(self, x): return self.v + x + 4
            def f5(self, x):
                if x < 0:
                    raise ValueError("boom")
                return self.v + x + 5

        h = Holder(10)
        wr = weakref.ref(h)
        cbs = [h.f0, h.f1, h.f2, h.f3, h.f4, h.f5]
        total = 0
        for i in range(600):
            total += cbs[i % 6](i)
        with self.assertRaisesRegex(ValueError, "boom"):
            cbs[5](-1)
        del cbs, h
        gc.collect()
        self.assertIsNone(wr())


class CallPolyExactTests(unittest.TestCase):
    def _make_dispatch(self):
        ns = {}
        exec(textwrap.dedent("""
            def run(funcs, n):
                s = 0
                for i in range(n):
                    fn = funcs[i % len(funcs)]
                    s += fn(i)
                return s
        """), ns)
        return ns["run"]

    def test_poly_exact_activation_and_mega_transition(self):
        def f1(x): return x + 1
        def f2(x): return x + 2
        def f3(x): return x + 3
        def f4(x): return x + 4
        def f5(x): return x + 5

        script = textwrap.dedent("""
            from test.support import ir_dis as dis

            def f1(x): return x + 1
            def f2(x): return x + 2
            def f3(x): return x + 3
            def f4(x): return x + 4
            def f5(x): return x + 5

            def make_runner():
                ns = {}
                exec("def run(funcs, n):\\n"
                     "    s = 0\\n"
                     "    for i in range(n):\\n"
                     "        fn = funcs[i % len(funcs)]\\n"
                     "        s += fn(i)\\n"
                     "    return s\\n", ns)
                return ns["run"]

            out = {}
            for k, fs in [
                (1, [f1]),
                (2, [f1, f2]),
                (3, [f1, f2, f3]),
                (4, [f1, f2, f3, f4]),
                (5, [f1, f2, f3, f4, f5]),
            ]:
                r = make_runner()
                val = r(fs, 2000)
                expected = sum(i + (i % k) + 1 for i in range(2000))
                assert val == expected, (k, val, expected)
                calls = [
                    dis.declared_arm(w.arm)
                    for w in dis.get_instructions(r, adaptive=True)
                    if w.arm.startswith("Call.")
                ]
                out[k] = calls[-1]
            print(repr(out))
        """)
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="off", __isolated=False,
        )
        arms = ast.literal_eval(res.out.decode().strip())
        self.assertEqual(arms[1], "Call.Exact")
        self.assertEqual(arms[2], "Call.PolyExact")
        self.assertEqual(arms[3], "Call.PolyExact")
        self.assertEqual(arms[4], "Call.PolyExact")
        self.assertEqual(arms[5], "Call.Generic")

    def test_poly_bound_methods_and_mixed_targets(self):
        script = textwrap.dedent("""
            from test.support import ir_dis as dis

            class A:
                def __init__(self, k): self.k = k
                def f(self, x): return x + self.k
            class B:
                def __init__(self, k): self.k = k
                def f(self, x): return x * 2 + self.k
            class C:
                def __init__(self, k): self.k = k
                def f(self, x): return x + 3 + self.k
            class D:
                def __init__(self, k): self.k = k
                def f(self, x): return x + 4 + self.k
            class E:
                def __init__(self, k): self.k = k
                def f(self, x): return x + 5 + self.k

            def plain(x):
                return x + 10

            def make_runner():
                ns = {}
                exec("def run(cbs, n):\\n"
                     "    s = 0\\n"
                     "    for i in range(n):\\n"
                     "        cb = cbs[i % len(cbs)]\\n"
                     "        s += cb(i)\\n"
                     "    return s\\n", ns)
                return ns["run"]

            a, b, c, d, e = A(1), B(2), C(3), D(4), E(5)
            # 4 bound exact methods -> Call.PolyExact
            r4 = make_runner()
            cbs4 = [a.f, b.f, c.f, d.f]
            got4 = r4(cbs4, 1000)
            exp4 = sum(cbs4[i % 4](i) for i in range(1000))
            assert got4 == exp4
            arm4 = [dis.declared_arm(w.arm)
                    for w in dis.get_instructions(r4, adaptive=True)
                    if w.arm.startswith("Call.")][-1]

            # Mixed exact function + bound exact methods -> Call.PolyExact
            rmix = make_runner()
            cbs_mix = [plain, a.f, b.f, c.f]
            got_mix = rmix(cbs_mix, 1000)
            exp_mix = sum(cbs_mix[i % 4](i) for i in range(1000))
            assert got_mix == exp_mix
            arm_mix = [dis.declared_arm(w.arm)
                       for w in dis.get_instructions(rmix, adaptive=True)
                       if w.arm.startswith("Call.")][-1]

            # 5 bound exact methods -> Call.Generic
            r5 = make_runner()
            cbs5 = [a.f, b.f, c.f, d.f, e.f]
            got5 = r5(cbs5, 1000)
            exp5 = sum(cbs5[i % 5](i) for i in range(1000))
            assert got5 == exp5
            arm5 = [dis.declared_arm(w.arm)
                    for w in dis.get_instructions(r5, adaptive=True)
                    if w.arm.startswith("Call.")][-1]

            print(repr((arm4, arm_mix, arm5)))
        """)
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="off", __isolated=False,
        )
        arm4, arm_mix, arm5 = ast.literal_eval(res.out.decode().strip())
        self.assertEqual(arm4, "Call.PolyExact")
        self.assertEqual(arm_mix, "Call.PolyExact")
        self.assertEqual(arm5, "Call.Generic")

    def test_poly_exact_weakref_and_code_mutation(self):
        class Obj:
            def m(self, x): return x + 1
            def n(self, x): return x + 2

        o = Obj()
        m = o.m
        n = o.n
        r = self._make_dispatch()
        # Warm into Call.PolyExact
        self.assertEqual(r([m, n], 500), sum(i + 1 + (i & 1) for i in range(500)))
        # Attach a weakref to m so Call.PolyExact misses and falls back safely
        wr = weakref.ref(m)
        self.assertEqual(r([m, n], 200), sum(i + 1 + (i & 1) for i in range(200)))
        self.assertIs(wr(), m)

        # Mutate __code__ on one function in a Call.PolyExact site
        def g1(x): return x + 1
        def g2(x): return x + 2
        def g1_new(x): return x + 100

        r2 = self._make_dispatch()
        self.assertEqual(r2([g1, g2], 500), sum(i + 1 + (i & 1) for i in range(500)))
        g1.__code__ = g1_new.__code__
        self.assertEqual(
            r2([g1, g2], 200),
            sum((i + 100 if (i & 1) == 0 else i + 2) for i in range(200)),
        )

    def test_poly_exact_inlines_in_trace(self):
        data = run_trace_child("""
            def f1(x): return x + 1
            def f2(x): return x + 2
            def f3(x): return x + 3

            def loop(funcs, n):
                s = 0
                for i in range(n):
                    fn = funcs[i % len(funcs)]
                    s += fn(i)
                return s

            # Warm up to Call.PolyExact on one target first? Even better, alternate
            # and verify trace compilation succeeds cleanly.
            res = probe(loop, [f1, f2, f3], 300)
            exp = sum(i + (i % 3) + 1 for i in range(300))
            assert res["result"] == exp, (res["result"], exp)
            print(repr(dict(why=res["why"], instructions=res["instructions"])))
        """)
        self.assertEqual(data["why"], "")
        self.assertGreater(data["instructions"], 0)


class MaterializeKwargsAndCallExTests(unittest.TestCase):
    def test_materialize_kwargs_pending_compiles(self):
        data = run_trace_child("""
            def kw_loop(n, **kw):
                s = 0
                for i in range(n):
                    s += i + len(kw)
                return s

            res = probe(kw_loop, 50, a=1, b=2)
            assert res["result"] == sum(i + 2 for i in range(50))
            print(repr(dict(why=res["why"], instructions=res["instructions"])))
        """)
        self.assertEqual(data["why"], "")
        self.assertGreater(data["instructions"], 0)

    def test_materialize_kwargs_inside_loop_callee(self):
        data = run_trace_child("""
            def take_kw(x, **kw):
                return x + len(kw)

            def caller(n):
                s = 0
                for i in range(n):
                    s += take_kw(i, k=1)
                return s

            res = probe(caller, 60)
            assert res["result"] == sum(i + 1 for i in range(60))
            print(repr(dict(why=res["why"], instructions=res["instructions"])))
        """)
        self.assertEqual(data["why"], "")
        self.assertGreater(data["instructions"], 0)

    def test_callex_py_and_nonpy_compile_in_trace(self):
        data = run_trace_child("""
            def target(a, b, c=0):
                return a + b + c

            def loop_py_star(n):
                s = 0
                for i in range(n):
                    args = (i, 2)
                    s += target(*args)
                return s

            def loop_py_starkw(n):
                s = 0
                for i in range(n):
                    args = (i, 2)
                    kw = {"c": 3}
                    s += target(*args, **kw)
                return s

            def loop_nonpy_star(n):
                s = 0
                for i in range(n):
                    args = (i, 3)
                    s += max(*args)
                return s

            r1 = probe(loop_py_star, 50)
            assert r1["result"] == sum(i + 2 for i in range(50))
            r2 = probe(loop_py_starkw, 50)
            assert r2["result"] == sum(i + 5 for i in range(50))
            r3 = probe(loop_nonpy_star, 50)
            assert r3["result"] == sum(max(i, 3) for i in range(50))
            print(repr((r1["why"], r2["why"], r3["why"])))
        """)
        self.assertEqual(data, ("", "", ""))

    def test_callex_exceptions_and_refcounts(self):
        data = run_trace_child("""
            class Token:
                pass

            def target(a, b):
                if a == 25:
                    raise RuntimeError("stop")
                return a + b

            def run_exc():
                tok = Token()
                wr = weakref.ref(tok)
                try:
                    for i in range(40):
                        args = (i, 1)
                        target(*args)
                except RuntimeError:
                    pass
                del tok
                gc.collect()
                return wr() is None

            print(repr(run_exc()))
        """)
        self.assertTrue(data)

    def test_residual_property_and_getitem_compile(self):
        data = run_trace_child("""
            class Box:
                def __init__(self, v):
                    self._v = v
                @property
                def val(self):
                    return self._v + 1
                def __getitem__(self, k):
                    return self._v + k

            def loop_prop(b, n):
                s = 0
                for i in range(n):
                    s += b.val
                return s

            def loop_item(b, n):
                s = 0
                for i in range(n):
                    s += b[i]
                return s

            b = Box(5)
            rp = probe(loop_prop, b, 40)
            assert rp["result"] == 40 * 6, rp["result"]
            ri = probe(loop_item, b, 40)
            assert ri["result"] == sum(5 + i for i in range(40)), ri["result"]
            print(repr((rp["why"], ri["why"])))
        """)
        self.assertEqual(data, ("", ""))


class TraceSpanBuildTests(unittest.TestCase):
    def test_build_list_map_set_join_slice_compile(self):
        data = run_trace_child("""
            def loop_list(n):
                s = 0
                for i in range(n):
                    xs = [i, i + 1, i + 2, i + 3]
                    s += xs[0] + xs[3]
                return s

            def loop_map(n):
                s = 0
                for i in range(n):
                    d = {"a": i, "b": i + 1, "c": i + 2}
                    s += d["a"] + d["c"]
                return s

            def loop_set(n):
                s = 0
                for i in range(n):
                    st = {i, i + 1, i + 2}
                    s += len(st)
                return s

            def loop_join(n):
                s = 0
                for i in range(n):
                    txt = f"v={i}:{i+1}"
                    s += len(txt)
                return s

            def loop_slice(n):
                data = list(range(20))
                s = 0
                for i in range(n):
                    a = i % 5
                    b = a + 4
                    st = 1 + (i % 2)
                    s += len(data[a:b:st])
                return s

            rl = probe(loop_list, 50)
            assert rl["result"] == sum(2 * i + 3 for i in range(50))
            rm = probe(loop_map, 50)
            assert rm["result"] == sum(2 * i + 2 for i in range(50))
            rs = probe(loop_set, 50)
            assert rs["result"] == 150
            rj = probe(loop_join, 50)
            assert rj["result"] == sum(len(f"v={i}:{i+1}") for i in range(50))
            rsl = probe(loop_slice, 50)
            assert rsl["result"] == sum(len(list(range(20))[i%5:(i%5)+4:1+(i%2)]) for i in range(50))
            print(repr((
                rl["why"], "obj.BuildList" in rl["full"],
                rm["why"], "obj.BuildMap" in rm["full"],
                rs["why"], "obj.BuildSet" in rs["full"],
                rj["why"], "obj.JoinText" in rj["full"],
                rsl["why"], "obj.SliceFromParts" in rsl["full"],
            )))
        """)
        self.assertEqual(data, (
            "", True,
            "", True,
            "", True,
            "", True,
            "", True,
        ))

    def test_span_build_refcounts_and_finalizers(self):
        data = run_trace_child("""
            freed = 0

            class Item:
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    global freed
                    freed += 1

            def run_rc(n):
                tot = 0
                for i in range(n):
                    a = Item(i)
                    b = Item(i + 1)
                    lst = [a, b]
                    d = {"x": a, "y": b}
                    s = f"{a.v}-{b.v}"
                    tot += len(lst) + len(d) + len(s)
                return tot

            res = run_rc(80)
            gc.collect()
            print(repr((res > 0, freed)))
        """)
        self.assertEqual(data, (True, 160))

    def test_span_build_map_exception_and_disturbed_locals(self):
        data = run_trace_child("""
            class BadKey:
                def __init__(self, fail_at):
                    self.fail_at = fail_at
                def __hash__(self):
                    if self.fail_at:
                        raise TypeError("bad hash")
                    return 42

            class DisturbingKey:
                def __hash__(self):
                    f = sys._getframe(1)
                    # Reading f_locals forces a disturbed-frame exit on Build.Map
                    _ = f.f_locals
                    return 7
                def __eq__(self, other):
                    return isinstance(other, DisturbingKey)

            def loop_disturb(n):
                k = DisturbingKey()
                s = 0
                for i in range(n):
                    d = {k: i, "z": i + 1}
                    s += d["z"]
                return s

            r_disturb = loop_disturb(40)
            assert r_disturb == sum(i + 1 for i in range(40))

            # Unhashable / failing __hash__ mid-loop must raise cleanly without leaking
            freed = 0
            class Tracked:
                def __del__(self):
                    global freed
                    freed += 1

            def run_bad():
                caught = 0
                for i in range(30):
                    k = BadKey(i == 20)
                    v = Tracked()
                    try:
                        d = {k: v}
                    except TypeError:
                        caught += 1
                return caught

            caught = run_bad()
            gc.collect()
            print(repr((r_disturb, caught, freed)))
        """)
        self.assertEqual(data, (sum(i + 1 for i in range(40)), 1, 30))

    def test_foriter_generic_c_iterator_and_indexed_guard(self):
        data = run_trace_child("""
            import itertools

            def perm_loop():
                s = 0
                for p in itertools.permutations(range(6), 4):
                    s += p[0] + p[3]
                return s

            def str_loop(text):
                s = 0
                for ch in text:
                    s += ord(ch)
                return s

            rp = probe(perm_loop)
            assert rp["result"] == 1800
            assert perm_loop() == 1800

            text = "abcdefgh" * 20
            rs = probe(str_loop, text)
            assert rs["result"] == sum(ord(c) for c in text)
            assert str_loop(text) == sum(ord(c) for c in text)
            print(repr((rp["why"], rs["why"])))
        """)
        self.assertEqual(data, ("", ""))

    def test_super_method_builtin_in_trace_and_error_continuation(self):
        data = run_trace_child("""
            class Base(dict):
                pass

            class Scope(Base):
                def lookup(self, key, default=None):
                    return super().get(key, default)

            def run_super(sc, keys):
                tot = 0
                for k in keys:
                    tot += sc.lookup(k, 1)
                return tot

            sc = Scope(a=10, b=20)
            keys = ["a", "b", "c"] * 30
            rs = probe(run_super, sc, keys)
            assert rs["result"] == 30 * 31
            assert run_super(sc, keys) == 30 * 31

            class Base2:
                def f(self, x):
                    return x + 1

            class Sub2(Base2):
                def g(self, x):
                    res = super().f(x)
                    return res + (0 if self is not None else 1)

            def run_raise(obj, n):
                tot = 0
                for i in range(n):
                    tot += obj.g(i)
                return tot

            sub = Sub2()
            rr = probe(run_raise, sub, 50)
            assert rr["result"] == sum(range(1, 51))
            assert run_raise(sub, 50) == sum(range(1, 51))

            del Base2.f
            caught = False
            try:
                run_raise(sub, 5)
            except AttributeError:
                caught = True
            print(repr((rs["why"], rr["why"], caught)))
        """)
        self.assertEqual(data, ("", "", True))

    def test_cell_store_set_in_trace_and_refcounts(self):
        data = run_trace_child("""
            freed = 0
            class Box:
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    global freed
                    freed += 1

            def cell_loop(n):
                def reader():
                    return x.v
                for i in range(n):
                    x = Box(i)
                return reader()

            rc = probe(cell_loop, 40)
            assert rc["result"] == 39
            assert cell_loop(40) == 39
            gc.collect()
            print(repr((rc["why"], freed)))
        """)
        self.assertEqual(data, ("", 80))

    def test_getitem_generic_bytes_slice_in_trace(self):
        data = run_trace_child("""
            def slice_bytes(b, n):
                tot = 0
                sl = slice(1, 5)
                for _ in range(n):
                    tot += len(b[sl])
                return tot

            rb = probe(slice_bytes, b"abcdefgh", 40)
            assert rb["result"] == 160
            assert slice_bytes(b"abcdefgh", 40) == 160
            print(repr(rb["why"]))
        """)
        self.assertEqual(data, "")


if __name__ == "__main__":
    unittest.main()
