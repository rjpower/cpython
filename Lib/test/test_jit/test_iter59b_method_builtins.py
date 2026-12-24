"""Regression tests for PyJIT Iter 59 Track 59B:
- Method-JIT materialize_one_frame closure-cell refcount leak fix
- Method-JIT lower/buffer.c fused BufferGet2D close-before-publish ordering
- Method-JIT Mode-1 unified caller-owned teardown (MJ_INL_GETITEM, MJ_INL_PROPERTY)
- Builtin & itertools finalizer drains (map strict, zip_longest, and siblings)
"""

import gc
import itertools
import os
import sys
import unittest
import weakref


class TestMethodJitClosureMaterializeNoLeak(unittest.TestCase):

    def test_inlined_closure_deopt_no_cell_leak(self):
        class Tok:
            pass

        def outer(v):
            t = Tok()

            def inner(a):
                t
                return a + 1

            inner(v)
            return weakref.ref(t)

        warm = 3000
        refs = []
        for i in range(warm + 6):
            w = outer(1 if i < warm else 1.5)
            if i >= warm - 1:
                refs.append(w)
        gc.collect()
        self.assertTrue(all(w() is None for w in refs))
        self.assertEqual(sum(type(o) is Tok for o in gc.get_objects()), 0)

    def test_inlined_closure_multi_freevars_and_exception(self):
        class Tok:
            pass

        def outer(v, boom):
            t1 = Tok()
            t2 = Tok()

            def inner(a):
                if boom:
                    raise ValueError(t1, t2)
                return a + 1 + (0 if t1 is not t2 else 1)

            try:
                inner(v)
            except ValueError:
                pass
            return weakref.ref(t1), weakref.ref(t2)

        warm = 3000
        refs = []
        for i in range(warm + 6):
            if i < warm:
                w1, w2 = outer(1, False)
            elif i < warm + 3:
                w1, w2 = outer(1.5, False)
            else:
                w1, w2 = outer(1, True)
            if i >= warm - 1:
                refs.extend((w1, w2))
        gc.collect()
        self.assertTrue(all(w() is None for w in refs))
        self.assertEqual(sum(type(o) is Tok for o in gc.get_objects()), 0)

    def test_nested_inlined_closure_materialize_chain_no_leak(self):
        class Tok:
            pass

        def top(v):
            t_outer = Tok()

            def mid(x):
                t_inner = Tok()

                def leaf(y):
                    return (y + 1) if (t_outer is not t_inner) else 0

                return leaf(x)

            mid(v)
            return weakref.ref(t_outer)

        warm = 3000
        refs = []
        for i in range(warm + 6):
            w = top(1 if i < warm else 1.5)
            if i >= warm - 1:
                refs.append(w)
        gc.collect()
        self.assertTrue(all(w() is None for w in refs))
        self.assertEqual(sum(type(o) is Tok for o in gc.get_objects()), 0)


class TestMethodJitBuffer2DCloseBeforePublish(unittest.TestCase):

    def test_fused_buffer_get2d_closes_operand_before_publishing_dst(self):
        seen = []

        class MyBA(bytearray):
            def __del__(self):
                f = sys._getframe(1)
                if f.f_code.co_name == "get2d":
                    seen.append(f.f_locals.get("r", "<missing>"))

        def make_mv():
            return memoryview(MyBA(bytes(range(16)))).cast("B", (4, 4))

        def get2d(n, row, col):
            out = 0
            for _ in range(n):
                r = "OLD"
                r = make_mv()[row, col]
                out += r
            return out

        total = 0
        for _ in range(120):
            total += get2d(10, 1, 2)

        self.assertEqual(total, 7200)
        self.assertEqual(len(seen), 1200)
        self.assertEqual([x for x in seen if x != "OLD"], [])

    def test_fused_buffer_get2d_dst_aliases_index_local(self):
        seen = []

        class MyBA(bytearray):
            def __del__(self):
                f = sys._getframe(1)
                if f.f_code.co_name == "get2d_alias":
                    seen.append(f.f_locals.get("row", "<missing>"))

        def make_mv():
            return memoryview(MyBA(bytes(range(16)))).cast("B", (4, 4))

        def get2d_alias(n):
            out = 0
            for _ in range(n):
                row = 1
                col = 2
                row = make_mv()[row, col]
                out += row
            return out

        total = 0
        for _ in range(120):
            total += get2d_alias(10)

        self.assertEqual(total, 7200)
        self.assertEqual(len(seen), 1200)
        self.assertEqual([x for x in seen if x != 1], [])


