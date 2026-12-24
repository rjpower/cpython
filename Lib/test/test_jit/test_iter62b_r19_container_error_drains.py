"""Regression tests for PyJIT Iter 62 Track 62B:
Round-19 container mutation & C-loop error-path finalizer drains:
1. Opus R19-3: dict.update(**kw) vectorcall keyword loop, dict(seq, **kw),
   and frozendict(seq, **kw) drain pending finalizers after each key insert.
2. Opus R19-4: set.difference_update, set.__isub__, set.symmetric_difference_update
   (set, frozenset, dict, frozendict, iterable), and set.__ixor__ drain evicted
   elements synchronously after each discard (including when lookup key is an
   inline int51 or rc > 1 object), plus per-element draining in container clear
   and list slice deletion (list.clear, del lst[:], del lst[:k], set.clear,
   dict.clear).
3. Neon R19-03: C-loop error paths in BytesIO.writelines, math.fsum,
   bytearray(it), dict.fromkeys(it), frozendict.fromkeys(it), csv.writerows(it),
   plus sibling error paths (csv.writerow, math.prod, math.sumprod,
   collections.Counter / _count_elements, set(it), set.update(it),
   set.difference_update(it), array, bytes, bytearray.extend, StringIO.writelines)
   match upstream CPython item/iterator teardown and weakref order.
"""

import array
import collections
import csv
import io
import math
import unittest
import weakref


class TestDictUpdateKwargsDrain(unittest.TestCase):

    def test_dict_update_kwargs_drains_per_key(self):
        log = []
        d = None

        class V:
            def __init__(self, i):
                self.i = i

            def __del__(self):
                log.append((self.i, tuple(type(v).__name__[0] for v in d.values())))

        def fresh():
            nonlocal d
            d = {k: V(i) for i, k in enumerate("abcd")}
            return d

        expected = [
            (0, ("i", "V", "V", "V")),
            (1, ("i", "i", "V", "V")),
            (2, ("i", "i", "i", "V")),
            (3, ("i", "i", "i", "i")),
        ]

        for fn in (
            lambda: fresh().update(a=1, b=2, c=3, d=4),
            lambda: fresh().update({"a": 1, "b": 2}, c=3, d=4),
            lambda: fresh().update(**{"a": 1, "b": 2, "c": 3, "d": 4}),
        ):
            log.clear()
            fn()
            self.assertEqual(log, expected)
            d = {}

    def test_dict_update_kwargs_reentrant_mutation(self):
        log = []
        d = {}

        class MutatingV:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append((self.tag, sorted(d.keys())))
                if self.tag == "a":
                    # Trigger resize and remove a future key during update(**kw).
                    for i in range(20):
                        d[f"extra_{i}"] = i
                    d.pop("c", None)

        d = {"a": MutatingV("a"), "b": MutatingV("b"), "c": MutatingV("c")}
        d.update(a=1, b=2, c=3)
        self.assertEqual(d["a"], 1)
        self.assertEqual(d["b"], 2)
        self.assertEqual(d["c"], 3)
        self.assertEqual(len(d), 23)
        # 'a' ran first before 'b' and 'c' were overwritten; 'c' was popped
        # inside a.__del__ and ran before 'b' was overwritten by update().
        self.assertEqual([tag for tag, _ in log], ["a", "c", "b"])

    def test_dict_and_frozendict_vectorcall_pos_plus_kwargs_drain(self):
        for ctor in (dict, frozendict):
            log = []
            wr_b = None

            class V:
                def __init__(self, tag):
                    self.tag = tag

                def __del__(self):
                    log.append((self.tag, wr_b() is not None))

            def make_pairs():
                nonlocal wr_b
                a = V("a")
                b = V("b")
                wr_b = weakref.ref(b, lambda _: log.append(("b_wr",)))
                return [("a", a), ("b", b)]

            pairs = make_pairs()
            # Keep only the local list holding a and b until ctor consumes it.
            res = ctor(pairs.pop(0) and [] or [], a=0)  # sanity check
            self.assertEqual(res["a"], 0)
            log.clear()

            # Use a generator so a and b have refcount 1 inside the dict
            # before kwargs overwrite them one by one.
            def gen():
                nonlocal wr_b
                a = V("a")
                b = V("b")
                wr_b = weakref.ref(b, lambda _: log.append(("b_wr",)))
                yield ("a", a)
                del a
                yield ("b", b)
                del b

            res = ctor(gen(), a=1, b=2)
            self.assertEqual(res["a"], 1)
            self.assertEqual(res["b"], 2)
            self.assertEqual(log, [("a", True), ("b", True), ("b_wr",)])

    def test_dict_update_kwargs_hot_loop(self):
        log = []
        d = None

        class V:
            def __init__(self, i):
                self.i = i

            def __del__(self):
                log.append((self.i, len([v for v in d.values() if isinstance(v, int)])))

        def step():
            nonlocal d
            d = {"a": V(0), "b": V(1), "c": V(2)}
            d.update(a=10, b=20, c=30)
            d = None

        for _ in range(80):
            log.clear()
            step()
            self.assertEqual(log, [(0, 1), (1, 2), (2, 3)])


