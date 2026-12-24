"""Regression tests for Round-15 Method-JIT viter, async-gen, and inliner fixes."""

import os
import sys
import unittest


class TestViterTempSeqOwnership(unittest.TestCase):
    """Virtual-iterator planning must never elide consumers of temporary sequences."""

    def test_slice_temp_list_and_tuple_no_leak(self):
        counts = {"a": 0, "b": 0, "c": 0, "d": 0}

        class Tok:
            def __init__(self, tag, val):
                self.tag = tag
                self.val = val

            def __del__(self):
                counts[self.tag] += 1

        def slice_temps(k):
            acc = 0
            for x in [Tok("a", k), Tok("b", k + 1)][0:1]:
                acc += x.val
            for x in (Tok("c", k + 2), Tok("d", k + 3))[0:2]:
                acc += x.val
            return acc

        total = 0
        for i in range(400):
            total += slice_temps(i)
        self.assertEqual(
            (counts["a"], counts["b"], counts["c"], counts["d"], total),
            (400, 400, 400, 400, 241400),
        )

    def test_enum_and_zip_temp_seq1_no_leak(self):
        counts = {"e1": 0, "e2": 0, "z1": 0, "z2": 0}

        class Tok:
            def __init__(self, tag, val):
                self.tag = tag
                self.val = val

            def __del__(self):
                counts[self.tag] += 1

        def iter_temps(k, start):
            acc = 0
            for i, x in enumerate([Tok("e1", k), Tok("e2", k + 1)]):
                acc += i + x.val
            for i, x in enumerate([Tok("e1", k)], start):
                acc += i + x.val
            ys = [10, 20]
            for a, b in zip([Tok("z1", k), Tok("z2", k + 1)], ys):
                acc += a.val + b
            return acc

        total = 0
        for i in range(300):
            total += iter_temps(i, 5)
        self.assertEqual(counts["e1"], 600)
        self.assertEqual(counts["e2"], 300)
        self.assertEqual(counts["z1"], 300)
        self.assertEqual(counts["z2"], 300)
        self.assertGreater(total, 0)


class TestAsyncForLateMonitoringMethodJit(unittest.TestCase):
    """Method-JIT SendAsyncGenStep must deliver late-armed BRANCH_LEFT events."""

    @staticmethod
    def _drive(coro):
        try:
            coro.send(None)
        except StopIteration as e:
            return e.value
        raise AssertionError("unexpected suspend")

    def test_async_for_late_branch_left(self):
        mon = sys.monitoring
        E = mon.events
        tid = next(i for i in range(6) if mon.get_tool(i) is None)

        async def agen(n, arm_at, arm_fn):
            for i in range(n):
                if i == arm_at:
                    arm_fn()
                yield i

        async def consumer(g):
            total = 0
            async for x in g:
                total += x
            return total

        for _ in range(300):
            self._drive(consumer(agen(4, -1, None)))

        code = consumer.__code__
        events = []
        mon.use_tool_id(tid, "iter58a_async_late_bl")
        try:
            mon.register_callback(
                tid, E.BRANCH_LEFT,
                lambda c, s, d: events.append(s < d) if c is code else None,
            )
            res = self._drive(
                consumer(
                    agen(5, 2, lambda: mon.set_local_events(tid, code, E.BRANCH_LEFT))
                )
            )
        finally:
            mon.set_local_events(tid, code, 0)
            mon.register_callback(tid, E.BRANCH_LEFT, None)
            mon.free_tool_id(tid)
        self.assertEqual((res, len(events), events), (10, 3, [True, True, True]))

    def test_async_for_late_branch_left_raises(self):
        mon = sys.monitoring
        E = mon.events
        tid = next(i for i in range(6) if mon.get_tool(i) is None)

        class Boom(Exception):
            pass

        async def agen(n, arm_at, arm_fn):
            for i in range(n):
                if i == arm_at:
                    arm_fn()
                yield i

        async def consumer(g):
            total = 0
            async for x in g:
                total += x
            return total

        for _ in range(300):
            self._drive(consumer(agen(3, -1, None)))

        code = consumer.__code__
        mon.use_tool_id(tid, "iter58a_async_late_bl_raise")
        try:
            def cb(c, s, d):
                if c is code:
                    raise Boom("from_branch_left")

            mon.register_callback(tid, E.BRANCH_LEFT, cb)
            with self.assertRaisesRegex(Boom, "from_branch_left"):
                self._drive(
                    consumer(
                        agen(5, 1, lambda: mon.set_local_events(tid, code, E.BRANCH_LEFT))
                    )
                )
        finally:
            mon.set_local_events(tid, code, 0)
            mon.register_callback(tid, E.BRANCH_LEFT, None)
            mon.free_tool_id(tid)


