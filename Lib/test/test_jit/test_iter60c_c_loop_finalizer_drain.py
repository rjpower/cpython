"""Regression tests for PyJIT Iter 60 Track 60C:
Structurally eliminating undrained deferred finalizer queues across CPython
C consumer loops and core iterators:
- R17-Opus #1: itertools.groupby oldtgt synchronous drain + re-entrant NULL guard
- R17-Opus #7: pure-C consumer pipelines (EMFILE FD-limit + bounded live objects)
- R17-Neon #5: builtins all/any/min/max/sum draining between iterations
- R17-Neon #6: itertools.takewhile draining predicate result before stop=1
- R17-Neon #7: core container iterators draining sequence on exhaustion + zip_longest
- Full audit of itertools, builtins, and core container iterators / C consumer loops
"""

import collections
import gc
import itertools
import os
import subprocess
import sys
import unittest


class TestGroupbyFinalizerDrain(unittest.TestCase):

    def test_groupby_oldtgt_drains_synchronously(self):
        """R17-Opus #1: oldtgt.__del__ must run synchronously before _grouper_create."""
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            log = []
            G = [None]
            depth = [0]

            class K:
                def __init__(self, n):
                    self.n = n

                def __eq__(self, other):
                    return self.n == other.n

                def __del__(self):
                    d = depth[0]
                    depth[0] += 1
                    log.append((d, "del", self.n))
                    g = G[0]
                    if g is not None:
                        try:
                            log.append((d, "next", next(g)[0].n))
                        except StopIteration:
                            log.append((d, "stop"))
                    depth[0] -= 1

            g = itertools.groupby([0, 0, 1, 1, 2, 2, 3, 3], key=K)
            G[0] = g
            out = []
            for k, grp in g:
                out.append((k.n, list(grp)))
            k = grp = g = None
            G[0] = None

            self.assertEqual(out, [(0, [0, 0])])
            self.assertEqual(
                log,
                [
                    (0, "del", 0),
                    (0, "next", 1),
                    (0, "del", 1),
                    (1, "del", 1),
                    (2, "del", 2),
                    (3, "del", 2),
                    (3, "stop"),
                    (2, "next", 3),
                    (1, "stop"),
                    (0, "next", 3),
                    (0, "del", 0),
                    (0, "stop"),
                    (0, "del", 3),
                    (0, "del", 3),
                ],
            )
        finally:
            if was_enabled:
                gc.enable()

    def test_groupby_reentrant_oldtgt_clears_currkey_no_crash(self):
        """Hardening: re-entrant __del__ consuming grouper clears currkey safely."""
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            G = [None]
            triggered = [False]

            class K:
                def __init__(self, n):
                    self.n = n

                def __eq__(self, other):
                    return self.n == other.n

                def __del__(self):
                    if self.n == 0 and not triggered[0] and G[0] is not None:
                        triggered[0] = True
                        # Exhaust all remaining groups so currkey becomes NULL.
                        for _, grp in G[0]:
                            list(grp)

            g = itertools.groupby([0, 0, 1, 1, 2, 2], key=K)
            G[0] = g
            out = []
            for k, grp in g:
                out.append((k.n, list(grp)))
            G[0] = None
            self.assertTrue(triggered[0])
            self.assertEqual(out[0], (0, [0, 0]))
        finally:
            if was_enabled:
                gc.enable()