class TestSetDiffSymdiffDrain(unittest.TestCase):

    def test_difference_and_symdiff_drain_per_eviction(self):
        log = []
        s = None

        class HI(int):
            __slots__ = ()

            def __del__(self):
                log.append((int(self), len(s)))

        ops = [
            ("difference_update(set)", lambda x: x.difference_update({0, 1, 2, 3})),
            ("difference_update(frozenset)", lambda x: x.difference_update(frozenset({0, 1, 2, 3}))),
            ("difference_update(list)", lambda x: x.difference_update([0, 1, 2, 3])),
            ("difference_update(gen)", lambda x: x.difference_update(i for i in range(4))),
            ("isub(-=)", lambda x: x.__isub__({0, 1, 2, 3})),
            ("symdiff_update(set)", lambda x: x.symmetric_difference_update({0, 1, 2, 3})),
            ("symdiff_update(frozenset)", lambda x: x.symmetric_difference_update(frozenset({0, 1, 2, 3}))),
            ("symdiff_update(dict)", lambda x: x.symmetric_difference_update(dict.fromkeys(range(4)))),
            ("symdiff_update(frozendict)", lambda x: x.symmetric_difference_update(frozendict.fromkeys(range(4)))),
            ("symdiff_update(list)", lambda x: x.symmetric_difference_update([0, 1, 2, 3])),
            ("ixor(^=)", lambda x: x.__ixor__({0, 1, 2, 3})),
        ]

        for label, op in ops:
            with self.subTest(label=label):
                log.clear()
                s = {HI(k) for k in range(4)}
                op(s)
                self.assertEqual(log, [(0, 3), (1, 2), (2, 1), (3, 0)])
                s = None

    def test_difference_update_large_other_optimization_path(self):
        """Triggers the (len(other) >> 3) > len(so) intersection fast path:
        the temporary intersection set keeps elements alive until the loop ends
        (all observe len(s) == 0), matching upstream CPython."""
        log = []
        s = None

        class HI(int):
            __slots__ = ()

            def __del__(self):
                log.append((int(self), len(s)))

        large = set(range(100))
        s = {HI(k) for k in range(4)}
        s.difference_update(large)
        self.assertEqual(len(s), 0)
        self.assertEqual([n for _, n in log], [0, 0, 0, 0])
        self.assertEqual(sorted(i for i, _ in log), [0, 1, 2, 3])

        # Boundary: (32 >> 3) == 4 <= len(s) takes the direct discard loop.
        log.clear()
        s = {HI(k) for k in range(4)}
        s.difference_update(set(range(32)))
        self.assertEqual(len(s), 0)
        self.assertEqual([n for _, n in log], [3, 2, 1, 0])
        self.assertEqual(sorted(i for i, _ in log), [0, 1, 2, 3])

    def test_symdiff_reentrant_mutation_on_eviction(self):
        log = []
        s = None

        class HI(int):
            __slots__ = ()

            def __del__(self):
                log.append((int(self), len(s)))
                if int(self) == 0:
                    s.add(100)

        s = {HI(0), HI(1), HI(2)}
        s.symmetric_difference_update({0, 1, 2, 3})
        self.assertEqual(s, {3, 100})
        # After 0 is evicted (len==2), __del__ adds 100 -> len becomes 3;
        # then 1 is evicted (len==2), then 2 is evicted (len==1).
        self.assertEqual(log, [(0, 2), (1, 2), (2, 1)])

    def test_set_diff_symdiff_hot_loop(self):
        log = []
        s = None

        class HI(int):
            __slots__ = ()

            def __del__(self):
                log.append(len(s))

        def step():
            nonlocal s
            s = {HI(0), HI(1), HI(2)}
            s -= {0, 1, 2}
            s = {HI(0), HI(1), HI(2)}
            s ^= {0, 1, 2}
            s = None

        for _ in range(60):
            log.clear()
            step()
            self.assertEqual(log, [2, 1, 0, 2, 1, 0])