class TestInlinerBinaryOpCloseOrder(unittest.TestCase):
    """Mode-0, Mode-1, and reflected BinaryOp close rhs then lhs before dst write."""

    def test_mode0_binary_add_close_order(self):
        log = []

        class Tok:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                d = f.f_locals.get("dst", "NONE")
                log.append((self.tag, d.tag if isinstance(d, Tok) else d))

            def __add__(self, other):
                return 42

        def f(n):
            last = None
            for _ in range(n):
                log.clear()
                dst = Tok("old_dst")
                dst = Tok("lhs") + Tok("rhs")
                last = (dst, tuple(log))
                self.assertEqual([t for t, _ in log], ["rhs", "lhs", "old_dst"])
            return last

        last = f(600)
        self.assertEqual(last[0], 42)
        if os.environ.get("PYTHON_JIT") == "always":
            self.assertEqual(
                last[1],
                (("rhs", "old_dst"), ("lhs", "old_dst"), ("old_dst", 42)),
            )

    def test_mode1_binary_add_and_predrain_close_order(self):
        log = []

        class Box:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

        class Victim:
            __slots__ = ("tag",)

            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                d = f.f_locals.get("dst", "NONE")
                log.append((self.tag, d.tag if isinstance(d, Tok) else d))

        class Rhs:
            __slots__ = ("tag",)

            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                d = f.f_locals.get("dst", "NONE")
                log.append((self.tag, d.tag if isinstance(d, Tok) else d))

        class Tok:
            __slots__ = ("tag", "box", "flag")

            def __init__(self, tag, box=None, flag=False):
                self.tag = tag
                self.box = box
                self.flag = flag

            def __del__(self):
                f = sys._getframe(1)
                d = f.f_locals.get("dst", "NONE")
                log.append((self.tag, d.tag if isinstance(d, Tok) else d))

            def __add__(self, other):
                b = self.box
                if b is not None:
                    v = b.v
                    b.v = 0
                if self.flag:
                    return -1
                return 42

        def run_mode1(n, box, flag):
            last = None
            for _ in range(n):
                log.clear()
                dst = Tok("old_dst")
                dst = Tok("lhs", box, flag) + Rhs("rhs")
                last = (dst, tuple(log))
                self.assertEqual(
                    [t for t, _ in log[-3:]],
                    ["rhs", "lhs", "old_dst"],
                )
            return last

        for _ in range(100):
            res_m1, ev_m1 = run_mode1(20, Box(0), False)

        self.assertEqual(res_m1, 42)
        if os.environ.get("PYTHON_JIT") == "always":
            self.assertEqual(
                ev_m1,
                (("rhs", "old_dst"), ("lhs", "old_dst"), ("old_dst", 42)),
            )

        # Exercise both callee pre-drain (Victim) AND operand pre-deliver drain (rhs, lhs).
        res_v, ev_v = run_mode1(1, Box(Victim("victim")), False)
        self.assertEqual(res_v, 42)
        self.assertEqual([t for t, _ in ev_v], ["victim", "rhs", "lhs", "old_dst"])
        if os.environ.get("PYTHON_JIT") == "always":
            self.assertEqual(
                ev_v,
                (
                    ("victim", "old_dst"),
                    ("rhs", "old_dst"),
                    ("lhs", "old_dst"),
                    ("old_dst", 42),
                ),
            )


