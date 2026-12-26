"""Regression tests for Iter 95 (Round-39 JIT & runtime bug fixes).

Covers:
1. Bound-method weakref release & observed-call operand snapshotting:
   - Temporary bound method weakref callback swapping func.__code__ between
     plain function and generator/coroutine/asyncgen (no SIGABRT, dispatches
     cleanly to the swapped code).
   - Weakref callback or sys.monitoring CALL callback mutating caller locals
     via sys._getframe(1).f_locals cannot alter already-evaluated positional,
     keyword, or native call arguments.
   - Temporary bound method weakref callbacks run BEFORE generator/coroutine/
     asyncgen creation, custom __call__, C builtins, and BEFORE
     sys.monitoring.events.CALL callbacks (matching upstream
     _MAYBE_EXPAND_METHOD -> CALL event -> dispatch order).
2. Method-JIT virtual iterator (viter) completeness:
   - Non-unpacked `for i, pair in enumerate(zip(xs[:-1], xs[1:])):` preserves
     pair identity and lz->result recycling parity even under f_locals capture
     or `pair[slice(None)]` retention.
   - Exhausted virtualized range_iterator materializes with advanced start
     (e.g. `range(5, 5)` rather than `range(0, 0)`).
   - List-slice (`for x in xs[a:b]:`) and adjacent-zip on exact lists
     preserve list + list_iterator materialization and gc.get_referrers()
     parity with upstream.
"""

import asyncio
import gc
import sys
import types
import unittest
import warnings
import weakref


