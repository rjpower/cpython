"""Regression tests for Track 54A: leaf-call lifetimes, viter teardown/materialization,
and tuple isinstance __class__ exception ordering."""

import sys
import unittest
import weakref


class TestLeafCallLifetimesAndOrder(unittest.TestCase):
    """Method-JIT leaf calls must preserve temp arg lifetimes, bound-method
    weakref timing, and reverse consumed-operand teardown before old_dst."""

    def test_leaf_call_temp_arg_overwrite_del(self):
        box = [0]

        class Tok:
            def __del__(self):
                box[0] = 99

        def leaf(x, n):
            if n > 0:
                return leaf(0, n - 1)
            x = None
            return box[0]

        def caller(q):
            return leaf(q.pop(), 0)

        for _ in range(12000):
            leaf(0, 1)
        q = []
        for _ in range(12000):
            q.append(0)
            caller(q)
        box[0] = 0
        q.append(Tok())
        res = caller(q)
        self.assertEqual((res, box[0]), (99, 99))

    def test_leaf_call_temp_arg_delete_and_alias(self):
        box = [0]

        class Tok:
            def __del__(self):
                box[0] += 1

        def leaf_del(x, n):
            if n > 0:
                return leaf_del(0, n - 1)
            del x
            return box[0]

        def leaf_alias(x, n):
            if n > 0:
                return leaf_alias(0, n - 1)
            y = x
            x = 0
            y = 0
            return box[0]

        def caller_del(q):
            return leaf_del(q.pop(), 0)

        def caller_alias(q):
            return leaf_alias(q.pop(), 0)

        q = []
        for _ in range(12000):
            leaf_del(0, 1)
            leaf_alias(0, 1)
            q.append(0)
            caller_del(q)
            q.append(0)
            caller_alias(q)

        box[0] = 0
        q.append(Tok())
        self.assertEqual((caller_del(q), box[0]), (1, 1))
        box[0] = 0
        q.append(Tok())
        self.assertEqual((caller_alias(q), box[0]), (1, 1))

    def test_leaf_call_bound_method_weakref_fires_before_callee(self):
        events = []

        class R:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

            def read(self, a):
                if a <= 0:
                    return self.v
                return self.read(a - 1) + 1

        obj = R(7)
        q = []

        def invoke(a):
            return q.pop()(a)

        for _ in range(12000):
            obj.read(3)
        for _ in range(12000):
            obj.v = 7
            q.append(obj.read)
            invoke(3)
        obj.v = 7
        m = obj.read
        ref = weakref.ref(
            m, lambda _: (events.append("rel"), setattr(obj, "v", 99))
        )
        q.append(m)
        del m
        res = invoke(3)
        self.assertIsNone(ref())
        self.assertEqual((res, obj.v, events), (102, 99, ["rel"]))

    def test_leaf_call_bound_method_temp_self_overwrite(self):
        box = [0]

        class R:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

            def __del__(self):
                box[0] = 77

            def drop_self(self, a):
                if a > 0:
                    return self.drop_self(a - 1)
                self = None
                return box[0]

        def call_bound(q):
            return q.pop()(0)

        keep = R(1)
        q = []
        for _ in range(12000):
            keep.drop_self(1)
            q.append(keep.drop_self)
            call_bound(q)
        box[0] = 0
        q.append(R(2).drop_self)
        res = call_bound(q)
        self.assertEqual((res, box[0]), (77, 77))

    def test_leaf_call_old_cons_closed_before_old_dst(self):
        events = []

        class Tok:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def leaf(x, n):
            if n <= 0:
                return 1
            return leaf(x, n - 1) + 1

        def caller(q1, q2, n):
            r = q1.pop()
            r = leaf(q2.pop(), n)
            events.append("after")
            return r

        for _ in range(12000):
            leaf(0, 2)
        q1, q2 = [], []
        for _ in range(12000):
            q1.append(0)
            q2.append(0)
            caller(q1, q2, 2)
        events.clear()
        q1.append(Tok("old_r"))
        q2.append(Tok("arg"))
        res = caller(q1, q2, 2)
        self.assertEqual((res, events), (3, ["arg", "old_r", "after"]))

    def test_leaf_call_multi_arg_and_method_teardown_order(self):
        events = []

        class Tok:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

            def m(self, a, b, n):
                if n <= 0:
                    return 5
                return self.m(a, b, n - 1)

        def f(a, b, n):
            if n <= 0:
                return 4
            return f(a, b, n - 1)

        def caller_fn(q0, q1, q2):
            r = q0.pop()
            r = f(q1.pop(), q2.pop(), 2)
            events.append("after")
            return r

        def caller_meth(q0, q1, q2, q3):
            r = q0.pop()
            r = q1.pop().m(q2.pop(), q3.pop(), 2)
            events.append("after")
            return r

        base = Tok("keep")
        q0, q1, q2, q3 = [], [], [], []
        for _ in range(12000):
            f(0, 0, 2)
            base.m(0, 0, 2)
            q0.append(0); q1.append(0); q2.append(0)
            caller_fn(q0, q1, q2)
            q0.append(0); q1.append(base); q2.append(0); q3.append(0)
            caller_meth(q0, q1, q2, q3)

        events.clear()
        q0.append(Tok("old_r")); q1.append(Tok("a")); q2.append(Tok("b"))
        self.assertEqual(caller_fn(q0, q1, q2), 4)
        # Frame-exit order among args a/b is forward in PyJIT (DIV-GC-001) and
        # reverse in upstream CPython, but both must close all args before old_r.
        self.assertEqual(set(events[:2]), {"a", "b"})
        self.assertEqual(events[2:], ["old_r", "after"])

        events.clear()
        q0.append(Tok("old_r")); q1.append(Tok("self"))
        q2.append(Tok("a")); q3.append(Tok("b"))
        self.assertEqual(caller_meth(q0, q1, q2, q3), 5)
        self.assertEqual(set(events[:3]), {"self", "a", "b"})
        self.assertEqual(events[3:], ["old_r", "after"])

    def test_leaf_call_temp_fn_weakref_before_old_dst(self):
        events = []

        class Tok:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        ns = {}
        exec(
            "def leaf(x, n):\n"
            "    if n <= 0:\n"
            "        return 1\n"
            "    return leaf(x, n - 1) + 1\n",
            ns,
        )
        fn = ns["leaf"]

        def caller(qf, q1, q2, n):
            r = q1.pop()
            r = qf.pop()(q2.pop(), n)
            events.append("after")
            return r

        qf, q1, q2 = [], [], []
        for _ in range(12000):
            fn(0, 2)
            qf.append(fn); q1.append(0); q2.append(0)
            caller(qf, q1, q2, 2)

        events.clear()
        del ns["leaf"]
        ref = weakref.ref(fn, lambda _: events.append("wr_fn"))
        qf.append(fn)
        del fn
        q1.append(Tok("old_r"))
        q2.append(Tok("arg"))
        res = caller(qf, q1, q2, 0)
        self.assertIsNone(ref())
        self.assertEqual((res, events), (1, ["arg", "wr_fn", "old_r", "after"]))