class TestMethodJitMode1CallerOwnedTeardown(unittest.TestCase):

    def test_mode1_getitem_temp_dst_teardown_order(self):
        seen = []

        class Tok:
            __slots__ = ("t",)
            def __init__(self, t):
                self.t = t
            def __del__(self):
                seen.append(self.t)

        class C:
            __slots__ = ("t",)
            def __init__(self, t):
                self.t = t
            def __getitem__(self, k):
                loc = Tok("callee-local")
                return 1
            def __del__(self):
                seen.append(self.t)

        def f():
            return C("container")[Tok("key")]

        orders = {}
        for _ in range(3000):
            seen.clear()
            self.assertEqual(f(), 1)
            o = tuple(seen)
            orders[o] = orders.get(o, 0) + 1

        self.assertEqual(orders, {("callee-local", "key", "container"): 3000})

    def test_mode1_getitem_local_dst_normal_error_and_preop_dst(self):
        log = []
        observed_r = []

        class LocDel:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                log.append(("Loc", self.tag))

        class Key:
            def __init__(self, v, tag):
                self.v = v
                self.tag = tag
            def __del__(self):
                log.append(("Key", self.tag))
                f = sys._getframe(1)
                if f.f_code.co_name == "step":
                    observed_r.append(("Key", f.f_locals.get("r")))

        class Box:
            def __init__(self, v, tag, box):
                self.v = v
                self.tag = tag
                self.box = box
            def __getitem__(self, k):
                d = self.box.pop()
                if k.v < 0:
                    raise KeyError("neg")
                return self.v + k.v
            def __del__(self):
                log.append(("Box", self.tag))
                f = sys._getframe(1)
                if f.f_code.co_name == "step":
                    observed_r.append(("Box", f.f_locals.get("r")))

        def step(i, b, kv):
            r = "OLD"
            r = Box(i, f"b{i}", b)[Key(kv, f"k{i}")]
            return r

        acc = 0
        for i in range(4000):
            log.clear()
            observed_r.clear()
            acc += step(i, [LocDel(f"d{i}")] if i == 3999 else [None], 10)

        self.assertEqual(acc, 8038000)
        self.assertEqual(log, [("Loc", "d3999"), ("Key", "k3999"), ("Box", "b3999")])
        self.assertEqual(observed_r, [("Key", "OLD"), ("Box", "OLD")])

        log.clear()
        with self.assertRaises(KeyError):
            step(0, [LocDel("err")], -1)
        self.assertEqual(log, [("Loc", "err"), ("Key", "k0"), ("Box", "b0")])

    def test_mode1_getitem_materialize_no_leak_and_order(self):
        log = []

        class LocDel:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                log.append(("Loc", self.tag))

        refs = []

        class Key:
            def __init__(self, v):
                self.v = v
                if v == 1.5:
                    refs.append(weakref.ref(self))
            def __del__(self):
                log.append(("Key",))

        class Box:
            def __init__(self, box, track=False):
                self.box = box
                if track:
                    refs.append(weakref.ref(self))
            def __getitem__(self, k):
                d = self.box.pop()
                # int during warmup; float triggers deopt/materialization
                return k.v + 1
            def __del__(self):
                log.append(("Box",))

        def step(b, kv, track):
            return Box(b, track)[Key(kv)]

        for i in range(4000):
            log.clear()
            track = i >= 3995
            res = step([LocDel("m")] if track else [None],
                       1.5 if track else 1, track)
            self.assertEqual(res, 2.5 if track else 2)
            if track:
                self.assertEqual(log, [("Loc", "m"), ("Key",), ("Box",)])

        self.assertEqual(len(refs), 10)
        gc.collect()
        self.assertTrue(all(w() is None for w in refs))

    def test_nested_mode1_getitem_teardown_order(self):
        log = []

        class LocDel:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                log.append(("Loc", self.tag))

        class Key:
            def __init__(self, v):
                self.v = v
            def __del__(self):
                log.append(("Key",))

        class Box:
            def __init__(self, box):
                self.box = box
            def __getitem__(self, k):
                d = self.box.pop()
                return k.v + 1
            def __del__(self):
                log.append(("Box",))

        def mid(b, kv):
            r = "OLD"
            r = Box(b)[Key(kv)]
            return r

        def top(b, kv):
            return mid(b, kv)

        for i in range(4000):
            log.clear()
            res = top([LocDel("n")] if i == 3999 else [None], 10)
            self.assertEqual(res, 11)
        self.assertEqual(log, [("Loc", "n"), ("Key",), ("Box",)])

    def test_mode1_property_teardown_under_jit_always(self):
        # Verify Mode-1 MJ_INL_PROPERTY keeps receiver alive until after callee
        # locals retire.  Under JIT=always, Method-JIT inlines PropObj.val into
        # run_prop on every call (independent of getattr.rop in Track 59A).
        log = []

        class LocDel:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                log.append(("Loc", self.tag))

        class PropObj:
            def __init__(self, box):
                self.box = box
            @property
            def val(self):
                d = self.box.pop()
                return 42
            def __del__(self):
                log.append(("Prop",))

        def run_prop(box):
            return PropObj(box).val

        for i in range(200):
            log.clear()
            rp = run_prop([LocDel("p")] if i == 199 else [None])
            self.assertEqual(rp, 42)
        if os.environ.get("PYTHON_JIT") == "always":
            self.assertEqual(log, [("Loc", "p"), ("Prop",)])