class TestBuiltinsFinalizerDrain(unittest.TestCase):

    def test_all_any_min_max_sum_drain_between_iterations(self):
        """R17-Neon #5: all/any/min/max/sum must drain dropped items each step."""
        lst_all = [1, 2, 3]

        class AllObs(int):
            def __del__(self):
                if int(self) == 1:
                    lst_all[1] = 0

        lst_any = [0, 0, 0]

        class AnyObs(int):
            def __del__(self):
                if int(self) == 0:
                    lst_any[1] = 1

        lst_min = [5, 3, 4]

        class MinObs(int):
            def __del__(self):
                if int(self) == 5:
                    lst_min[2] = -99

        lst_max = [1, 5, 2]

        class MaxObs(int):
            def __del__(self):
                if int(self) == 1:
                    lst_max[2] = 999

        lst_sum = [1, 2, 3]

        class SumObs(int):
            def __del__(self):
                if int(self) == 1:
                    lst_sum[2] = 100

        self.assertIs(all(map(AllObs, lst_all)), False)
        self.assertIs(any(map(AnyObs, lst_any)), True)
        self.assertEqual(int(min(map(MinObs, lst_min))), -99)
        self.assertEqual(int(max(map(MaxObs, lst_max))), 999)
        self.assertEqual(int(sum(map(SumObs, lst_sum))), 103)

    def test_sum_float_complex_and_generic_paths_drain(self):
        """Verify float, complex, and generic fallback loops in sum() drain."""
        lst_f = [1.0, 2.0, 3.0]

        class FloatObs(float):
            def __del__(self):
                if float(self) == 1.0:
                    lst_f[2] = 100.0

        self.assertEqual(sum(map(FloatObs, lst_f), 0.0), 103.0)

        lst_c = [1 + 0j, 2 + 0j, 3 + 0j]

        class ComplexObs(complex):
            def __del__(self):
                if complex(self) == 1 + 0j:
                    lst_c[2] = 100 + 0j

        self.assertEqual(sum(map(ComplexObs, lst_c), 0j), 103 + 0j)

        lst_g = [[1], [2], [3]]

        class ListObs(list):
            def __del__(self):
                if list(self) == [1]:
                    lst_g[2] = [99]

        self.assertEqual(sum(map(ListObs, lst_g), []), [1, 2, 99])

    def test_takewhile_drains_good_before_stop(self):
        """R17-Neon #6: takewhile must drain predicate result before setting stop=1."""
        log = []
        it_ref = [None]

        class Flag:
            def __init__(self, val, trig=False):
                self.val = val
                self.trig = trig

            def __bool__(self):
                return self.val

            def __del__(self):
                log.append(("del", self.val))
                if self.trig:
                    self.trig = False
                    try:
                        log.append(("re_next", next(it_ref[0])))
                    except StopIteration:
                        log.append(("re_stop",))

        it = itertools.takewhile(
            lambda x: Flag(x != 1, trig=(x == 1)), iter([0, 1, 2, 3])
        )
        it_ref[0] = it
        res = list(it)
        self.assertEqual(res, [0])
        self.assertEqual(
            log, [("del", True), ("del", False), ("del", True), ("re_next", 2)]
        )


class TestContainerIteratorExhaustionDrain(unittest.TestCase):

    def test_zip_longest_listiter_reentrant_exhaustion(self):
        """R17-Neon #7: listiter exhaustion must drain Seq.__del__ before returning."""
        log = []
        it_ref = [None]

        class Seq(list):
            def __del__(self):
                log.append("seq_del")
                if it_ref[0] is not None:
                    ref = it_ref[0]
                    it_ref[0] = None
                    try:
                        log.append(("re", next(ref)))
                    except StopIteration:
                        log.append("re_stop")

        it = itertools.zip_longest(iter(Seq([1])), iter([10, 20, 30]), fillvalue="F")
        it_ref[0] = it
        res = list(it)
        self.assertEqual(res, [(1, 10)])
        self.assertEqual(log, ["seq_del", ("re", ("F", 20))])

    def test_zip_longest_3iter_reentrant_no_uaf(self):
        """3-iterator zip_longest re-entrancy must not double-decref ittuple[i]."""
        log = []
        it_ref = [None]

        class Seq(list):
            def __del__(self):
                log.append("seq_del")
                if it_ref[0] is not None:
                    ref = it_ref[0]
                    it_ref[0] = None
                    try:
                        log.append(("re", next(ref)))
                    except StopIteration:
                        log.append("re_stop")

        it = itertools.zip_longest(
            iter(Seq([1])), iter([10, 20, 30]), iter([100, 200, 300]), fillvalue="F"
        )
        it_ref[0] = it
        res = list(it)
        self.assertEqual(log, ["seq_del", ("re", ("F", 20, 200))])
        self.assertEqual(res[0], (1, 10, 100))

    def test_all_core_iterators_drain_seq_on_exhaustion(self):
        """Exhausting list/listrev/tuple/dict/set/bytes/bytearray/str/odict
        iterators must drain the underlying container's __del__ before returning."""
        def check_one(name, base, factory):
            events = []

            class Sub(base):
                def __del__(self):
                    events.append("del")

            it = factory(Sub)
            # Consume the single element
            next(it)
            self.assertEqual(events, [])
            # Next step exhausts iterator; __del__ must fire BEFORE zip_longest
            # sees StopIteration and advances the second iterator.
            def probe():
                events.append("probe")
                yield 42

            list(itertools.zip_longest(it, probe(), fillvalue=None))
            self.assertEqual(events[0], "del", f"{name} did not drain on exhaustion")

        cases = [
            ("list", list, lambda cls: iter(cls([1]))),
            ("listrev_shrunk", list, lambda cls: (lambda s: (it := reversed(s), s.clear(), it)[2])(cls([1, 2]))),
            ("tuple", tuple, lambda cls: iter(cls((1,)))),
            ("dict_keys", dict, lambda cls: iter(cls({1: 2}))),
            ("dict_values", dict, lambda cls: iter(cls({1: 2}).values())),
            ("dict_items", dict, lambda cls: iter(cls({1: 2}).items())),
            ("dict_revkeys", dict, lambda cls: reversed(cls({1: 2}))),
            ("set", set, lambda cls: iter(cls({1}))),
            ("bytes", bytes, lambda cls: iter(cls(b"a"))),
            ("bytearray", bytearray, lambda cls: iter(cls(b"a"))),
            ("str", str, lambda cls: iter(cls("a"))),
            ("odict", collections.OrderedDict, lambda cls: iter(cls({1: 2}))),
        ]
        for name, base, factory in cases:
            with self.subTest(iterator=name):
                if name == "listrev_shrunk":
                    events = []

                    class Sub(list):
                        def __del__(self):
                            events.append("del")

                    s = Sub([1, 2])
                    it = reversed(s)
                    s.clear()
                    del s
                    self.assertEqual(events, [])

                    def probe():
                        events.append("probe")
                        yield 42

                    list(itertools.zip_longest(it, probe(), fillvalue=None))
                    self.assertEqual(events[0], "del", "listrev did not drain on exhaustion")
                else:
                    check_one(name, base, factory)

    def test_zip_2arg_fast_path_drains_exhausted_list_and_tuple(self):
        """zip() 2-arg fast path must drain Seq.__del__ before checking second iter."""
        def check_pair(base, init):
            events = []

            class Sub(base):
                def __del__(self):
                    events.append("del")

            class Second(list):
                def __del__(self):
                    events.append("second_del")

            z = zip(Sub(init), Second([10, 20]))
            self.assertEqual(next(z), (1, 10))
            self.assertEqual(events, [])
            with self.assertRaises(StopIteration):
                next(z)
            self.assertEqual(events, ["del"])

        for base, init in [(list, [1]), (tuple, (1,))]:
            with self.subTest(base=base.__name__):
                check_pair(base, init)


