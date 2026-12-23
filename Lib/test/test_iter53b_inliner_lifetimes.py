"""Regression tests for Track 53B inliner, viter, PEA, and dict-items lifetime fixes."""

from collections import deque
import sys
import unittest


class TestMode0AttrWriteDisplacedOwners(unittest.TestCase):
    """Astra #2: Mode-0 attribute writes must not defer displaced-owner __del__."""

    def test_dict_multi_write_displaced_owner_order(self):
        events = []

        class Box:
            pass

        box = Box()

        class Victim:
            def __del__(self):
                events.append(box.second)
                box.second = 99

        def update(obj, value):
            obj.first = value
            obj.second = value
            return value

        def hot(obj):
            return update(obj, 11)

        box.first = 0
        box.second = 7
        for _ in range(12000):
            hot(box)
        box.first = Victim()
        box.second = 7
        res = hot(box)
        self.assertEqual((res, box.second, events), (11, 11, [7]))

    def test_slots_multi_write_displaced_owner_order(self):
        events = []

        class Box:
            __slots__ = ("x", "y")

            def update(self, a, b):
                self.x = a
                self.y = b
                return a

        box = Box()

        class Victim:
            def __del__(self):
                events.append((sys._getframe(1).f_code.co_name, box.y))
                box.y = 99

        def invoke(obj):
            return obj.update(1, 2)

        box.x = box.y = 0
        for _ in range(12000):
            invoke(box)
        box.y = 0
        box.x = Victim()
        res = invoke(box)
        self.assertEqual((res, box.y, events), (1, 2, [("update", 0)]))

    def test_single_dict_write_del_mutates_callee_local(self):
        log = []

        class Old:
            def __del__(self):
                f = sys._getframe(1)
                log.append(f.f_code.co_name)
                if f.f_code.co_name == "put":
                    f.f_locals["v"] = 99

        class A:
            pass

        def put(a, v):
            a.x = v
            return v

        def caller(a):
            return put(a, 7)

        a = A()
        for _ in range(3000):
            caller(a)
        a.x = Old()
        res = caller(a)
        self.assertEqual((res, log), (99, ["put"]))

    def test_single_slot_write_del_mutates_callee_local_and_null_init(self):
        log = []

        class Old:
            def __del__(self):
                f = sys._getframe(1)
                log.append(f.f_code.co_name)
                if f.f_code.co_name == "put_slot":
                    f.f_locals["v"] = 88

        class S:
            __slots__ = ("x",)

        def put_slot(s, v):
            s.x = v
            return v

        def caller(s):
            return put_slot(s, 5)

        # Warm on both uninitialized (PyValue_NULL) and initialized slots.
        for _ in range(3000):
            s = S()
            self.assertEqual(caller(s), 5)
            self.assertEqual(caller(s), 5)

        s = S()
        s.x = Old()
        res = caller(s)
        self.assertEqual((res, log), (88, ["put_slot"]))


class TestMode1TakenBranchDrainLineno(unittest.TestCase):
    """Astra #6: taken-branch closes in Mode-1 must report the branch line, not skipped line."""

    def test_branch_truth_plain_taken_branch_lineno(self):
        seen = []
        armed = False

        class Plain:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_lineno - fr.f_code.co_firstlineno))

        def inner(box):
            if not box.pop():
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner(box)
            return acc

        for _ in range(2000):
            hot([Plain(), None] * 2, 4)
        armed = True
        res = hot([Plain()], 1)
        self.assertEqual(res, 20)
        self.assertEqual(seen, [("inner", 1)])

    def test_branch_truth_plain_fallthrough_and_shared_refcnt(self):
        seen = []
        armed = False

        class Plain:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_lineno - fr.f_code.co_firstlineno))

        def inner_fall(box):
            if box.pop():
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner_fall(box)
            return acc

        for _ in range(2000):
            hot([Plain(), None] * 2, 4)
        armed = True
        p_shared = Plain()
        self.assertEqual(hot([p_shared], 1), 10)
        self.assertEqual(seen, [])
        self.assertEqual(hot([Plain()], 1), 10)
        self.assertEqual(seen, [("inner_fall", 1)])
        armed = False
        del p_shared

    def test_testbranch_none_taken_branch_lineno(self):
        seen = []
        armed = False

        class Obj:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_lineno - fr.f_code.co_firstlineno))

        def inner(box):
            if box.pop() is None:
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner(box)
            return acc

        for _ in range(2000):
            hot([Obj(), None] * 2, 4)
        armed = True
        res = hot([Obj()], 1)
        self.assertEqual(res, 20)
        self.assertEqual(seen, [("inner", 1)])

    def test_branch_truth_deque_taken_branch_lineno(self):
        seen = []
        armed = False

        class Item:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_lineno - fr.f_code.co_firstlineno))

        def inner(box):
            if not box.pop():
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner(box)
            return acc

        for _ in range(2000):
            hot([deque([1]), deque()] * 2, 4)
        armed = True
        res = hot([deque([Item()])], 1)
        self.assertEqual(res, 20)
        self.assertEqual(seen, [("inner", 1)])

    def test_testbranch_set_contains_taken_branch_lineno(self):
        seen = []
        armed = False

        class Elem:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_lineno - fr.f_code.co_firstlineno))

        def inner(box):
            if "hit" not in box.pop():
                return 10
            return 20

        def hot(box, n):
            acc = 0
            for _ in range(n):
                acc += inner(box)
            return acc

        for _ in range(2000):
            hot([{"hit"}, {"miss"}] * 2, 4)
        armed = True
        res = hot([{"hit", Elem()}], 1)
        self.assertEqual(res, 20)
        self.assertEqual(seen, [("inner", 1)])