class TestBuiltinAndItertoolsFinalizerDrains(unittest.TestCase):

    def test_map_strict_finalizer_drains(self):
        # 2-way element __del__ on list_iterator exhaustion
        ys = [10, 20, 30]

        class ClearOnDel:
            def __init__(self, target):
                self.target = target
            def __del__(self):
                if self.target is not None:
                    self.target.clear()

        m = map(lambda a, b: b, [ClearOnDel(ys), ClearOnDel(None)], ys, strict=True)
        self.assertEqual(next(m), 10)
        self.assertEqual(next(m), 20)
        with self.assertRaises(StopIteration):
            next(m)
        del m

        # 2-way list subclass __del__ on exhaustion
        ys = [10, 20]

        class MutList(list):
            def __del__(self):
                ys.clear()

        m = map(lambda a, b: (a, b), MutList([1]), ys, strict=True)
        self.assertEqual(next(m), (1, 10))
        with self.assertRaises(StopIteration):
            next(m)
        del m

        # 3-way cascade: arg 1 exhausts, then arg 2's exhaustion __del__ clears arg 3
        zs = [100, 200, 300]
        m = map(lambda a, b, c: a,
                [1, 2], [ClearOnDel(zs), ClearOnDel(None)], zs, strict=True)
        self.assertEqual(next(m), 1)
        self.assertEqual(next(m), 2)
        with self.assertRaises(StopIteration):
            next(m)
        del m

    def test_zip_longest_finalizer_drains(self):
        # 2-way exhaustion drain
        ys = [10, 20]

        class MutList2(list):
            def __del__(self):
                ys.clear()

        z = itertools.zip_longest(MutList2([1]), ys, fillvalue="F")
        self.assertEqual(next(z), (1, 10))
        with self.assertRaises(StopIteration):
            next(z)
        del z

        # 3-way exhaustion drain
        zs = [100, 200]

        class MutList3(list):
            def __del__(self):
                zs.clear()

        z = itertools.zip_longest([1, 2], MutList3([10]), zs, fillvalue="F")
        self.assertEqual(next(z), (1, 10, 100))
        self.assertEqual(next(z), (2, "F", "F"))
        del z

        # Recycled result-tuple olditem overwrite drain
        ys = [10, 20, 30]

        class ClearOnDel:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                if self.tag == "x0":
                    ys.clear()

        def gen():
            yield ClearOnDel("x0")
            yield ClearOnDel("x1")

        z = itertools.zip_longest(gen(), ys, fillvalue="F")
        next(z)
        r2 = next(z)
        self.assertEqual(r2[1], "F")
        del z

    def test_filter_and_filterfalse_drain_before_next_step(self):
        events = []

        class FalsyDel:
            def __bool__(self):
                return False
            def __del__(self):
                events.append("del")

        def gen_f():
            events.append("y0")
            yield FalsyDel()
            events.append("y1")
            yield 42

        self.assertEqual(next(filter(None, gen_f())), 42)
        self.assertEqual(events, ["y0", "del", "y1"])

        events.clear()

        class TruthyDel:
            def __bool__(self):
                return True
            def __del__(self):
                events.append("del")

        def gen_ff():
            events.append("y0")
            yield TruthyDel()
            events.append("y1")
            yield 0

        self.assertEqual(next(itertools.filterfalse(None, gen_ff())), 0)
        self.assertEqual(events, ["y0", "del", "y1"])

    def test_dropwhile_compress_islice_chain_starmap_groupby_tee_drains(self):
        # dropwhile
        events = []

        class DelTok:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                events.append(("del", self.tag))

        def gen_dw():
            events.append("y0")
            yield DelTok("d0")
            events.append("y1")
            yield 99

        self.assertEqual(next(itertools.dropwhile(lambda x: isinstance(x, DelTok), gen_dw())), 99)
        self.assertEqual(events, ["y0", ("del", "d0"), "y1"])

        # compress
        events.clear()

        def gen_data():
            events.append("d0")
            yield DelTok("c0")
            events.append("d1")
            yield 7

        self.assertEqual(next(itertools.compress(gen_data(), [0, 1])), 7)
        self.assertEqual(events, ["d0", ("del", "c0"), "d1"])

        # islice
        events.clear()

        def gen_islice():
            events.append("i0")
            yield DelTok("s0")
            events.append("i1")
            yield 123

        self.assertEqual(next(itertools.islice(gen_islice(), 1, 2)), 123)
        self.assertEqual(events, ["i0", ("del", "s0"), "i1"])

        # chain.from_iterable: exhausted sub-iterable __del__ clears next list
        # before chain advances to the next iterable.
        ys = [10, 20]

        class MutList(list):
            def __del__(self):
                ys.clear()

        def gen_chain():
            yield MutList([1])
            yield ys

        c = itertools.chain.from_iterable(gen_chain())
        self.assertEqual(list(c), [1])

        # starmap: non-tuple yielded iterable __del__ runs before func(*args)
        events.clear()

        class DelList(list):
            def __del__(self):
                events.append("del_args")

        def gen_sm():
            yield DelList([1, 2])

        def sm_fn(a, b):
            events.append(("call", a, b))
            return a + b

        self.assertEqual(list(itertools.starmap(sm_fn, gen_sm())), [3])
        self.assertEqual(events, ["del_args", ("call", 1, 2)])

        # groupby: skipped group element __del__ runs before next comparison/step
        events.clear()

        class GroupItem:
            def __init__(self, k, tag):
                self.k = k
                self.tag = tag
            def __del__(self):
                events.append(("del", self.tag))

        def gen_gb():
            events.append("g0")
            yield GroupItem(1, "a")
            events.append("g1")
            yield GroupItem(1, "b")
            events.append("g2")
            yield GroupItem(2, "c")

        gb = itertools.groupby(gen_gb(), key=lambda x: x.k)
        k1, _ = next(gb)
        self.assertEqual(k1, 1)
        k2, _ = next(gb)
        self.assertEqual(k2, 2)
        del gb
        # "a" must be deleted before "g2" is fetched while skipping group 1
        self.assertLess(events.index(("del", "a")), events.index("g2"))

        # tee: link jump (>57 items) drains dropped block elements before fetching item 57
        events.clear()

        def gen_tee():
            for i in range(60):
                if i == 0:
                    yield DelTok("t0")
                else:
                    if i == 57:
                        events.append("fetch_57")
                    yield i

        t1, = itertools.tee(gen_tee(), 1)
        for _ in range(58):
            next(t1)
        self.assertIn(("del", "t0"), events)
        self.assertLess(events.index(("del", "t0")), events.index("fetch_57"))


if __name__ == "__main__":
    unittest.main()