class TestNestedMode1PreDeliverDrain(unittest.TestCase):
    """Nested Mode-1-in-Mode-1 returns must drain inner finalizers before outer write."""

    def test_nested_mode1_temp_and_const_returns(self):
        log = []

        class OldObj:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(("old_del", self.tag))

        class Victim:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                x = f.f_locals.get("x", "MISS")
                log.append(("victim_del", self.tag, f.f_code.co_name, getattr(x, "tag", x)))

        class Box:
            def __init__(self, v):
                self.v = v

        def inner(box, n):
            v = box.v
            box.v = 0
            if n < 0:
                return -1
            return n + 1000

        def outer(box, old_box, n):
            x = old_box.v
            old_box.v = 0
            x = inner(box, n)
            if n < -100:
                return -2
            return x

        def caller(box, old_box, n):
            return outer(box, old_box, n)

        for i in range(800):
            caller(Box(0), Box(0), i % 5)
            caller(Box(0), Box(0), -1)

        log.clear()
        res = caller(Box(Victim(99)), Box(OldObj(7)), 7)
        self.assertEqual(
            (res, log),
            (1007, [("victim_del", 99, "outer", 7), ("old_del", 7)]),
        )

        # Also exercise the const-return branch (`return -1`) with a dying local.
        log.clear()
        res_const = caller(Box(Victim(88)), Box(OldObj(5)), -1)
        self.assertEqual(
            (res_const, log),
            (-1, [("victim_del", 88, "outer", 5), ("old_del", 5)]),
        )

    def test_nested_mode1_fresh_closure_del_sees_old_outer_local(self):
        log = []

        class OldObj:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(("old_del", self.tag))

        class Victim:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                x = f.f_locals.get("x", "MISS")
                log.append(("victim_del", self.tag, f.f_code.co_name, getattr(x, "tag", x)))

        class Box:
            def __init__(self, v):
                self.v = v

        def make_inner(box):
            cap = box.v
            box.v = 0

            def inner(n):
                if n < 0:
                    return cap
                return n + 50

            return inner

        def outer(box, old_box, n):
            x = old_box.v
            old_box.v = 0
            x = make_inner(box)(n)
            return x

        def caller(box, old_box, n):
            return outer(box, old_box, n)

        for i in range(800):
            caller(Box(0), Box(0), i % 5)

        log.clear()
        res = caller(Box(Victim(42)), Box(OldObj(3)), 7)
        self.assertEqual(
            (res, log),
            (57, [("victim_del", 42, "outer", 3), ("old_del", 3)]),
        )

    def test_nested_mode1_init_predrain(self):
        log = []

        class OldObj:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(("old_del", self.tag))

        class Victim:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                x = f.f_locals.get("x", "MISS")
                log.append(("victim_del", self.tag, f.f_code.co_name, getattr(x, "tag", x)))

        class Box:
            def __init__(self, v):
                self.v = v

        class Pt:
            __slots__ = ("a",)

            def __init__(self, box, n):
                v = box.v
                box.v = 0
                self.a = n + 1

        def outer(box, old_box, n):
            x = old_box.v
            old_box.v = 0
            x = Pt(box, n)
            return x.a

        def caller(box, old_box, n):
            return outer(box, old_box, n)

        for i in range(800):
            caller(Box(0), Box(0), i % 5)

        log.clear()
        res = caller(Box(Victim(11)), Box(OldObj(9)), 4)
        self.assertEqual(
            (res, log),
            (5, [("victim_del", 11, "outer", 9), ("old_del", 9)]),
        )


if __name__ == "__main__":
    unittest.main()