class TestNullValueObjectGuardSafety(unittest.TestCase):
    """Opus #1 sibling: val.Present must precede val.IsObject in inliner & viter."""

    def test_inlined_unbound_local_raises_without_segfault(self):
        class Box:
            __slots__ = ("x",)

            def __init__(self, x):
                self.x = x

        def inner(flag):
            if flag:
                b = Box(1)
            return b.x

        def hot(flag):
            return inner(flag)

        for _ in range(4000):
            self.assertEqual(hot(True), 1)
        with self.assertRaises(UnboundLocalError):
            hot(False)

    def test_viter_slice_unbound_local_raises_without_segfault(self):
        def hot(flag):
            if flag:
                a = [1, 2, 3]
            total = 0
            for x in a[1:]:
                total += x
            return total

        for _ in range(4000):
            self.assertEqual(hot(True), 5)
        with self.assertRaises(UnboundLocalError):
            hot(False)


class TestViterLifetimes(unittest.TestCase):
    """Astra #7: adj_zip len==2 and tuple slice must preserve CPython element lifetimes."""

    def test_adj_zip_len2_retains_snapshot_across_body(self):
        events = []

        class Victim:
            def __del__(self):
                events.append("del")

        def hot(a):
            inside = -1
            for x, y in zip(a[:-1], a[1:]):
                a[0] = None
                x = None
                inside = len(events)
            return (inside, len(events))

        for _ in range(12000):
            hot([1, 2])
        events.clear()
        self.assertEqual(hot([Victim(), 2]), (0, 1))

    def test_tuple_slice_releases_excluded_elements_immediately(self):
        events = []

        class Excluded:
            def __del__(self):
                events.append("del")

        def hot_prefix(a):
            inside = -1
            for x in a[1:]:
                a = None
                inside = len(events)
            return (inside, len(events))

        def hot_suffix(a):
            inside = -1
            for x in a[:-1]:
                a = None
                inside = len(events)
            return (inside, len(events))

        def hot_full(a):
            inside = -1
            for x in a[:]:
                a = None
                inside = len(events)
            return (inside, len(events))

        for _ in range(12000):
            hot_prefix((0, 1, 2))
            hot_suffix((0, 1, 2))
            hot_full((0, 1, 2))

        events.clear()
        self.assertEqual(hot_prefix((Excluded(), 1, 2)), (1, 1))
        events.clear()
        self.assertEqual(hot_suffix((0, 1, Excluded())), (1, 1))
        events.clear()
        self.assertEqual(hot_full((Excluded(), 1, 2)), (0, 1))