class TestViterAdjZipTeardown(unittest.TestCase):
    """Virtual adjacent-zip must preserve two-slice teardown order for lists
    and tuples while keeping uncounted numeric loops fast."""

    def test_adj_zip_list_clear_del_order(self):
        state = [0]

        class Item:
            def __init__(self, n):
                self.n = n

            def __del__(self):
                state[0] = state[0] * 10 + self.n

        def hot(xs):
            for a, b in zip(xs[:-1], xs[1:]):
                xs[:] = ()
            return state[0]

        for _ in range(2000):
            hot([1, 2, 3, 4, 5, 6])
        state[0] = 0
        self.assertEqual(hot([Item(i) for i in range(1, 7)]), 1432)

    def test_adj_zip_tuple_and_list_del_order(self):
        log = []

        class V:
            def __init__(self, n):
                self.n = n

            def __del__(self):
                log.append(self.n)

        def run_tup(a):
            for x, y in zip(a[:-1], a[1:]):
                a = None
            log.append("after")
            x = y = None

        def run_lst(a):
            for x, y in zip(a[:-1], a[1:]):
                a = None
            log.append("after")
            x = y = None

        for _ in range(3000):
            run_tup((1, 2, 3, 4, 5))
            run_lst([1, 2, 3, 4, 5])

        log.clear()
        run_tup(tuple(V(i) for i in range(5)))
        self.assertEqual(log, [0, 2, 1, "after", 3, 4])

        log.clear()
        run_lst([V(i) for i in range(5)])
        self.assertEqual(log, [0, 2, 1, "after", 3, 4])

    def test_adj_zip_break_and_enumerate_del_order(self):
        log = []

        class V:
            def __init__(self, n):
                self.n = n

            def __del__(self):
                log.append(self.n)

        def run_break(a, stop_at):
            i = 0
            for x, y in zip(a[:-1], a[1:]):
                a = None
                if i == stop_at:
                    break
                i += 1
            log.append("after")
            x = y = None

        def run_enum(a):
            for i, p in enumerate(zip(a[:-1], a[1:])):
                a = None
            log.append("after")
            p = None

        for _ in range(3000):
            run_break([1, 2, 3, 4, 5], 10)
            run_break((1, 2, 3, 4, 5), 10)
            run_enum([1, 2, 3, 4, 5])
            run_enum((1, 2, 3, 4, 5))

        log.clear()
        run_break([V(i) for i in range(5)], 0)
        self.assertEqual(log, [4, 3, 2, "after", 0, 1])

        log.clear()
        run_break(tuple(V(i) for i in range(5)), 1)
        self.assertEqual(log, [4, 3, 0, "after", 1, 2])

        log.clear()
        run_enum([V(i) for i in range(5)])
        self.assertEqual(log, [0, 1, 2, "after", 4, 3])

        log.clear()
        run_enum(tuple(V(i) for i in range(5)))
        self.assertEqual(log, [0, 1, 2, "after", 4, 3])

    def test_adj_zip_uncounted_numeric_fast_path(self):
        def diffs(xs):
            total = 0
            for a, b in zip(xs[:-1], xs[1:]):
                total += b - a
            return total

        for _ in range(2000):
            self.assertEqual(diffs([1, 3, 6, 10]), 9)
            self.assertEqual(diffs((1, 3, 6, 10)), 9)
            self.assertEqual(diffs([]), 0)
            self.assertEqual(diffs([42]), 0)
            self.assertEqual(diffs((42,)), 0)