class TestContainerClearAndSliceDrain(unittest.TestCase):

    def test_list_clear_and_slice_delete_per_element_drain(self):
        for name, extra in (
            ("inline_clear", 0),
            ("heap_clear", 8),
            ("del_full_slice", 0),
            ("del_partial_slice", 2),
        ):
            with self.subTest(name=name):
                log = []
                wr_a = wr_b = None

                class X:
                    def __init__(self, tag):
                        self.tag = tag

                    def __del__(self):
                        log.append((self.tag, wr_a() is not None, wr_b() is not None))

                a, b = X("a"), X("b")
                wr_a = weakref.ref(a, lambda _: log.append(("a_wr",)))
                wr_b = weakref.ref(b, lambda _: log.append(("b_wr",)))
                lst = [a, b] + list(range(extra))
                del a, b
                if name in ("inline_clear", "heap_clear"):
                    lst.clear()
                elif name == "del_full_slice":
                    del lst[:]
                else:
                    del lst[:2]
                self.assertEqual(
                    log,
                    [("b", True, True), ("b_wr",), ("a", True, False), ("a_wr",)],
                )

    def test_set_clear_per_element_drain(self):
        for op_name, op in (
            ("clear", lambda s: s.clear()),
            ("diff_self", lambda s: s.difference_update(s)),
            ("symdiff_self", lambda s: s.symmetric_difference_update(s)),
            ("reinit", lambda s: s.__init__()),
        ):
            with self.subTest(op=op_name):
                log = []
                wr_a = wr_b = None

                class X:
                    def __init__(self, tag):
                        self.tag = tag

                    def __del__(self):
                        log.append((self.tag, wr_a() is not None, wr_b() is not None))

                a, b = X("a"), X("b")
                wr_a = weakref.ref(a, lambda _: log.append(("a_wr",)))
                wr_b = weakref.ref(b, lambda _: log.append(("b_wr",)))
                s = {a, b}
                del a, b
                op(s)
                self.assertEqual(len(log), 4)
                first_tag, f_a, f_b = log[0]
                self.assertTrue(f_a and f_b)
                self.assertEqual(log[1], (f"{first_tag}_wr",))
                second_tag, s_a, s_b = log[2]
                self.assertNotEqual(first_tag, second_tag)
                self.assertTrue(s_a if second_tag == "a" else s_b)
                self.assertFalse(s_b if second_tag == "a" else s_a)
                self.assertEqual(log[3], (f"{second_tag}_wr",))

    def test_dict_clear_combined_and_split_per_element_drain(self):
        class Holder:
            pass

        for mode in ("combined_int_keys", "combined_str_keys", "instance_dict"):
            with self.subTest(mode=mode):
                log = []
                wr_a = wr_b = None

                class X:
                    def __init__(self, tag):
                        self.tag = tag

                    def __del__(self):
                        log.append((self.tag, wr_a() is not None, wr_b() is not None))

                a, b = X("a"), X("b")
                wr_a = weakref.ref(a, lambda _: log.append(("a_wr",)))
                wr_b = weakref.ref(b, lambda _: log.append(("b_wr",)))
                if mode == "combined_int_keys":
                    d = {1: a, 2: b}
                elif mode == "combined_str_keys":
                    d = {"a": a, "b": b}
                else:
                    h = Holder()
                    h.a = a
                    h.b = b
                    d = h.__dict__
                del a, b
                d.clear()
                self.assertEqual(
                    log,
                    [("a", True, True), ("a_wr",), ("b", False, True), ("b_wr",)],
                )


