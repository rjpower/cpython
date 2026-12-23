"""Regression tests for Track 55C: MJMatDesc.origin_cw / MJTransition,
Mode-0 aliased multi-write safety, _PyZip_RestoreResult, retire.h helpers,
MJEntryKind external entries, and RegCFG DropUnreachable + LIFO slot order."""

import gc
import sys
import unittest


class TestMode0AliasedMultiWrites(unittest.TestCase):
    """Live Hazard #5: Mode-0 multi-attr / multi-slot commit tails must bail
    cleanly when aliased writes would overwrite a newly stored counted value."""

    def test_aliased_dict_multi_write_counted_intermediate(self):
        events = []

        class Box:
            def __init__(self):
                self.x = 0
                self.y = 7

        box = Box()
        other = Box()

        class Victim:
            def __del__(self):
                fr = sys._getframe(1)
                events.append((fr.f_code.co_name, box.x, box.y))
                box.y = 99

        def write_pair(a, b, v):
            a.x = v
            v = 0
            b.x = 1
            return a.y

        def hot(a, b, q):
            return write_pair(a, b, q.pop())

        # Warm on non-aliased and aliased uncounted inputs so Mode-0 inlines.
        q = []
        for _ in range(8000):
            q.append(10)
            self.assertEqual(hot(box, other, q), 7)
            q.append(20)
            self.assertEqual(hot(box, box, q), 7)

        box.x = 0
        box.y = 7
        events.clear()
        q.append(Victim())
        res = hot(box, box, q)
        self.assertEqual(res, 99)
        self.assertEqual(box.x, 1)
        self.assertEqual(box.y, 99)
        self.assertEqual(events, [("write_pair", 1, 7)])

        # Non-aliased counted write stays valid and does not trigger __del__
        # while box.x holds the reference.
        box.x = 0
        box.y = 7
        other.x = 0
        events.clear()
        q.append(Victim())
        res2 = hot(box, other, q)
        self.assertEqual(res2, 7)
        self.assertEqual(events, [])
        box.x = 0
        self.assertEqual(len(events), 1)

    def test_aliased_slots_multi_write_counted_intermediate(self):
        events = []

        class SlotBox:
            __slots__ = ("x", "y")

            def __init__(self):
                self.x = 0
                self.y = 11

        box = SlotBox()
        other = SlotBox()

        class Victim:
            def __del__(self):
                fr = sys._getframe(1)
                events.append((fr.f_code.co_name, box.x, box.y))
                box.y = 77

        def write_slots(a, b, v):
            a.x = v
            v = 0
            b.x = 2
            return a.y

        def hot(a, b, q):
            return write_slots(a, b, q.pop())

        q = []
        for _ in range(8000):
            q.append(3)
            self.assertEqual(hot(box, other, q), 11)
            q.append(4)
            self.assertEqual(hot(box, box, q), 11)

        box.x = 0
        box.y = 11
        events.clear()
        q.append(Victim())
        res = hot(box, box, q)
        self.assertEqual(res, 77)
        self.assertEqual(box.x, 2)
        self.assertEqual(box.y, 77)
        self.assertEqual(events, [("write_slots", 2, 11)])

    def test_aliased_dict_multi_write_no_v_rebind_frame_order(self):
        events = []

        class Box:
            def __init__(self):
                self.x = 0
                self.tag = "init"

        box = Box()
        other = Box()

        class Victim:
            def __del__(self):
                events.append((sys._getframe(1).f_code.co_name, box.tag))
                box.tag = "dead"

        def put_twice(a, b, v):
            a.x = v
            b.x = 5
            return a.tag

        def hot(a, b, q):
            r = put_twice(a, b, q.pop())
            return r, box.tag

        q = []
        for _ in range(8000):
            q.append(1)
            self.assertEqual(hot(box, other, q), ("init", "init"))

        box.x = 0
        box.tag = "init"
        events.clear()
        q.append(Victim())
        r, tag_after = hot(box, box, q)
        self.assertEqual(r, "init")
        self.assertEqual(tag_after, "dead")
        self.assertEqual(len(events), 1)