class TestPeaInstanceTeardownOrder(unittest.TestCase):
    """Astra #8: PEA virtual instance teardown must match clear_slots/inline order."""

    def test_pea_slots_instance_del_order_ascending(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        class Pair:
            __slots__ = ("a", "b")

            def __init__(self, a, b):
                self.a = a
                self.b = b

        def kernel(a, b):
            p = Pair(a, b)
            r = p.a
            del a, b, r, p
            events.append("after")

        for _ in range(12000):
            kernel(1, 2)
        events.clear()
        kernel(Item("a"), Item("b"))
        self.assertEqual(events, ["a", "b", "after"])

    def test_pea_inherited_slots_instance_del_order(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        class Base:
            __slots__ = ("a", "b")

        class Sub(Base):
            __slots__ = ("c", "d")

            def __init__(self, a, b, c, d):
                self.a = a
                self.b = b
                self.c = c
                self.d = d

        def kernel(a, b, c, d):
            p = Sub(a, b, c, d)
            r = p.c
            del a, b, c, d, r, p
            events.append("after")

        for _ in range(12000):
            kernel(1, 2, 3, 4)
        events.clear()
        kernel(Item("a"), Item("b"), Item("c"), Item("d"))
        # subtype_dealloc clears Sub's slots (c, d) before Base's slots (a, b).
        self.assertEqual(events, ["c", "d", "a", "b", "after"])

    def test_pea_inline_values_instance_del_order_ascending(self):
        events = []

        class Item:
            __slots__ = ("name",)

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        class Box:
            def __init__(self, a, b):
                self.a = a
                self.b = b

        def kernel(a, b):
            p = Box(a, b)
            r = p.a
            del a, b, r, p
            events.append("after")

        for _ in range(12000):
            kernel(1, 2)
        events.clear()
        kernel(Item("a"), Item("b"))
        self.assertEqual(events, ["a", "b", "after"])


class TestDictItemsIterDiResultLifetime(unittest.TestCase):
    """Astra #9: fused ForIter.DictItemIter must preserve di_result lifetime semantics."""

    def test_dict_itemiter_retains_counted_value_in_di_result(self):
        log = []

        class V:
            def __del__(self):
                log.append("del")

        def step(d, it):
            for k, v in it:
                d[k] = None
                v = None
                log.append("body")

        for _ in range(3000):
            d = dict.fromkeys(range(10))
            step(d, iter(d.items()))

        log.clear()
        d = {0: V()}
        it = iter(d.items())
        step(d, it)
        log.append("after")
        del it
        self.assertEqual(log, ["body", "after", "del"])

    def test_dict_itemiter_unicode_and_general_stale_di_result(self):
        events = []

        class Value:
            def __del__(self):
                events.append("del")

        def consume(d, flag):
            it = iter(d.items())
            if flag:
                next(it)
                d["a"] = None
                events.append("before-loop")
            for k, v in it:
                if flag:
                    events.append(("body", k, v))
                    break
            events.append("before-close")
            del it
            events.append("after-close")

        warm = {f"k{i}": i for i in range(20)}
        for _ in range(5000):
            consume(warm, False)

        events.clear()
        consume({"a": Value(), "b": 2}, True)
        self.assertEqual(
            events,
            ["before-loop", "del", ("body", "b", 2), "before-close", "after-close"],
        )

    def test_dict_items_view_retains_counted_value_until_break_close(self):
        events = []

        class Value:
            def __del__(self):
                events.append("del")

        def consume(d, flag):
            acc = 0
            for k, v in d.items():
                if flag:
                    del d[k]
                    v = None
                    events.append("body")
                    break
                acc += 1
            events.append("after")

        for _ in range(5000):
            consume({"a": 1, "b": 2}, False)

        events.clear()
        consume({"a": Value(), "b": 2}, True)
        self.assertEqual(events, ["body", "del", "after"])

    def test_dict_items_view_retains_counted_key_and_mixed_entries(self):
        events = []

        class Key:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(("del", self.tag))

        def consume_break_on_second(d):
            for k, v in d.items():
                if v == 2:
                    del d[k]
                    k = None
                    events.append("body")
                    break
            events.append("after")

        for _ in range(5000):
            consume_break_on_second({"a": 1, "b": 3})

        events.clear()
        consume_break_on_second({"a": 1, Key("k2"): 2, "c": 3})
        self.assertEqual(events, ["body", ("del", "k2"), "after"])

    def test_dict_items_view_releases_counted_value_on_next_step(self):
        events = []

        class Value:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(("del", self.tag))

        def consume_all(d):
            for k, v in d.items():
                d[k] = None
                v = None
                events.append(("body", k))
            events.append("after")

        for _ in range(5000):
            consume_all({"a": 1, "b": 2})

        events.clear()
        consume_all({"a": Value("v1"), "b": Value("v2")})
        self.assertEqual(
            events,
            [("body", "a"), ("del", "v1"), ("body", "b"), ("del", "v2"), "after"],
        )


if __name__ == "__main__":
    unittest.main()