class TestViterZip2TeardownAndMaterialization(unittest.TestCase):
    """Virtual zip2 and enumerate must match CPython exhaustion teardown order
    and retain the current yielded pair across materialization."""

    def test_zip2_exhaustion_source_order_equal_and_unequal_lengths(self):
        events = []

        class Item:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def hot(xs, ys):
            n = 0
            for a, b in zip(xs, ys):
                xs = None
                ys = None
                n += 1
            events.append("after")
            return n

        for _ in range(2000):
            hot([0, 1, 2], [3, 4, 5])
            hot((0, 1, 2), (3, 4, 5))

        # Equal lengths: xs exhausts first -> left before right
        events.clear()
        n = hot([Item("left"), 1, 2], [Item("right"), 3, 4])
        self.assertEqual((n, events), (3, ["left", "right", "after"]))

        # Equal lengths (tuples)
        events.clear()
        n = hot((Item("left"), 1, 2), (Item("right"), 3, 4))
        self.assertEqual((n, events), (3, ["left", "right", "after"]))

        # Left shorter: xs exhausts first -> left before right
        events.clear()
        n = hot([Item("left"), 1], [Item("right"), 3, 4])
        self.assertEqual((n, events), (2, ["left", "right", "after"]))

        # Right shorter: ys exhausts first -> right before left
        events.clear()
        n = hot([Item("left"), 1, 2], [Item("right"), 3])
        self.assertEqual((n, events), (2, ["right", "left", "after"]))

    def test_zip2_break_teardown_order_right_before_left(self):
        events = []

        class Item:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def hot(xs, ys, stop):
            n = 0
            for a, b in zip(xs, ys):
                xs = None
                ys = None
                n += 1
                if n == stop:
                    break
            events.append("after")
            return n

        for _ in range(2000):
            hot([0, 1, 2], [3, 4, 5], 10)
            hot([0, 1, 2], [3, 4, 5], 1)

        events.clear()
        n = hot([0, Item("L1"), 2], [3, Item("R1"), 5], 1)
        self.assertEqual((n, events), (1, ["R1", "L1", "after"]))

    def test_zip2_materialize_on_exception_retains_lz_result(self):
        events = []

        class Item:
            def __del__(self):
                events.append("del")

        def hot(xs, ys, div):
            total = 0
            for a, b in zip(xs, ys):
                xs[0] = None
                try:
                    total += b // div
                except ZeroDivisionError:
                    events.append("handler")
                    a = None
                    events.append("cleared")
                    break
            events.append("done")
            return total

        for _ in range(2000):
            hot([0, 1, 2], [4, 5, 6], 2)
        events.clear()
        res = hot([Item(), 1, 2], [4, 5, 6], 0)
        self.assertEqual((res, events), (0, ["handler", "cleared", "del", "done"]))

    def test_zip2_materialize_retains_second_element_too(self):
        events = []

        class Item:
            def __del__(self):
                events.append("del")

        def hot(xs, ys, div):
            total = 0
            for a, b in zip(xs, ys):
                ys[0] = None
                try:
                    total += a // div
                except ZeroDivisionError:
                    events.append("handler")
                    b = None
                    events.append("cleared")
                    break
            events.append("done")
            return total

        for _ in range(2000):
            hot([4, 5, 6], [0, 1, 2], 2)
        events.clear()
        res = hot([4, 5, 6], [Item(), 1, 2], 0)
        self.assertEqual((res, events), (0, ["handler", "cleared", "del", "done"]))

    def test_enum_materialize_on_exception_retains_en_result(self):
        events = []

        class Item:
            def __del__(self):
                events.append("del")

        def hot(xs, div):
            total = 0
            for i, a in enumerate(xs):
                xs[0] = None
                try:
                    total += (i + 1) // div
                except ZeroDivisionError:
                    events.append("handler")
                    a = None
                    events.append("cleared")
                    break
            events.append("done")
            return total

        for _ in range(2000):
            hot([0, 1, 2], 1)
        events.clear()
        res = hot([Item(), 1, 2], 0)
        self.assertEqual((res, events), (0, ["handler", "cleared", "del", "done"]))


