"""Regression tests for Iter 94 (Round-38 JIT & runtime bug fixes).

Covers:
1. Trace-JIT refcount elimination (Python/jit/trace/passes/rc.c) and verifier
   (Python/jit/trace/passes/verify.c): own.ReleaseCallable must act as a
   frame-home move barrier for owned keepers reached through borrow_holds(),
   preventing own.Dup / own.Close cancellation on Method.self / Method.func
   across own.ReleaseCallable (which caused UAF / double-free on guard exit).
2. Bound-method weakref re-entry in _PyRop_PushPython / _PyRop_PushPythonHeld:
   a temporary PyMethodObject with weakrefs must be released before reading
   im_func->func_code and pushing the child frame, so a weakref callback that
   replaces __code__ takes effect on that call (matching upstream CPython).
3. Method-JIT virtualized adjacent-zip (MJ_VITER_ADJ_ZIP /
   MJ_VITER_ENUM_ADJ_ZIP): parity-accurate zip->result and shared/fresh
   en->en_result materialization on odd vs even enumerate iterations, plus
   declining non-unpacked adj_zip and escaping-pair enumerate(zip) fusion.
"""

import gc
import sys
import unittest
import weakref


class TestIter94Round38Fixes(unittest.TestCase):
    def test_trace_rc_release_callable_no_uaf(self):
        class C:
            def __init__(self, v):
                self.v = v

            def m(self, x):
                if x == 4900:
                    return self.v
                return x + 1

        def run(ms):
            s = 0
            for i in range(len(ms)):
                s += ms.pop()(i) + i * 2
            return s

        ms = [C(12345).m for _ in range(5000)]
        expected = sum((12345 if i == 4900 else i + 1) + i * 2 for i in range(5000))
        self.assertEqual(run(ms), expected)

    def test_bound_method_weakref_reentry_positional(self):
        class C:
            def m(self, x):
                return ("old", x)

        def new(self, x):
            return ("new", x)

        def call(box, x):
            return box.pop()(x)

        meth = C().m

        def cb(_):
            C.m.__code__ = new.__code__

        wr = weakref.ref(meth, cb)
        box = [meth]
        del meth
        self.assertEqual(call(box, 1), ("new", 1))
        self.assertIsNone(wr())

    def test_bound_method_weakref_reentry_keyword(self):
        class C:
            def m(self, x=0):
                return ("old", x)

        def new(self, x=0):
            return ("new", x)

        def call_kw(box, x):
            return box.pop()(x=x)

        meth = C().m

        def cb(_):
            C.m.__code__ = new.__code__

        wr = weakref.ref(meth, cb)
        box = [meth]
        del meth
        self.assertEqual(call_kw(box, 7), ("new", 7))
        self.assertIsNone(wr())

    def test_bound_method_weakref_reentry_warm_polymorphic_and_monitored(self):
        class C:
            def m(self, x):
                return ("old", x)

        class D:
            def m(self, x):
                return ("d", x)

        def new(self, x):
            return ("new", x)

        def call(box, x):
            return box.pop()(x)

        # Warm the call site through bound-method / poly / megamorphic paths.
        for i in range(80):
            target = C().m if (i & 1) == 0 else D().m
            self.assertEqual(call([target], i), ("old" if (i & 1) == 0 else "d", i))

        meth = C().m

        def cb(_):
            C.m.__code__ = new.__code__

        wr = weakref.ref(meth, cb)
        box = [meth]
        del meth
        self.assertEqual(call(box, 9), ("new", 9))
        self.assertIsNone(wr())

        # Also exercise sys.monitoring observed call path (_PyRop_PushPythonHeld).
        class C2:
            def m(self, x):
                return ("old2", x)

        def new2(self, x):
            return ("new2", x)

        def call_obs(box, x):
            return box.pop()(x)

        tool_id = 4
        sys.monitoring.use_tool_id(tool_id, "test_iter94_bound_wr")
        try:
            sys.monitoring.set_local_events(
                tool_id, call_obs.__code__, sys.monitoring.events.CALL
            )
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.CALL, lambda *a: None
            )
            meth2 = C2().m
            wr2 = weakref.ref(meth2, lambda _: setattr(C2.m, "__code__", new2.__code__))
            box2 = [meth2]
            del meth2
            self.assertEqual(call_obs(box2, 11), ("new2", 11))
            self.assertIsNone(wr2())
        finally:
            sys.monitoring.set_local_events(tool_id, call_obs.__code__, 0)
            sys.monitoring.free_tool_id(tool_id)

    def test_bound_method_weakref_reentry_arity_error_with_del(self):
        finalized = []

        class C:
            def __del__(self):
                finalized.append("del")

            def m(self, x):
                return ("old", x)

        def new_noargs(self):
            return ("new",)

        def call(box, x):
            return box.pop()(x)

        meth = C().m
        wr = weakref.ref(
            meth, lambda _: setattr(C.m, "__code__", new_noargs.__code__)
        )
        box = [meth]
        del meth
        with self.assertRaises(TypeError):
            call(box, 1)
        self.assertIsNone(wr())
        gc.collect()
        self.assertEqual(finalized, ["del"])

    def test_method_viter_adj_zip_odd_even_and_retained_parity(self):
        def spy_results():
            es, zs = [], []
            for o in gc.get_objects():
                t = type(o)
                if t is enumerate:
                    for r in gc.get_referents(o):
                        if (isinstance(r, tuple) and len(r) == 2 and
                            isinstance(r[0], int) and
                            isinstance(r[1], tuple) and len(r[1]) == 2 and
                            isinstance(r[1][0], int) and isinstance(r[1][1], int)):
                            # Copy values so `seen` does not retain `r` or `r[1]`
                            # and perturb refcounts across multi-step checks.
                            es.append((int(r[0]), (int(r[1][0]), int(r[1][1]))))
                elif t is zip:
                    for r in gc.get_referents(o):
                        if (isinstance(r, tuple) and len(r) == 2 and
                            isinstance(r[0], int) and isinstance(r[1], int)):
                            zs.append((int(r[0]), int(r[1])))
            return es, zs

        seen = []

        class Spy:
            def __radd__(self, other):
                seen.append(spy_results())
                return other

        def f_enum_adj_zip(xs, ys):
            s = 0
            for i, pair in enumerate(zip(xs[:-1], xs[1:])):
                s = s + i + pair[0] + pair[1] + ys[i]
            return s

        def f_enum_adj_zip_unpacked(xs, ys):
            s = 0
            for i, (a, b) in enumerate(zip(xs[:-1], xs[1:])):
                s = s + i + a + b + ys[i]
            return s

        def f_enum_adj_zip_retained(xs, ys):
            s = 0
            saved = None
            for i, pair in enumerate(zip(xs[:-1], xs[1:])):
                if saved is None:
                    saved = pair
                s = s + i + pair[0] + pair[1] + ys[i]
            return s

        def f_adj_zip_no_unpack(xs, ys):
            s = 0
            for pair in zip(xs[:-1], xs[1:]):
                s = s + pair[0] + pair[1] + ys[pair[0]]
            return s

        def f_adj_zip_retained(xs, ys):
            s = 0
            saved = None
            for pair in zip(xs[:-1], xs[1:]):
                if saved is None:
                    saved = pair
                s = s + pair[0] + pair[1] + ys[pair[0]]
            return s

        seq = tuple(range(100))
        ys_warm = [1] * 100
        for _ in range(35):
            f_enum_adj_zip(seq, ys_warm)
            f_enum_adj_zip_unpacked(seq, ys_warm)
            f_enum_adj_zip_retained(seq, ys_warm)
            f_adj_zip_no_unpack(seq, ys_warm)
            f_adj_zip_retained(seq, ys_warm)

        ys_odd = [1] * 77 + [Spy()] + [1] * 22
        ys_even = [1] * 76 + [Spy()] + [1] * 23
        ys_even_then_odd = [1] * 76 + [Spy(), Spy()] + [1] * 22

        seen.clear()
        f_enum_adj_zip(seq, ys_odd)
        self.assertEqual(seen, [([(77, (77, 78))], [(76, 77)])])

        seen.clear()
        f_enum_adj_zip_unpacked(seq, ys_odd)
        self.assertEqual(seen, [([(77, (77, 78))], [(76, 77)])])

        # Multi-step continuation after even materialization: en->en_result[1]
        # must share zip->result so the subsequent odd step does not recycle it.
        seen.clear()
        f_enum_adj_zip(seq, ys_even_then_odd)
        self.assertEqual(
            seen,
            [
                ([(76, (76, 77))], [(76, 77)]),
                ([(77, (77, 78))], [(76, 77)]),
            ],
        )

        seen.clear()
        f_enum_adj_zip_retained(seq, ys_even)
        self.assertEqual(seen, [([(76, (76, 77))], [(0, 1)])])

        seen.clear()
        f_adj_zip_no_unpack(seq, ys_odd)
        self.assertEqual(seen, [([], [(76, 77)])])

        seen.clear()
        f_adj_zip_retained(seq, ys_even)
        self.assertEqual(seen, [([], [(0, 1)])])


if __name__ == "__main__":
    unittest.main()
