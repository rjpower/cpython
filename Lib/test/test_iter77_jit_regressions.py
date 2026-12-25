"""Regression tests for Iter 77 Method-JIT, Trace-JIT, and Call-Specialization fixes."""

import itertools
import sys
import unittest
import warnings
from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")
try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


class Iter77JitRegressionTests(unittest.TestCase):

    def test_pea_returned_callee_frame_oom_no_overdecref(self):
        # R26-06: root-frame PEA OOM must not rebuild a returned inlined callee's
        # dead frame (which would over-decref the callee function).
        def make_tuple(a, b, c):
            return (a, b, c)

        def make_list(a, b, c):
            return [a, b, c]

        def use_tuple(a, b, c):
            t = make_tuple(a, b, c)
            return t[0] + t[1] + t[2]

        def use_list(a, b, c):
            lst = make_list(a, b, c)
            return lst[0] + lst[1] + lst[2]

        keep = [make_tuple, make_list] * 200
        for _ in range(5000):
            self.assertEqual(use_tuple(10, 20, 30), 60)
            self.assertEqual(use_list(10, 20, 30), 60)

        for callee, caller in ((make_tuple, use_tuple), (make_list, use_list)):
            before = sys.getrefcount(callee)
            for rep in range(4):
                for k in range(8):
                    hold = [(i, rep, k) for i in range(1000)]
                    _testcapi.set_nomemory(k, k + 1)
                    try:
                        caller(1.5, 2.5, 3.5)
                    except MemoryError:
                        pass
                    finally:
                        _testcapi.remove_mem_hooks()
                    del hold
            after = sys.getrefcount(callee)
            self.assertEqual(after, before, f"callee {callee.__name__} refcount drifted")
        del keep

    def test_pea_cross_frame_oom_no_impossible_traceback(self):
        # R26-03: deferred materialization OOM across a live inlined callee exit
        # must never expose the callee active while caller's object/locals are absent.
        class Box:
            __slots__ = ("a", "b")

            def __init__(self, a, b):
                self.a = a
                self.b = b

        def helper(z, m):
            u = (z, z)
            return u[0] + m

        def f_tuple(x, y, z):
            t = (x, y)
            made = 999
            s = helper(z, made)
            return t[0] + t[1] + s + made

        def f_inst(x, y, z):
            b = Box(x, y)
            made = 999
            s = helper(z, made)
            return b.a + b.b + s + made

        for _ in range(4000):
            self.assertEqual(f_tuple(10, 20, 1), 2029)
            self.assertEqual(f_inst(10, 20, 1), 2029)

        for name, fn, vname in (("f_tuple", f_tuple, "t"), ("f_inst", f_inst, "b")):
            for k in range(8):
                hold = [(i, k) for i in range(1000)]
                _testcapi.set_nomemory(k, k + 1)
                try:
                    fn(10, 20, 1.5)
                except MemoryError as exc:
                    _testcapi.remove_mem_hooks()
                    tb = exc.__traceback__
                    frames = []
                    while tb is not None:
                        fr = tb.tb_frame
                        if fr.f_code.co_name in (name, "helper"):
                            frames.append((fr.f_code.co_name, dict(fr.f_locals)))
                        tb = tb.tb_next
                    if len(frames) == 2:
                        f_locs = frames[0][1]
                        self.assertIn(vname, f_locs)
                        self.assertIn("made", f_locs)
                finally:
                    _testcapi.remove_mem_hooks()
                del hold

    def test_pea_live_callee_oom_no_impossible_flocals(self):
        # R26-12: OOM inside a live inlined callee must not show later callee
        # locals bound while the virtual object's local is missing.
        def helper(x):
            p = (x, 2, 3)
            made = 1
            return p[0] + x

        def f(x):
            s = helper(x)
            return s + 1

        for _ in range(5000):
            self.assertEqual(f(5), 11)

        for k in range(8):
            hold = [(i, k, 0) for i in range(1000)]
            exc = None
            _testcapi.set_nomemory(k, k + 1)
            try:
                f(1.5)
            except MemoryError as e:
                exc = e
            finally:
                _testcapi.remove_mem_hooks()
            if exc is not None:
                tb = exc.__traceback__
                while tb is not None:
                    if tb.tb_frame.f_code is helper.__code__:
                        loc = dict(tb.tb_frame.f_locals)
                        self.assertFalse(
                            "made" in loc and "p" not in loc,
                            f"impossible callee f_locals at k={k}: {loc}",
                        )
                    tb = tb.tb_next
            exc = None
            del hold

    def test_coro_materialize_oom_runs_finally(self):
        # R26-13: OOM when materializing an awaited coroutine must not skip its
        # try/finally block after side effects ran.
        class Box:
            __slots__ = ("entered", "exited")

            def __init__(self):
                self.entered = 0
                self.exited = 0

        class Once:
            def __await__(self):
                yield 1

        async def helper(box, gate):
            box.entered = 1
            try:
                if gate is not None:
                    await gate
            finally:
                box.exited = 1
            return 1

        hold = []

        async def driver(plan, arm):
            s = 0
            for src, a, b, box, gate in plan:
                hold.extend(src)
                arm(a, b)
                s += await helper(box, gate)
            return s

        def run(plan):
            c = driver(plan, _testcapi.set_nomemory)
            try:
                c.send(None)
            except (StopIteration, MemoryError):
                pass
            finally:
                _testcapi.remove_mem_hooks()
            c.close()

        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            warm = [(itertools.starmap(helper, ()), 1 << 30, 0, Box(), None)] * 300
            for _ in range(10):
                run(warm)
            for k in range(6):
                box = Box()
                fill = itertools.starmap(helper, itertools.repeat((Box(), None), 4000))
                run(warm[:40] + [(fill, k, k + 1, box, Once())])
                self.assertEqual(box.entered, box.exited)
                for h in hold:
                    h.close()
                hold.clear()

    def test_nested_init_oom_preserves_caller_locals(self):
        # S21: OOM in a nested inlined Call.Init under a non-call root operator
        # (Add/GetItem/Property) must not retire root caller locals.
        n = 16

        class Sentinel:
            def __init__(self, v):
                self.v = v

        class Vec:
            def __init__(self, v):
                self.v = v

            def __add__(self, other):
                return Vec(self.v)

            def __getitem__(self, key):
                return Vec(self.v)

            @property
            def p(self):
                return Vec(self.v)

        names = [f"l{i}" for i in range(n)]
        tail = "\n".join(f"        t = {nm}.v" for nm in names)
        for expr in ("a + b", "a[b]", "a.p"):
            src = (
                f"def root({', '.join(names)}, a, b):\n"
                f"    oom = False\n"
                f"    r = None\n"
                f"    try:\n"
                f"        r = {expr}\n"
                f"{tail}\n"
                f"    except MemoryError:\n"
                f"        oom = True\n"
                f"    return oom, r, [{', '.join(names)}]\n"
            )
            ns = {}
            exec(src, ns)
            root = ns["root"]
            sentinels = [Sentinel(i) for i in range(n)]
            args = (*sentinels, Vec(1), Vec(2))
            for _ in range(5000):
                root(*args)
            ooms = 0
            for k in range(10):
                hold = [Vec(i) for i in range(500)]
                before = [sys.getrefcount(o) for o in sentinels]
                result = None
                try:
                    _testcapi.set_nomemory(k, k + 1)
                    result = root(*args)
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                if result is not None:
                    ooms += int(result[0])
                    self.assertTrue(
                        all(x is y for x, y in zip(result[2], sentinels))
                    )
                result = None
                after = [sys.getrefcount(o) for o in sentinels]
                self.assertEqual(after, before)
                del hold
            self.assertGreater(ooms, 0, f"no OOM reached for {expr}")

    def test_for_iter_gen_enforces_recursion_limit(self):
        # R26-15: compiled ForIter.Gen must enforce sys.getrecursionlimit().
        limit = 200
        depth = 400

        def leaf(n):
            for i in range(n):
                yield i

        def wrap(inner):
            for x in inner:
                yield x

        def chain(d):
            g = leaf(10)
            for _ in range(d):
                g = wrap(g)
            return g

        for _ in range(200):
            for _ in wrap(wrap(wrap(leaf(200)))):
                pass

        old = sys.getrecursionlimit()
        try:
            for prime in (False, True):
                sys.setrecursionlimit(5000)
                g = chain(depth)
                if prime:
                    next(g)
                sys.setrecursionlimit(limit)
                with self.assertRaises(RecursionError):
                    next(g)
        finally:
            sys.setrecursionlimit(old)

    def test_classify_init_no_python_honesty(self):
        # R26-09: call.Classify must not invoke Python __eq__ via non-str dict keys.
        class Key:
            def __hash__(self):
                return hash("__init__")

            def __eq__(self, other):
                return self is other

        class Base:
            def __init__(self):
                self.x = 1

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            A = type("A", (Base,), {Key(): 0})

        def drive(n):
            for i in range(n):
                A.tick = i
                A()

        for _ in range(6):
            drive(120)

    def test_planfits_kwdefault_no_refcount_leak(self):
        # R26-10: _PyRop_PlanFits_inline must not leak kwonly default references.
        class Default:
            pass

        d = Default()

        def g(a, *, k=d):
            yield a

        def call_positional(n):
            for _ in range(n):
                g(1)

        def call_keyword(n):
            for _ in range(n):
                g(a=1)

        for fn in (call_positional, call_keyword):
            fn(200)
            before = sys.getrefcount(d)
            fn(2000)
            leaked = sys.getrefcount(d) - before
            self.assertLessEqual(leaked, 10, f"{fn.__name__} leaked {leaked} refs")

    def test_trace_dict_subclass_setitem_not_bypassed(self):
        # R26-11: Trace-JIT must not bypass overridden dict.__setitem__ during
        # specialization cooldown.
        class Doubling(dict):
            __slots__ = ()
            calls = 0

            def __setitem__(self, k, v):
                Doubling.calls += 1
                dict.__setitem__(self, k, v * 2)

        def store(d, n):
            i = 0
            while i < n:
                d["k"] = i
                i += 1

        plain = {"k": 0}
        for _ in range(4):
            store(plain, 2)

        s = Doubling(k=0)
        n = 3000
        store(s, n)
        self.assertEqual((Doubling.calls, s["k"]), (n, 2 * (n - 1)))


if __name__ == "__main__":
    unittest.main()
