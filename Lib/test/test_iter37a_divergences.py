import gc
import math
import sys
import unittest


def _call_indirect(fn, *args):
    # Prevent caller-side Method-JIT inlining of test helpers into the test
    # driver frame (while still compiling `fn` itself under JIT=on/always).
    return [fn][0](*args)


class DivergencesTest(unittest.TestCase):
    # ---- Distinct computed NaN identity ----

    def test_computed_nan_distinct_identity_and_containers(self):
        a = 0.0 * float("inf")
        b = float("inf") - float("inf")
        c = -float("nan")
        d = float("inf") / float("inf")
        e = float("nan") + 1.0
        f = math.sin(float("nan"))
        g = math.fabs(float("nan"))

        nans = [a, b, c, d, e, f, g]
        for x in nans:
            self.assertTrue(math.isnan(x))
            self.assertIs(x, x)
            self.assertIn(x, [x])
            self.assertEqual([x], [x])
            self.assertEqual((x,), (x,))
            self.assertEqual({1: x}, {1: x})
            self.assertEqual(len({x, x}), 1)

        for i in range(len(nans)):
            for j in range(i + 1, len(nans)):
                self.assertIsNot(nans[i], nans[j])
                self.assertNotIn(nans[i], [nans[j]])
                self.assertNotEqual([nans[i]], [nans[j]])
                self.assertNotEqual((nans[i],), (nans[j],))
                self.assertNotEqual({1: nans[i]}, {1: nans[j]})

        self.assertEqual(len(set(nans)), len(nans))
        self.assertEqual(len({x: idx for idx, x in enumerate(nans)}), len(nans))
        self.assertEqual(math.copysign(1.0, -float("nan")), -1.0)
        self.assertEqual(math.copysign(1.0, -(0.0 * float("inf"))),
                         -math.copysign(1.0, 0.0 * float("inf")))

    def test_computed_nan_distinct_in_hot_loops(self):
        def make_nans_arith(zero, inf):
            s = set()
            d = {}
            lst = []
            for i in range(300):
                a = zero * inf
                b = inf - inf
                c = -a
                self.assertIsNot(a, b)
                self.assertIsNot(a, c)
                self.assertNotIn(a, [b])
                self.assertNotEqual([a], [b])
                self.assertNotEqual((a,), (b,))
                self.assertNotEqual({1: a}, {1: b})
                s.add(a)
                s.add(b)
                d[a] = i
                d[b] = i
                lst.append(a)
            return len(s), len(d), len(set(lst))

        self.assertEqual(make_nans_arith(0.0, float("inf")), (600, 600, 300))

        def make_nans_math(nan_val):
            out = []
            for _ in range(300):
                out.append(math.sin(nan_val))
            return out

        sin_nans = make_nans_math(float("nan"))
        self.assertEqual(len(set(sin_nans)), 300)
        self.assertNotIn(sin_nans[0], [sin_nans[1]])

        def make_nans_late_transition():
            xs = [1.0] * 298 + [float("inf"), float("inf")]
            ys = [2.0] * 298 + [float("inf"), float("inf")]
            out = []
            for i in range(300):
                out.append(xs[i] - ys[i])
            return out[-2], out[-1]

        n1, n2 = make_nans_late_transition()
        self.assertTrue(math.isnan(n1) and math.isnan(n2))
        self.assertIsNot(n1, n2)
        self.assertEqual(len({n1, n2}), 2)

    # ---- Immediate close of discarded expression-statement temporaries ----

    def test_discarded_expr_finalizes_before_next_statement_and_yield(self):
        log = []

        class D:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(self.tag)

        def f():
            D("expr")
            log.append("after")

        def g():
            D("pre_yield")
            yield "mid"

        def h():
            local_obj = D("local")
            D("expr")
            return local_obj.tag

        for _ in range(300):
            log.clear()
            _call_indirect(f)
            self.assertEqual(log, ["expr", "after"])

            log.clear()
            gen = _call_indirect(g)
            self.assertEqual(next(gen), "mid")
            self.assertEqual(log, ["pre_yield"])
            gen.close()
            self.assertEqual(log, ["pre_yield"])

            log.clear()
            self.assertEqual(_call_indirect(h), "local")
            self.assertEqual(log, ["expr", "local"])

    def test_discarded_attr_item_and_duplicate_target_finalization(self):
        log = []

        class D:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(self.tag)

        class Box:
            @property
            def prop(self):
                return D("prop")

            def __getitem__(self, key):
                return D(f"item:{key}")

        def discard_ops(box):
            box.prop
            log.append("after_prop")
            box[0]
            log.append("after_item")

        def dup_target_tuple():
            a, a = (D("first"), D("second"))
            log.append("after_assign")
            return a.tag

        def dup_target_var(make_pair):
            t = make_pair()
            a, a = t
            del t
            log.append("after_var_assign")
            return a.tag

        box = Box()
        for _ in range(300):
            log.clear()
            _call_indirect(discard_ops, box)
            self.assertEqual(log, ["prop", "after_prop", "item:0", "after_item"])

            log.clear()
            self.assertEqual(_call_indirect(dup_target_tuple), "second")
            self.assertEqual(log, ["first", "after_assign", "second"])

            log.clear()
            self.assertEqual(
                _call_indirect(dup_target_var, lambda: (D("v1"), D("v2"))),
                "v2",
            )
            self.assertEqual(log, ["v1", "after_var_assign", "v2"])

    # ---- Immediate close of bare-yield sent values ----

    def test_bare_yield_send_self_runs_finally_on_del(self):
        closed_count = 0

        def gen():
            nonlocal closed_count
            try:
                yield 1
                yield 2
            finally:
                closed_count += 1

        # Disable cyclic GC to prove del g closes g via refcounting alone.
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            for i in range(1, 301):
                g = gen()
                self.assertEqual(next(g), 1)
                self.assertEqual(g.send(g), 2)
                del g
                self.assertEqual(closed_count, i)
        finally:
            if was_enabled:
                gc.enable()

    def test_bare_yield_sent_value_not_pinned_across_next_yield(self):
        log = []

        class D:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(self.tag)

        def gen():
            a = D("local")
            yield 1
            log.append("between_yields")
            yield 2
            return a.tag

        for _ in range(300):
            log.clear()
            g = gen()
            self.assertEqual(next(g), 1)
            # Caller holds the argument reference until send() returns, after
            # which the sent object must be freed immediately rather than
            # pinned in the suspended generator's discard slot.
            self.assertEqual(g.send(D("sent")), 2)
            self.assertEqual(log, ["between_yields", "sent"])
            g.close()
            self.assertEqual(log, ["between_yields", "sent", "local"])

    # ---- Sequential publish & close order in fused Unpack ----

    def test_unpack_sequential_publish_and_close_order(self):
        seen = []

        class Watch:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                fl = sys._getframe(1).f_locals
                seen.append((
                    self.name,
                    getattr(fl.get("a"), "name", fl.get("a")),
                    getattr(fl.get("b"), "name", fl.get("b")),
                ))

        def make_pair(x, y):
            return (x, y)

        def unpack_tuple(t):
            a, b = Watch("old_a"), Watch("old_b")
            a, b = t
            return a, b

        def unpack_list(t):
            a, b = Watch("old_a"), Watch("old_b")
            a, b = t
            return a, b

        def unpack_iter(factory):
            a, b = Watch("old_a"), Watch("old_b")
            a, b = factory()
            return a, b

        def unpack_temp_tuple2(x, y):
            a, b = Watch("old_a"), Watch("old_b")
            a, b = make_pair(x, y)
            return a, b

        expected = [("old_a", 111, "old_b"), ("old_b", 111, 222)]
        for _ in range(300):
            seen.clear()
            self.assertEqual(_call_indirect(unpack_tuple, (111, 222)), (111, 222))
            self.assertEqual(seen, expected)

            seen.clear()
            self.assertEqual(_call_indirect(unpack_list, [111, 222]), (111, 222))
            self.assertEqual(seen, expected)

            seen.clear()
            self.assertEqual(_call_indirect(unpack_iter, lambda: iter((111, 222))), (111, 222))
            self.assertEqual(seen, expected)

            seen.clear()
            self.assertEqual(_call_indirect(unpack_temp_tuple2, 111, 222), (111, 222))
            self.assertEqual(seen, expected)

    def test_unpack_list_mutation_during_finalizer_and_wide_span(self):
        seen = []

        class WatchMut:
            def __init__(self, tag, source):
                self.tag = tag
                self.source = source

            def __del__(self):
                fl = sys._getframe(1).f_locals
                snap = tuple(getattr(fl[n], "tag", fl[n]) for n in "abcdef")
                seen.append((self.tag, snap))
                if isinstance(self.source, list):
                    self.source[:] = ["mutated"] * len(self.source)

        expected = [
            ("old_a", (0, "old_b", "old_c", 0, "old_e", 0)),
            ("old_b", (0, 1, "old_c", 0, "old_e", 0)),
            ("old_c", (0, 1, 2, 0, "old_e", 0)),
            ("old_e", (0, 1, 2, 3, 4, 0)),
        ]

        for make in (tuple, list):
            ns = {"WatchMut": WatchMut}
            exec(
                "def f(p):\n"
                "    d = f = 0\n"
                "    a, b, c, e = WatchMut('old_a', p), WatchMut('old_b', p), WatchMut('old_c', p), WatchMut('old_e', p)\n"
                "    a, b, c, d, e, f = p\n"
                "    return a, b, c, d, e, f\n",
                ns,
            )
            fn = ns["f"]
            for _ in range(300):
                seen.clear()
                p = make(range(6))
                self.assertEqual(_call_indirect(fn, p), (0, 1, 2, 3, 4, 5))
                self.assertEqual(seen, expected)

    def test_unpack_self_displace_star_and_fused_loops(self):
        seen = []

        class Watch:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                fl = sys._getframe(1).f_locals
                seen.append((
                    self.name,
                    getattr(fl.get("a"), "name", fl.get("a")),
                    getattr(fl.get("b"), "name", fl.get("b")),
                ))

        def self_displace(make):
            t = make([10, 20])
            t, b = t
            return t, b

        def unpack_star(seq):
            a, b = Watch("old_a"), Watch("old_b")
            a, *mid, b = seq
            return a, mid, b

        def fused_seq_loop(pairs):
            a, b = Watch("old_a"), Watch("old_b")
            for a, b in pairs:
                pass
            return a, b

        def fused_dict_items(d):
            a, b = Watch("old_a"), Watch("old_b")
            for a, b in d.items():
                pass
            return a, b

        for _ in range(300):
            self.assertEqual(_call_indirect(self_displace, tuple), (10, 20))
            self.assertEqual(_call_indirect(self_displace, list), (10, 20))

            seen.clear()
            self.assertEqual(_call_indirect(unpack_star, (1, 2, 3, 4)), (1, [2, 3], 4))
            self.assertEqual(seen, [("old_a", 1, "old_b"), ("old_b", 1, 4)])

            seen.clear()
            self.assertEqual(_call_indirect(fused_seq_loop, [(11, 22)]), (11, 22))
            self.assertEqual(seen, [("old_a", 11, "old_b"), ("old_b", 11, 22)])

            seen.clear()
            self.assertEqual(_call_indirect(fused_dict_items, {33: 44}), (33, 44))
            self.assertEqual(seen, [("old_a", 33, "old_b"), ("old_b", 33, 44)])

    def test_unpack_compact_many_unpacks(self):
        # Exceeds inline unpack budget so Method-JIT uses compact unpack helper.
        seen = []

        class Watch:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                fl = sys._getframe(1).f_locals
                seen.append((
                    self.name,
                    getattr(fl.get("a"), "name", fl.get("a")),
                    getattr(fl.get("b"), "name", fl.get("b")),
                ))

        body = ["def many_unpacks(p):"]
        body.append("    a, b = Watch('old_a'), Watch('old_b')")
        for _ in range(40):
            body.append("    a, b = p")
        body.append("    return a, b")
        ns = {"Watch": Watch}
        exec("\n".join(body), ns)
        fn = ns["many_unpacks"]

        for make in (tuple, list):
            for _ in range(300):
                seen.clear()
                self.assertEqual(_call_indirect(fn, make((7, 8))), (7, 8))
                self.assertEqual(seen, [("old_a", 7, "old_b"), ("old_b", 7, 8)])


if __name__ == "__main__":
    unittest.main()