class TestIsInstanceTupleProxyClass(unittest.TestCase):
    """Tuple isinstance fast paths must not skip custom __class__ evaluation
    on earlier non-matching tuple elements."""

    def test_isinstance_dynamic_tuple2_proxy_raises(self):
        events = []

        class Proxy:
            @property
            def __class__(self):
                events.append("read")
                raise LookupError("boom")

        def check(v, ts):
            return isinstance(v, ts)

        ts = (int, object)
        for _ in range(5000):
            self.assertTrue(check(object(), ts))
            self.assertTrue(check(1, ts))

        events.clear()
        with self.assertRaisesRegex(LookupError, "boom"):
            check(Proxy(), ts)
        self.assertEqual(events, ["read"])

    def test_isinstance_const_tuple2_and_tuple3_proxy_raises(self):
        events = []

        class Proxy:
            @property
            def __class__(self):
                events.append("read")
                raise LookupError("boom")

        def check2(v):
            return isinstance(v, (int, object))

        def check3(v):
            return isinstance(v, (int, str, object))

        for _ in range(5000):
            self.assertTrue(check2(object()))
            self.assertTrue(check3(object()))

        events.clear()
        with self.assertRaisesRegex(LookupError, "boom"):
            check2(Proxy())
        self.assertEqual(events, ["read"])

        events.clear()
        with self.assertRaisesRegex(LookupError, "boom"):
            check3(Proxy())
        self.assertEqual(events, ["read"])

    def test_isinstance_tuple_element_ordering_with_proxy(self):
        events = []

        class Proxy:
            @property
            def __class__(self):
                events.append("read")
                raise LookupError("boom")

        def check(v, ts):
            return isinstance(v, ts)

        for _ in range(5000):
            self.assertFalse(check(object(), (Proxy, int)))
            self.assertFalse(check("x", (int, Proxy)))
            self.assertFalse(check(1, ()))
            self.assertTrue(check(1, (int,)))

        # Element 0 exact match short-circuits without reading __class__
        events.clear()
        self.assertTrue(check(Proxy(), (Proxy, int)))
        self.assertEqual(events, [])

        # Element 0 miss must read __class__ before matching element 1 (Proxy)
        events.clear()
        with self.assertRaisesRegex(LookupError, "boom"):
            check(Proxy(), (int, Proxy))
        self.assertEqual(events, ["read"])

        # Empty tuple never reads __class__
        events.clear()
        self.assertFalse(check(Proxy(), ()))
        self.assertEqual(events, [])

        # Single-element non-matching tuple reads __class__
        events.clear()
        with self.assertRaisesRegex(LookupError, "boom"):
            check(Proxy(), (int,))
        self.assertEqual(events, ["read"])

    def test_isinstance_proxy_returning_matching_class_runs_side_effect(self):
        events = []

        class FakeInt:
            @property
            def __class__(self):
                events.append("read")
                return int

        def check_dyn(v, ts):
            return isinstance(v, ts)

        def check_const(v):
            return isinstance(v, (int, object))

        ts = (int, object)
        for _ in range(5000):
            self.assertTrue(check_dyn(object(), ts))
            self.assertTrue(check_const(object()))

        events.clear()
        self.assertTrue(check_dyn(FakeInt(), ts))
        self.assertEqual(events, ["read"])

        events.clear()
        self.assertTrue(check_const(FakeInt()))
        self.assertEqual(events, ["read"])


if __name__ == "__main__":
    unittest.main()