class TestCLoopResourceAndMemoryBounds(unittest.TestCase):

    @unittest.skipUnless(hasattr(os, "devnull"), "requires os.devnull")
    def test_emfile_no_fd_exhaustion_in_c_pipelines(self):
        """R17-Opus #7: C consumer pipelines over open() must not hit EMFILE."""
        code = """
import itertools, os, resource, sys

resource.setrlimit(resource.RLIMIT_NOFILE, (64, 64))
n = 200
paths = [os.devnull] * n
modes = ["rb"] * n

assert sum(map(len, map(bytes, map(open, paths, modes)))) == 0
assert list(map(len, map(bytes, map(open, paths, modes)))) == [0] * n
assert tuple(map(len, map(bytes, map(open, paths, modes)))) == (0,) * n
assert not any(map(len, map(bytes, map(open, paths, modes))))
assert all(map(lambda b: len(b) == 0, map(bytes, map(open, paths, modes))))
assert set(map(len, map(bytes, map(open, paths, modes)))) == {0}
assert sum(itertools.starmap(lambda f: len(bytes(f)), map(lambda p: (open(p, "rb"),), paths))) == 0
assert sum(map(lambda p: len(bytes(p[1])), enumerate(map(open, paths, modes)))) == 0
assert sum(map(lambda p: len(bytes(p[0])), zip(map(open, paths, modes), range(n)))) == 0
assert 1 not in map(len, map(bytes, map(open, paths, modes)))
print("ALL_OK")
"""
        proc = subprocess.run(
            [sys.executable, "-c", code],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"Subprocess failed (rc={proc.returncode}): stdout={proc.stdout!r} stderr={proc.stderr!r}",
        )
        self.assertEqual(proc.stdout.strip(), "ALL_OK")

    def test_bounded_live_finalizable_objects_in_c_consumer_loops(self):
        """Pure-C consumer loops must drain dropped __del__ objects every iteration
        so peak live count stays O(1) instead of O(N)."""
        n = 500
        live = [0]
        peak = [0]

        class TrackedInt(int):
            def __new__(cls, v):
                obj = super().__new__(cls, v)
                live[0] += 1
                if live[0] > peak[0]:
                    peak[0] = live[0]
                return obj

            def __del__(self):
                live[0] -= 1

        class SameKey:
            def __init__(self, payload):
                self.payload = payload
                live[0] += 1
                if live[0] > peak[0]:
                    peak[0] = live[0]

            def __hash__(self):
                return 42

            def __eq__(self, other):
                return isinstance(other, SameKey)

            def __del__(self):
                live[0] -= 1

        def check_bounded(label, fn, limit=8):
            live[0] = 0
            peak[0] = 0
            res = fn()
            self.assertLessEqual(
                peak[0],
                limit,
                f"{label}: peak live objects {peak[0]} exceeded bound {limit}",
            )
            return res

        self.assertEqual(
            check_bounded("sum(map)", lambda: sum(map(TrackedInt, range(n)))),
            n * (n - 1) // 2,
        )
        self.assertIs(
            check_bounded("all(map)", lambda: all(map(TrackedInt, range(1, n)))),
            True,
        )
        self.assertIs(
            check_bounded("any(map)", lambda: any(map(TrackedInt, itertools.repeat(0, n)))),
            False,
        )
        self.assertEqual(
            check_bounded("min(map)", lambda: int(min(map(TrackedInt, range(n))))),
            0,
        )
        self.assertEqual(
            check_bounded("max(map)", lambda: int(max(map(TrackedInt, range(n))))),
            n - 1,
        )
        self.assertIs(
            check_bounded("in map", lambda: (-1 in map(TrackedInt, range(n)))),
            False,
        )
        self.assertEqual(
            check_bounded("bytes(map)", lambda: len(bytes(map(TrackedInt, itertools.repeat(65, n))))),
            n,
        )
        self.assertEqual(
            check_bounded("bytearray(map)", lambda: len(bytearray(map(TrackedInt, itertools.repeat(65, n))))),
            n,
        )
        self.assertEqual(
            check_bounded("set(SameKey)", lambda: len(set(map(SameKey, range(n))))),
            1,
        )
        self.assertEqual(
            check_bounded("dict.fromkeys(SameKey)", lambda: len(dict.fromkeys(map(SameKey, range(n))))),
            1,
        )
        self.assertEqual(
            check_bounded(
                "dict(map pair)",
                lambda: len(dict(map(lambda i: (0, TrackedInt(i)), range(n)))),
            ),
            1,
        )
        s = {1}
        self.assertEqual(
            check_bounded(
                "set.intersection(map)",
                lambda: len(s.intersection(map(TrackedInt, itertools.repeat(0, n)))),
            ),
            0,
        )
        self.assertIs(
            check_bounded(
                "set.isdisjoint(map)",
                lambda: s.isdisjoint(map(TrackedInt, itertools.repeat(0, n))),
            ),
            True,
        )
        self.assertIs(
            check_bounded(
                "set.difference_update(map)",
                lambda: s.difference_update(map(TrackedInt, itertools.repeat(0, n))),
            ),
            None,
        )
        self.assertIs(
            check_bounded(
                "dict.keys().isdisjoint(map)",
                lambda: {1: 2}.keys().isdisjoint(map(TrackedInt, itertools.repeat(0, n))),
            ),
            True,
        )
        self.assertEqual(
            check_bounded(
                "itertools.accumulate",
                lambda: sum(itertools.accumulate(map(TrackedInt, itertools.repeat(1, n)))),
            ),
            n * (n + 1) // 2,
        )
        self.assertEqual(
            check_bounded(
                "itertools.pairwise",
                lambda: sum(map(lambda p: int(p[0]) + int(p[1]), itertools.pairwise(map(TrackedInt, range(n))))),
            ),
            (n - 1) * (n - 1),
        )
        self.assertEqual(
            check_bounded(
                "itertools.batched",
                lambda: sum(map(lambda b: len(b), itertools.batched(map(TrackedInt, range(n)), 2))),
                limit=10,
            ),
            n,
        )
        self.assertEqual(
            check_bounded(
                "itertools.starmap",
                lambda: sum(itertools.starmap(lambda x: int(x), map(lambda i: (TrackedInt(i),), range(n)))),
            ),
            n * (n - 1) // 2,
        )
        self.assertEqual(
            check_bounded(
                "OrderedDict.update",
                lambda: len(collections.OrderedDict(map(lambda i: (0, TrackedInt(i)), range(n)))),
            ),
            1,
        )


if __name__ == "__main__":
    unittest.main()