class TestIter95Round39Fixes(unittest.TestCase):
    def test_bound_method_weakref_plain_to_gen_coro_asyncgen_swap(self):
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")

            def plain(self, x):
                return ("plain", x)

            def gen(self, x):
                yield ("gen", x)

            async def coro(self, x):
                return ("coro", x)

            async def agen(self, x):
                yield ("agen", x)

            PLAIN = plain.__code__

            class C:
                f = plain

            keep = None

            def make(cb):
                nonlocal keep
                m = C().f
                keep = weakref.ref(m, cb)
                return m

            def caller_pos(cb, x):
                return make(cb)(x)

            def caller_kw(cb, x):
                return make(cb)(x=x)

            for _ in range(50):
                self.assertEqual(caller_pos(None, 1), ("plain", 1))
                self.assertEqual(caller_kw(None, 2), ("plain", 2))

            # Plain -> generator (positional and keyword)
            plain.__code__ = PLAIN
            r_gen = caller_pos(lambda _: setattr(plain, "__code__", gen.__code__), 1)
            self.assertEqual(type(r_gen).__name__, "generator")
            self.assertEqual(list(r_gen), [("gen", 1)])
            self.assertIsNone(keep())

            plain.__code__ = PLAIN
            r_gen_kw = caller_kw(lambda _: setattr(plain, "__code__", gen.__code__), 2)
            self.assertEqual(type(r_gen_kw).__name__, "generator")
            self.assertEqual(list(r_gen_kw), [("gen", 2)])
            self.assertIsNone(keep())

            # Plain -> coroutine and plain -> asyncgen
            async def run_async():
                plain.__code__ = PLAIN
                r_c = await caller_pos(
                    lambda _: setattr(plain, "__code__", coro.__code__), 3
                )
                plain.__code__ = PLAIN
                ag = caller_pos(
                    lambda _: setattr(plain, "__code__", agen.__code__), 4
                )
                r_ag = await anext(ag)
                await ag.aclose()
                return r_c, r_ag

            self.assertEqual(asyncio.run(run_async()), (("coro", 3), ("agen", 4)))

            # Reverse: generator -> plain function
            plain.__code__ = gen.__code__
            r_plain = caller_pos(lambda _: setattr(plain, "__code__", PLAIN), 5)
            self.assertEqual(r_plain, ("plain", 5))
            self.assertIsNone(keep())

    def test_bound_method_weakref_gen_coro_asyncgen_custom_builtin_order(self):
        class A:
            def gen(self, x):
                yield ("orig_gen", x)

            async def coro(self, x):
                return ("orig_coro", x)

            async def agen(self, x):
                yield ("orig_agen", x)

        def alt_gen(self, x):
            yield ("alt_gen", x)

        async def alt_coro(self, x):
            return ("alt_coro", x)

        async def alt_agen(self, x):
            yield ("alt_agen", x)

        refs = []
        a = A()

        def make_bm(fn_name, alt_fn):
            m = getattr(a, fn_name)
            refs.append(
                weakref.ref(
                    m,
                    lambda _r: setattr(getattr(A, fn_name), "__code__", alt_fn.__code__),
                )
            )
            return m

        self.assertEqual(next(make_bm("gen", alt_gen)(1)), ("alt_gen", 1))

        async def check_async():
            r_coro = await make_bm("coro", alt_coro)(2)
            ag = make_bm("agen", alt_agen)(3)
            r_agen = await anext(ag)
            await ag.aclose()
            return r_coro, r_agen

        self.assertEqual(asyncio.run(check_async()), (("alt_coro", 2), ("alt_agen", 3)))

        # Custom callable bound via types.MethodType
        order = []

        class CustomCallable:
            def __call__(self, self_arg, x):
                order.append(("call", x))
                return x

        c_obj = CustomCallable()

        def make_custom_bm():
            m = types.MethodType(c_obj, a)
            refs.append(weakref.ref(m, lambda _r: order.append(("weakref_cb",))))
            return m

        self.assertEqual(make_custom_bm()(42), 42)
        self.assertEqual(order, [("weakref_cb",), ("call", 42)])

        # Builtin C function bound via types.MethodType
        builtin_order = []

        class SpyList(list):
            def __len__(self):
                builtin_order.append("len")
                return super().__len__()

        bm_builtin = types.MethodType(len, SpyList([1, 2, 3]))
        wr_builtin = weakref.ref(bm_builtin, lambda _: builtin_order.append("wr_cb"))
        box = [bm_builtin]
        del bm_builtin
        self.assertEqual(box.pop()(), 3)
        self.assertEqual(builtin_order, ["wr_cb", "len"])
        self.assertIsNone(wr_builtin())

    def test_weakref_and_monitoring_call_mutating_flocals_keeps_evaled_args(self):
        class C:
            def f(self, x, y=None):
                return x, y

        keep = None

        def rebind(_):
            sys._getframe(1).f_locals["x"] = "new"

        def make(cb):
            nonlocal keep
            m = C().f
            keep = weakref.ref(m, cb)
            return m

        def bm_pos(cb):
            x = "old"
            return make(cb)(x)

        def bm_kw(cb):
            x = "old"
            return make(cb)(x, y=x)

        for _ in range(50):
            self.assertEqual(bm_pos(None), ("old", None))
            self.assertEqual(bm_kw(None), ("old", "old"))

        self.assertEqual(bm_pos(rebind), ("old", None))
        self.assertEqual(bm_kw(rebind), ("old", "old"))

        # sys.monitoring CALL callback mutating caller locals
        def target(a, b=0):
            return (a, b)

        def caller_pos(x):
            return target(x)

        def caller_kw(a, b):
            return target(a, b=b)

        def caller_native(x):
            return str(x)

        tool_id = 4
        sys.monitoring.use_tool_id(tool_id, "test_iter95_flocals")
        try:
            ev = sys.monitoring.events

            def on_call(*args):
                f = sys._getframe(1)
                if "x" in f.f_locals:
                    f.f_locals["x"] = 999
                if "a" in f.f_locals:
                    f.f_locals["a"] = 888
                    f.f_locals["b"] = 999

            sys.monitoring.register_callback(tool_id, ev.CALL, on_call)
            for fn in (caller_pos, caller_kw, caller_native):
                sys.monitoring.set_local_events(tool_id, fn.__code__, ev.CALL)
            self.assertEqual(caller_pos(1), (1, 0))
            self.assertEqual(caller_kw(1, 2), (1, 2))
            self.assertEqual(caller_native(1), "1")
        finally:
            for fn in (caller_pos, caller_kw, caller_native):
                sys.monitoring.set_local_events(tool_id, fn.__code__, 0)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.CALL, None)
            sys.monitoring.free_tool_id(tool_id)

    def test_monitoring_call_event_fires_after_bound_method_weakref(self):
        M, TOOL = sys.monitoring, 3
        log = []
        keep = None

        class C:
            def f(self, x=0):
                return x

        TARGET = C.f

        def make():
            nonlocal keep
            m = C().f
            keep = weakref.ref(m, lambda r: log.append("weakref"))
            return m

        def on_call(code, offset, callable_, arg0):
            if callable_ is TARGET:
                log.append(("event", keep() is None))

        def pos():
            return make()(1)

        def kw():
            return make()(x=1)

        M.use_tool_id(TOOL, "test_iter95_mon_order")
        M.register_callback(TOOL, M.events.CALL, on_call)
        try:
            for fn in (pos, kw):
                M.set_local_events(TOOL, fn.__code__, M.events.CALL)
                for _ in range(50):
                    log.clear()
                    self.assertEqual(fn(), 1)
                    self.assertEqual(log, ["weakref", ("event", True)])
        finally:
            for fn in (pos, kw):
                M.set_local_events(TOOL, fn.__code__, 0)
            M.register_callback(TOOL, M.events.CALL, None)
            M.free_tool_id(TOOL)

    def test_method_viter_enum_adj_zip_pair_identity_and_slice_escape(self):
        def spy_zip_results():
            zs = []
            for o in gc.get_objects():
                if type(o) is zip:
                    for r in gc.get_referents(o):
                        if isinstance(r, tuple) and len(r) == 2 and isinstance(r[0], int):
                            zs.append((int(r[0]), int(r[1])))
            return zs

        seen = []
        saved_pairs = []

        class GrabPair:
            def __radd__(self, other):
                saved_pairs.append(sys._getframe(1).f_locals["pair"])
                return other

        class CheckZip:
            def __radd__(self, other):
                seen.append(spy_zip_results())
                return other

        def f_grab(xs, ys):
            s = 0
            for i, pair in enumerate(zip(xs[:-1], xs[1:])):
                s = s + i + pair[0] + pair[1] + ys[i]
            return s

        def f_slice_escape(xs, ys, sl):
            s = 0
            saved = None
            for i, p in enumerate(zip(xs[:-1], xs[1:])):
                if saved is None:
                    saved = p[sl]
                s = s + i + p[0] + p[1] + ys[i]
            return s, saved

        seq = tuple(range(100))
        ys_warm = [1] * 100
        for _ in range(50):
            f_grab(seq, ys_warm)
            f_slice_escape(seq, ys_warm, 0)

        ys = [1] * 100
        ys[76] = GrabPair()
        ys[78] = CheckZip()
        seen.clear()
        saved_pairs.clear()
        f_grab(seq, ys)
        self.assertEqual(seen, [[(76, 77)]])

        ys_even = [1] * 76 + [CheckZip()] + [1] * 23
        seen.clear()
        _, saved = f_slice_escape(seq, ys_even, slice(None))
        self.assertEqual(saved, (0, 1))
        self.assertEqual(seen, [[(0, 1)]])

    def test_method_viter_exhausted_range_iterator_start(self):
        seen = []

        class SpyRange:
            def __radd__(self, other):
                for o in gc.get_objects():
                    if type(o) is enumerate:
                        for r in gc.get_referents(o):
                            if type(r).__name__ == "range_iterator":
                                seen.append(repr(r.__reduce__()[1][0]))
                return other

        def enum_range(r, ys):
            s = 0
            for i, x in enumerate(r):
                s = s + x + ys[i]
            return s

        rr1 = range(5)
        rr2 = range(1, 10, 2)
        ys_warm = [1] * 5
        for _ in range(400):
            enum_range(rr1, ys_warm)
            enum_range(rr2, ys_warm)

        seen.clear()
        enum_range(rr1, [1, 1, 1, 1, SpyRange()])
        self.assertEqual(seen, ["range(5, 5)"])

        seen.clear()
        enum_range(rr2, [1, 1, 1, 1, SpyRange()])
        self.assertEqual(seen, ["range(11, 11, 2)"])

    def test_method_viter_list_slice_materializes_list_and_list_iterator(self):
        class Item:
            def __init__(self, v):
                self.v = v

        seen_refs = []
        seen_iters = []
        target = Item(50)

        class Spy:
            def __radd__(self, other):
                seen_refs.append(sorted(type(r).__name__ for r in gc.get_referrers(target)))
                for o in gc.get_objects():
                    tn = type(o).__name__
                    if tn in ("list_iterator", "tuple_iterator"):
                        for r in gc.get_referents(o):
                            if isinstance(r, (list, tuple)) and len(r) == 80:
                                seen_iters.append((tn, type(r).__name__, len(r)))
                return other

        xl = [Item(i) for i in range(100)]
        xl[50] = target

        def f_slice_list(xs, ys):
            s = 0
            for x in xs[10:90]:
                s = s + x.v + ys[x.v]
            return s

        for _ in range(50):
            f_slice_list(xl, [1] * 100)

        f_slice_list(xl, [1] * 50 + [Spy()] + [1] * 49)
        self.assertEqual(seen_refs, [["cell", "list", "list"]])
        self.assertEqual(seen_iters, [])

        # Also verify empty list slice doesn't leak or crash.
        self.assertEqual(f_slice_list([], []), 0)
        self.assertEqual(f_slice_list([Item(0)], [1]), 0)


if __name__ == "__main__":
    unittest.main()