class TestOriginCwTakenBranchDrain(unittest.TestCase):
    """MJMatDesc.origin_cw + MJTransition: taken-branch closes inside inlined
    vframes attribute __del__ f_lineno to the branch word, not the skipped
    lexical predecessor of resume_cw, and compile without bailing out."""

    def test_taken_branch_drain_lineno_and_monitoring(self):
        seen = []
        armed = False

        class Plain:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((
                        fr.f_code.co_name,
                        fr.f_lineno - fr.f_code.co_firstlineno,
                    ))

        def inner(box):
            if not box.pop():
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner(box)
            return acc

        for _ in range(3000):
            hot([Plain(), None] * 2, 4)

        armed = True
        res = hot([Plain()], 1)
        self.assertEqual(res, 20)
        self.assertEqual(seen, [("inner", 1)])

    def test_taken_branch_drain_enables_line_monitoring(self):
        lines = []
        tool_id = sys.monitoring.DEBUGGER_ID
        armed = False

        def on_line(code, lineno):
            if code is inner.__code__:
                lines.append(lineno - code.co_firstlineno)

        class ArmMon:
            def __del__(self):
                if armed:
                    sys.monitoring.use_tool_id(tool_id, "test55c_origin_cw")
                    sys.monitoring.register_callback(
                        tool_id, sys.monitoring.events.LINE, on_line
                    )
                    sys.monitoring.set_events(tool_id, sys.monitoring.events.LINE)

        def inner(box):
            if not box.pop():
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner(box)
            return acc

        for _ in range(3000):
            hot([ArmMon(), None] * 2, 4)

        armed = True
        try:
            res = hot([ArmMon()], 1)
            self.assertEqual(res, 20)
            self.assertIn(3, lines)
        finally:
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.LINE, None
            )
            try:
                sys.monitoring.free_tool_id(tool_id)
            except ValueError:
                pass

    def test_taken_branch_is_none_close_lineno(self):
        seen = []
        armed = False

        class Token:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((
                        fr.f_code.co_name,
                        fr.f_lineno - fr.f_code.co_firstlineno,
                    ))

        def check_none(box):
            if box.pop() is None:
                return 1
            return 2

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += check_none(box)
            return acc

        for _ in range(3000):
            hot([Token(), None] * 2, 4)

        armed = True
        self.assertEqual(hot([Token()], 1), 2)
        self.assertEqual(seen, [("check_none", 1)])


