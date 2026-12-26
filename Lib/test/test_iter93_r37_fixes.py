"""Regression tests for Iter 93 (Round-37 JIT & runtime bug fixes).

Covers:
1. Method-JIT _PyMethodSpecial_MetatypeNameHasNoDataDescr using no-alloc/no-Python
   _PyType_TryLookupValueNoAlloc (avoiding compile-time __eq__ UAF) while still
   rejecting mutable descriptor types.
2. Trace-JIT cold-exit en->en_result restoration for unescaped temporary
   enumerate iterators (zero hot-loop overhead) and in-loop sync when the
   underlying list is mutated.
3. Method-JIT _PyMethodRuntime_ViterMaterializeAdjZip restoring both
   zip->result and en->en_result on cold side exits.
4. Trace-JIT fixed-slot (local and frame discard slot) cleared-slot entry
   NULL guard preventing refcount leaks and live-local clobbers while keeping
   discard-slot loops free of phis for tuple sinking.
"""

import gc
import sys
import unittest


class TestIter93Round37Fixes(unittest.TestCase):
    def test_metatype_nondata_descr_no_compile_time_eq_uaf(self):
        called = [0]
        armed = [False]
        clss = []

        class Dyn:
            def __getattribute__(self, n):
                return 1

        class Key:
            def __hash__(self):
                return hash("x")

            def __eq__(self, other):
                if not armed[0]:
                    return False
                called[0] += 1
                if called[0] == 1:
                    clss.clear()
                    gc.collect()
                return False

        M = type("M", (type,), {Key(): 1, "other": 99})
        clss.extend([M(f"C{i}", (), {"x": i}) for i in range(6)])
        d = Dyn()

        def h(xs):
            s = 0
            for o in xs:
                s += o.x
            return s

        for _ in range(20):
            h(clss + [d])

        M.bump = 1
        _ = clss[0].other
        armed[0] = True

        for _ in range(5000):
            h(())

        self.assertEqual(called[0], 0)

    def test_metatype_nondata_descr_mutated_to_data(self):
        class D:
            def __get__(self, obj, tp=None):
                return "descr"

        class Meta(type):
            pass

        class C1(metaclass=Meta):
            x = 111

        class C2(metaclass=Meta):
            x = 222

        class C3(metaclass=Meta):
            x = 333

        class C4(metaclass=Meta):
            x = 444

        class C5(metaclass=Meta):
            x = 555

        def f(objs):
            s = None
            for o in objs:
                s = o.x
            return s

        for _ in range(5):
            f([C1, C2, C3, C4, C5] * 20)

        Meta.x = D()
        big = [C1, C2, C3, C4, C5] * 50
        for _ in range(500):
            f(big)

        D.__set__ = lambda self, obj, val: None
        self.assertEqual([f([c]) for c in (C1, C2, C3, C4, C5)], ["descr"] * 5)

    def test_trace_enumerate_side_exit_en_result_synced(self):
        seen = []

        class Spy:
            def __radd__(self, other):
                for o in gc.get_objects():
                    if type(o) is enumerate:
                        for r in gc.get_referents(o):
                            if (isinstance(r, tuple) and len(r) == 2 and
                                isinstance(r[0], int) and isinstance(r[1], int)):
                                seen.append(r)
                return other

        def f(xs, ys):
            s = 0
            for i, x in enumerate(xs):
                s = s + x + ys[i]
            return s

        xs = list(range(100, 5100))
        ys = [1] * 4000 + [Spy()] + [1] * 999
        f(xs, ys)
        self.assertEqual(seen, [(4000, 4100)])

        # Also verify non-zero (negative) start index on cold exit
        seen.clear()

        def f_neg_start(xs, ys):
            s = 0
            for i, x in enumerate(xs, -10):
                s = s + x + ys[i + 10]
            return s

        f_neg_start(xs, ys)
        self.assertEqual(seen, [(3990, 4100)])

        # And verify list mutation inside enumerate loop still preserves the
        # yielded element rather than the mutated list slot.
        seen.clear()

        def f_mutating(xs, ys):
            s = 0
            for i, x in enumerate(xs):
                xs[i] = -999
                s = s + x + ys[i]
            return s

        xs_mut = list(range(100, 5100))
        f_mutating(xs_mut, ys)
        self.assertEqual(seen, [(4000, 4100)])

    def test_method_viter_adj_zip_and_enum_adj_zip_result_restore(self):
        def spy_results():
            es = []
            zs = []
            for o in gc.get_objects():
                t = type(o)
                if t is enumerate:
                    es_refs = [
                        r for r in gc.get_referents(o)
                        if isinstance(r, tuple) and len(r) == 2
                        and isinstance(r[0], (int, type(None)))
                        and (r[1] is None or (isinstance(r[1], tuple) and len(r[1]) == 2))
                    ]
                    if es_refs:
                        es.append(es_refs)
                elif t is zip:
                    zs_refs = [
                        r for r in gc.get_referents(o)
                        if isinstance(r, tuple) and len(r) == 2
                        and all(isinstance(x, (int, type(None))) for x in r)
                    ]
                    if zs_refs:
                        zs.append(zs_refs)
            return es, zs

        seen = []

        class Spy:
            def __radd__(self, other):
                seen.append(spy_results())
                return other

        def f_adj_zip(xs, ys):
            s = 0
            for a, b in zip(xs[:-1], xs[1:]):
                s = s + a + b + ys[a]
            return s

        def f_enum_adj_zip(xs, ys):
            s = 0
            for i, pair in enumerate(zip(xs[:-1], xs[1:])):
                s = s + i + pair[0] + pair[1] + ys[i]
            return s

        for seq in (list(range(200)), tuple(range(200))):
            ys = [1] * 200
            for _ in range(30):
                f_adj_zip(seq, ys)
                f_enum_adj_zip(seq, ys)

            ys_spy = [1] * 100 + [Spy()] + [1] * 99
            seen.clear()
            f_adj_zip(seq, ys_spy)
            self.assertEqual(seen, [([], [[(100, 101)]])])

            seen.clear()
            f_enum_adj_zip(seq, ys_spy)
            self.assertEqual(seen, [([[(100, (100, 101))]], [[(100, 101)]])])

    def test_trace_cleared_local_and_discard_slot_no_leak_or_clobber(self):
        class Tracked:
            pass

        def noop(v):
            return v

        def f_leak(n, o, bind_at):
            i = 0
            while i < n:
                if i == bind_at:
                    x = o
                    i += 1
                    continue
                x = i
                noop(x)
                del x
                i += 1

        def f_clobber_unbound(n, o, bind_at, exit_at):
            i = 0
            got = None
            while i < n:
                if i == bind_at:
                    x = o
                    i += 1
                    continue
                if i == exit_at:
                    got = x
                    break
                x = i
                noop(x)
                del x
                i += 1
            return got

        def f_discard_live_before_loop(n, o):
            noop(o)  # leaves o in the frame's discard slot before loop entry
            acc = 0
            for i in range(n):
                noop(i)
                acc += i
            return acc

        o = Tracked()
        for _ in range(30):
            f_leak(2000, o, -1)
            f_clobber_unbound(2000, o, -1, -1)
            f_discard_live_before_loop(200, o)

        before = sys.getrefcount(o)
        for _ in range(50):
            f_leak(200, o, 5)
            f_discard_live_before_loop(200, o)
        after = sys.getrefcount(o)
        self.assertEqual(after - before, 0)

        res = f_clobber_unbound(200, o, 5, 6)
        self.assertIs(res, o)


if __name__ == "__main__":
    unittest.main()
