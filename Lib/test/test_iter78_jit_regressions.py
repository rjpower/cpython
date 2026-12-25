"""Regression tests for Iter 78 Method-JIT PEA and sync-coro fixes (R27-01/02/05/06)."""

import gc
import sys
import unittest
from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class Iter78JitRegressionTests(unittest.TestCase):

    def test_pea_discard_root_borrowed_params_no_uaf(self):
        # R27-01: MJ_PEA_OOM_DISCARD_ROOT must never close borrowed Mode-1
        # callee parameters when discarding the callee virtual frame on OOM.
        class Obj:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

        class Box:
            __slots__ = ("a", "b")

            def __init__(self, a, b):
                self.a = a
                self.b = b

        def inner(x, obj):
            u = (x, x)
            return u[0] + obj.v

        def leaf_inner(x):
            u = (x, x)
            return u[0] + 1

        def mid_chain(x, obj):
            return leaf_inner(x) + obj.v

        def f_tuple(x, obj):
            p = (x, 2, 3)
            r = inner(x, obj)
            return p[0] + r

        def f_list(x, obj):
            p = [x, 2, 3]
            r = inner(x, obj)
            return p[0] + r

        def f_inst(x, obj):
            b = Box(x, 2)
            r = inner(x, obj)
            return b.a + r

        def f_chain(x, obj):
            p = (x, 2, 3)
            r = mid_chain(x, obj)
            return p[0] + r

        o = Obj(10)
        for _ in range(5000):
            self.assertEqual(f_tuple(5, o), 20)
            self.assertEqual(f_list(5, o), 20)
            self.assertEqual(f_inst(5, o), 20)
            self.assertEqual(f_chain(5, o), 21)

        rc_before = sys.getrefcount(o)
        for fn in (f_tuple, f_list, f_inst, f_chain):
            for k in range(5):
                hold = [(i, k, 0) for i in range(1500)]
                _testcapi.set_nomemory(k, k + 1)
                try:
                    fn(1.5, o)
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                del hold
        gc.collect()
        self.assertEqual(sys.getrefcount(o), rc_before)
        self.assertEqual(o.v, 10)

    def test_pea_discard_inner_outer_borrowed_params_no_uaf(self):
        # R27-02: MJ_PEA_OOM_DISCARD_INNER must preserve outer borrowed
        # parameter BeDups when materializing the outer callee frame on OOM.
        class Obj:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

        class Box:
            __slots__ = ("a", "b")

            def __init__(self, a, b):
                self.a = a + 1
                self.b = b

        def sub(a, b):
            t = (a, b)
            return t[0] + 1

        def h_outer_tuple_init(x, obj):
            p = (x, 2, 3)
            b = Box(x, 4)
            return p[0] + b.a + obj.v

        def h_outer_list_init(x, obj):
            p = [x, 2, 3]
            b = Box(x, 4)
            return p[0] + b.a + obj.v

        def h_outer_tuple_call(x, obj):
            p = (x, 2, 3)
            r = sub(x, 4)
            return p[0] + r + obj.v

        def f_ti(x, obj):
            return h_outer_tuple_init(x, obj) + 1

        def f_li(x, obj):
            return h_outer_list_init(x, obj) + 1

        def f_tc(x, obj):
            return h_outer_tuple_call(x, obj) + 1

        o = Obj(10)
        for _ in range(5000):
            self.assertEqual(f_ti(5, o), 22)
            self.assertEqual(f_li(5, o), 22)
            self.assertEqual(f_tc(5, o), 22)

        rc_before = sys.getrefcount(o)
        for fn in (f_ti, f_li, f_tc):
            for k in range(6):
                hold = [(i, k, 0) for i in range(1500)]
                _testcapi.set_nomemory(k, k + 1)
                try:
                    fn(1.5, o)
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                del hold
        gc.collect()
        self.assertEqual(sys.getrefcount(o), rc_before)
        self.assertEqual(o.v, 10)

    def test_sync_coro_nested_finally_runs_on_oom(self):
        # R27-05: sync-coro inlining must decline when a nested inlined callee
        # has a reachable try/finally (or try/except), so gen_alloc OOM can
        # never discard the nested callee frame and skip its finally block.
        class Flag:
            __slots__ = ("entered", "fin")

            def __init__(self):
                self.entered = 0
                self.fin = 0

        def helper(x, fl):
            try:
                fl.entered = 1
                return x + 1
            finally:
                fl.fin = 1

        def relay(x, fl):
            return helper(x, fl) + 1

        async def mid_direct(x, fl):
            return helper(x, fl)

        async def mid_deep(x, fl):
            return relay(x, fl)

        async def outer_direct(x, fl):
            return await mid_direct(x, fl)

        async def outer_deep(x, fl):
            return await mid_deep(x, fl)

        def run(c):
            try:
                while True:
                    c.send(None)
            except StopIteration as e:
                return e.value

        fl = Flag()
        for _ in range(5000):
            fl.entered = 0
            fl.fin = 0
            self.assertEqual(run(outer_direct(5, fl)), 6)
            self.assertEqual((fl.entered, fl.fin), (1, 1))
            fl.entered = 0
            fl.fin = 0
            self.assertEqual(run(outer_deep(5, fl)), 7)
            self.assertEqual((fl.entered, fl.fin), (1, 1))

        for outer_fn, mid_fn in ((outer_direct, mid_direct),
                                 (outer_deep, mid_deep)):
            for k in range(10):
                fl.entered = 0
                fl.fin = 0
                coros = [mid_fn(i, fl) for i in range(200)]
                c = outer_fn("bad", fl)
                _testcapi.set_nomemory(k, 1)
                try:
                    run(c)
                except BaseException:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                    c.close()
                for cc in coros:
                    cc.close()
                del coros
                self.assertEqual(
                    fl.entered, fl.fin,
                    f"nested finally skipped in {outer_fn.__name__} at k={k}: "
                    f"entered={fl.entered} fin={fl.fin}",
                )

    def test_pea_oom_does_not_leak_external_side_effects(self):
        # R27-06: PEA must not defer allocation past externally visible heap
        # mutations (StoreAttr, SetItem, StoreGlobal, StoreDeref, or inlined
        # callee mutations) before a deferred materialization exit.
        class SlotSink:
            __slots__ = ("v",)

            def __init__(self):
                self.v = 0

        class DictSink:
            def __init__(self):
                self.v = 0

        class Pt:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def mutate_attr(s):
            s.v = 999
            return 1

        def f_tuple_slot_attr(x, s):
            p = (x, 2, 3)
            s.v = 999
            return p[0] + x

        def f_tuple_dict_attr(x, s):
            p = (x, 2, 3)
            s.v = 999
            return p[0] + x

        def f_tuple_list_item(x, a):
            p = (x, 2, 3)
            a[0] = 999
            return p[0] + x

        def f_list_slot_attr(x, s):
            p = [x, 2, 3]
            s.v = 999
            return p[0] + x

        def f_inst_slot_attr(x, s):
            p = Pt(x, 2)
            s.v = 999
            return p.x + x

        def f_tuple_inlined_mut(x, s):
            p = (x, 2, 3)
            mutate_attr(s)
            return p[0] + x

        def f_tuple_cond_mut(x, s, flag):
            p = (x, 2, 3)
            if flag:
                s.v = 999
            return p[0] + x

        cell_box = [0]

        def make_deref_fn():
            cval = 0

            def f_deref(x):
                nonlocal cval
                p = (x, 2, 3)
                cval = 999
                return p[0] + x

            def get_cval():
                return cval

            def reset_cval():
                nonlocal cval
                cval = 0

            return f_deref, get_cval, reset_cval

        f_deref, get_cval, reset_cval = make_deref_fn()
        del cell_box

        slot_sink = SlotSink()
        dict_sink = DictSink()
        arr = [0]

        for i in range(5000):
            slot_sink.v = 0
            self.assertEqual(f_tuple_slot_attr(5, slot_sink), 10)
            dict_sink.v = 0
            self.assertEqual(f_tuple_dict_attr(5, dict_sink), 10)
            arr[0] = 0
            self.assertEqual(f_tuple_list_item(5, arr), 10)
            slot_sink.v = 0
            self.assertEqual(f_list_slot_attr(5, slot_sink), 10)
            slot_sink.v = 0
            self.assertEqual(f_inst_slot_attr(5, slot_sink), 10)
            slot_sink.v = 0
            self.assertEqual(f_tuple_inlined_mut(5, slot_sink), 10)
            slot_sink.v = 0
            self.assertEqual(f_tuple_cond_mut(5, slot_sink, (i & 1) == 0), 10)
            reset_cval()
            self.assertEqual(f_deref(5), 10)

        cases = [
            ("tuple_slot_attr", "tuple",
             lambda: f_tuple_slot_attr(1.5, slot_sink),
             lambda: setattr(slot_sink, "v", 0), lambda: slot_sink.v),
            ("tuple_dict_attr", "tuple",
             lambda: f_tuple_dict_attr(1.5, dict_sink),
             lambda: setattr(dict_sink, "v", 0), lambda: dict_sink.v),
            ("tuple_list_item", "tuple",
             lambda: f_tuple_list_item(1.5, arr),
             lambda: arr.__setitem__(0, 0), lambda: arr[0]),
            ("list_slot_attr", "list",
             lambda: f_list_slot_attr(1.5, slot_sink),
             lambda: setattr(slot_sink, "v", 0), lambda: slot_sink.v),
            ("inst_slot_attr", "inst",
             lambda: f_inst_slot_attr(1.5, slot_sink),
             lambda: setattr(slot_sink, "v", 0), lambda: slot_sink.v),
            ("tuple_inlined_mut", "tuple",
             lambda: f_tuple_inlined_mut(1.5, slot_sink),
             lambda: setattr(slot_sink, "v", 0), lambda: slot_sink.v),
            ("tuple_cond_mut", "tuple",
             lambda: f_tuple_cond_mut(1.5, slot_sink, True),
             lambda: setattr(slot_sink, "v", 0), lambda: slot_sink.v),
            ("tuple_deref", "tuple",
             lambda: f_deref(1.5), reset_cval, get_cval),
        ]

        for name, kind, call, reset, read in cases:
            reset()
            if kind == "tuple":
                hold = [(i, 0, 0) for i in range(3000)]
            elif kind == "list":
                hold = [[i, 0, 0] for i in range(3000)]
            else:
                hold = [Pt(i, 0) for i in range(3000)]
            got_oom = False
            _testcapi.set_nomemory(0, 0)
            try:
                call()
            except MemoryError:
                got_oom = True
            finally:
                _testcapi.remove_mem_hooks()
            del hold
            self.assertTrue(got_oom, f"{name} did not trigger MemoryError")
            self.assertEqual(read(), 0, f"{name} leaked side effect on OOM")


if __name__ == "__main__":
    unittest.main()