class TestZipRestoreResultAndRetire(unittest.TestCase):
    """_PyZip_RestoreResult + retire.h zip2 & leaf retirement order."""

    def test_viter_zip2_materialize_retains_result(self):
        events = []

        class Item:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def probe(xs, ys, observe):
            out = []
            for a, b in zip(xs, ys):
                if observe:
                    _ = sys._getframe().f_locals
                events.append(("body", a.tag, b.tag))
                out.append((a.tag, b.tag))
            events.append("after_loop")
            return out

        for _ in range(3000):
            xs = [Item("a0"), Item("a1")]
            ys = [Item("b0"), Item("b1")]
            probe(xs, ys, False)
            del xs, ys

        events.clear()
        xs = [Item("x0"), Item("x1")]
        ys = [Item("y0"), Item("y1")]
        res = probe(xs, ys, True)
        self.assertEqual(res, [("x0", "y0"), ("x1", "y1")])
        # Materialized zip object retains (x0, y0) until next zip_next() and
        # (x1, y1) until zip_dealloc() at loop exit; elements held by xs/ys
        # stay alive until xs/ys are released.
        self.assertNotIn("x0", events)
        self.assertNotIn("y0", events)
        del xs, ys
        gc.collect()
        self.assertCountEqual(
            [e for e in events if isinstance(e, str) and e != "after_loop"],
            ["x0", "x1", "y0", "y1"],
        )

    def test_viter_zip2_unequal_lengths_teardown_order(self):
        order = []

        class SeqItem:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                order.append(self.name)

        def run_zip_first(use_items):
            total = 0
            xs = [SeqItem("x0"), 1] if use_items else [1, 2]
            ys = [SeqItem("y0"), 2, 3] if use_items else [3, 4, 5]
            for a, b in zip(xs, ys):
                xs = None
                ys = None
                a = None
                b = None
                total += 1
            order.append("done")
            return total

        def run_zip_second(use_items):
            total = 0
            xs = [SeqItem("x0"), 1, 2] if use_items else [1, 2, 3]
            ys = [SeqItem("y0"), 2] if use_items else [4, 5]
            for a, b in zip(xs, ys):
                xs = None
                ys = None
                a = None
                b = None
                total += 1
            order.append("done")
            return total

        for _ in range(3000):
            run_zip_first(False)
            run_zip_second(False)

        # Case 1: len(xs) <= len(ys) -> xs exhausted first (mj_retire_zip2_first)
        order.clear()
        self.assertEqual(run_zip_first(True), 2)
        self.assertEqual(order, ["x0", "y0", "done"])

        # Case 2: len(xs) > len(ys) -> ys exhausted second (mj_retire_zip2_second)
        order.clear()
        self.assertEqual(run_zip_second(True), 2)
        self.assertEqual(order, ["y0", "x0", "done"])

    def test_viter_zip2_break_and_exception(self):
        def run_break(xs, ys, stop_at):
            out = []
            for a, b in zip(xs, ys):
                out.append((a, b))
                if a == stop_at:
                    break
            return out

        def run_exc(xs, ys):
            out = []
            for a, b in zip(xs, ys):
                if a == 2:
                    raise ValueError("boom")
                out.append((a, b))
            return out

        for _ in range(3000):
            self.assertEqual(run_break([1, 2, 3], [4, 5, 6], 2), [(1, 4), (2, 5)])
            self.assertEqual(run_exc([1, 3], [4, 5]), [(1, 4), (3, 5)])

        with self.assertRaisesRegex(ValueError, "boom"):
            run_exc([1, 2, 3], [4, 5, 6])

    def test_leaf_call_retire_order_old_cons_before_old_dst(self):
        log = []

        class Track:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                log.append(self.name)

        def leaf(x, n):
            if n <= 0:
                return 1
            return leaf(x, n - 1) + 1

        def caller(q1, q2, n):
            res = q1.pop()
            res = leaf(q2.pop(), n)
            log.append("after")
            return res

        for _ in range(4000):
            leaf(0, 2)
        q1, q2 = [], []
        for _ in range(4000):
            q1.append(0)
            q2.append(0)
            self.assertEqual(caller(q1, q2, 2), 3)

        log.clear()
        q1.append(Track("old_dst"))
        q2.append(Track("arg"))
        self.assertEqual(caller(q1, q2, 2), 3)
        self.assertEqual(log, ["arg", "old_dst", "after"])


class TestRegCfgDropUnreachableAndLifo(unittest.TestCase):
    """RegCFG _PyRegPass_DropUnreachable + LIFO temp-slot ordering verifier."""

    def test_dead_except_and_except_star_lowering(self):
        def dead_except():
            try:
                pass
            except Exception:
                for x in (1, 2):
                    if x == 1:
                        return x
            return 123

        def dead_except_star():
            out = 456
            try:
                pass
            except* ValueError:
                for x in (1, 2):
                    out = x
            return out

        for _ in range(2000):
            self.assertEqual(dead_except(), 123)
            self.assertEqual(dead_except_star(), 456)

    def test_nested_loop_f_lineno_jump_lifo_teardown(self):
        log = []

        class Iter:
            def __init__(self, name):
                self.name = name

            def __iter__(self):
                return self

            def __next__(self):
                return 1

            def __del__(self):
                log.append(self.name)

        def nested3():
            for _a in Iter("outer"):
                for _b in Iter("middle"):
                    for _c in Iter("inner"):
                        return 0
            return 1

        def trace(frame, event, arg):
            if (
                frame.f_code is nested3.__code__
                and event == "line"
                and frame.f_lineno == nested3.__code__.co_firstlineno + 4
            ):
                frame.f_lineno += 1
            return trace

        sys.settrace(trace)
        try:
            self.assertEqual(nested3(), 1)
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["inner", "middle", "outer"])


if __name__ == "__main__":
    unittest.main()