class TestCLoopErrorPathDrains(unittest.TestCase):

    def _run_err_drain(self, consumer, *, prefix=(), make_bad=None):
        log = []
        wr_it = None

        if make_bad is None:
            class BadItem:
                def __hash__(self):
                    raise TypeError("unhashable")

                def __del__(self):
                    log.append(("item_del", wr_it() is not None))

            bad_cls = BadItem
        else:
            bad_cls = make_bad(lambda: log.append(("item_del", wr_it() is not None)))

        class PlainIter:
            def __init__(self):
                self.idx = 0

            def __iter__(self):
                return self

            def __next__(self):
                if self.idx < len(prefix):
                    v = prefix[self.idx]
                    self.idx += 1
                    return v
                if self.idx == len(prefix):
                    self.idx += 1
                    return bad_cls()
                raise StopIteration

        class Iterable:
            def __iter__(self):
                nonlocal wr_it
                it = PlainIter()
                wr_it = weakref.ref(it, lambda _: log.append(("it_wr",)))
                return it

        with self.assertRaises(Exception):
            consumer(Iterable())
        return log

    def test_r19_03_all_six_consumers_first_and_second_item(self):
        cases = [
            ("BytesIO.writelines", lambda x: io.BytesIO().writelines(x), (b"ok",)),
            ("math.fsum", lambda x: math.fsum(x), (1.5,)),
            ("bytearray", lambda x: bytearray(x), (65,)),
            ("dict.fromkeys", lambda x: dict.fromkeys(x), ("ok",)),
            ("frozendict.fromkeys", lambda x: frozendict.fromkeys(x), ("ok",)),
            ("csv.writerows", lambda x: csv.writer(io.StringIO()).writerows(x), (["a"],)),
        ]
        for name, consumer, prefix in cases:
            with self.subTest(consumer=name, when="first"):
                self.assertEqual(
                    self._run_err_drain(consumer),
                    [("item_del", True), ("it_wr",)],
                )
            with self.subTest(consumer=name, when="second"):
                self.assertEqual(
                    self._run_err_drain(consumer, prefix=prefix),
                    [("item_del", True), ("it_wr",)],
                )

    def test_sibling_c_loop_error_paths_match_cpython(self):
        def mk_unhashable_c(cb):
            class Bad:
                __hash__ = None

                def __del__(self):
                    cb()

            return Bad

        def mk_delim_str(cb):
            class Bad(str):
                def __new__(cls):
                    return super().__new__(cls, "a,b")

                def __del__(self):
                    cb()

            return Bad

        # Item closed and drained before iterator closes:
        item_before_it = [
            ("StringIO.writelines", lambda x: io.StringIO().writelines(x), mk_unhashable_c),
            ("bytearray.extend", lambda x: bytearray().extend(x), mk_unhashable_c),
            ("bytes", lambda x: bytes(x), mk_unhashable_c),
            ("array", lambda x: array.array("i", x), mk_unhashable_c),
            ("math.prod", lambda x: math.prod(x), mk_unhashable_c),
            (
                "csv.writerow_delim",
                lambda x: csv.writer(
                    io.StringIO(), quoting=csv.QUOTE_NONE, escapechar=None
                ).writerow(x),
                mk_delim_str,
            ),
            ("set.issuperset", lambda x: {1}.issuperset(x), mk_unhashable_c),
            ("set.isdisjoint", lambda x: {1}.isdisjoint(x), mk_unhashable_c),
        ]
        for name, consumer, mk in item_before_it:
            with self.subTest(consumer=name):
                self.assertEqual(
                    self._run_err_drain(consumer, make_bad=mk),
                    [("item_del", True), ("it_wr",)],
                )

        # Iterator closed and drained before failing item closes (upstream order):
        it_before_item = [
            ("Counter", lambda x: collections.Counter(x), mk_unhashable_c),
            ("_count_elements", lambda x: collections._count_elements({}, x), mk_unhashable_c),
            ("math.sumprod", lambda x: math.sumprod(x, [1]), mk_unhashable_c),
            ("set", lambda x: set(x), mk_unhashable_c),
            ("set.update", lambda x: set().update(x), mk_unhashable_c),
            ("set.difference_update", lambda x: {1}.difference_update(x), mk_unhashable_c),
        ]
        for name, consumer, mk in it_before_item:
            with self.subTest(consumer=name):
                self.assertEqual(
                    self._run_err_drain(consumer, make_bad=mk),
                    [("it_wr",), ("item_del", False)],
                )

    def test_r19_03_hot_loop(self):
        for _ in range(50):
            self.assertEqual(
                self._run_err_drain(lambda x: dict.fromkeys(x)),
                [("item_del", True), ("it_wr",)],
            )
            self.assertEqual(
                self._run_err_drain(lambda x: math.fsum(x)),
                [("item_del", True), ("it_wr",)],
            )


if __name__ == "__main__":
    unittest.main()
