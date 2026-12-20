"""Tests for Track P3A: MJTermSpec/mj_term_effects, canonical reachability,
provenance-typed MJConstOrigin (PINNED), and decomposed Method-JIT passes.
"""

import gc
import unittest
import weakref


class _Box:
    def __init__(self, value, log=None):
        self.value = value
        self.log = log

    def __del__(self):
        if self.log is not None:
            self.log.append(self.value)


class _SlotsObj:
    __slots__ = ("a", "b")

    def __init__(self, a, b, fail=False):
        if fail:
            raise ValueError(f"boom:{a}")
        self.a = a
        self.b = b


class _HeapInitObj:
    def __init__(self, x, mutate_cb=None, fail=False):
        self.x = x
        if mutate_cb is not None:
            mutate_cb(self)
        if fail:
            raise RuntimeError(f"init-fail:{x}")


class TestP3ATermSpecEffects(unittest.TestCase):
    """Exercise MJ_TERM_TAKE_ARGS, MJ_TERM_SPEND_ARGS, MJ_TERM_ALLOC_INIT,
    and MJ_TERM_CASES through dom/licm/rc/dom_opt/known_zero/verify."""

    def test_take_and_spend_args_in_loop(self):
        def var_callee(*args, scale=1):
            total = 0
            for v in args:
                total += v * scale
            return total

        def driver(n):
            acc = 0
            x = 7
            y = 11
            for i in range(n):
                t = (i + 1, x, y)
                acc += var_callee(*t, scale=2)
                acc += var_callee(i, x, y, i + 2)
                if i == n // 2:
                    x = 13
            return acc, x, y

        expected_acc = 0
        ex = 7
        ey = 11
        for i in range(60):
            expected_acc += (i + 1 + ex + ey) * 2
            expected_acc += i + ex + ey + (i + 2)
            if i == 30:
                ex = 13

        for _ in range(8):
            self.assertEqual(driver(60), (expected_acc, 13, 11))

    def test_alloc_init_success_and_error_edges_in_loop(self):
        side = []

        def mutator(obj):
            side.append(obj.x)

        def loop_alloc(n, fail_at):
            total = 0
            errors = 0
            for i in range(n):
                try:
                    s = _SlotsObj(i, i + 1, fail=(i == fail_at))
                    h = _HeapInitObj(s.a + s.b, mutate_cb=mutator,
                                     fail=(i == fail_at + 1))
                    total += h.x
                except (ValueError, RuntimeError):
                    errors += 1
            return total, errors

        for _ in range(8):
            side.clear()
            tot, errs = loop_alloc(40, 17)
            self.assertEqual(errs, 2)
            # i in 0..39 except 17 and 18: sum of (2*i + 1)
            expected = sum(2 * i + 1 for i in range(40) if i not in (17, 18))
            self.assertEqual(tot, expected)
            self.assertEqual(len(side), 39)

    def test_cases_drain_finalizer_in_loop(self):
        events = []

        def loop_with_finalizers(n):
            acc = 0
            for i in range(n):
                b = _Box(i, events)
                acc += b.value
                b = None
            return acc

        for _ in range(5):
            events.clear()
            res = loop_with_finalizers(30)
            self.assertEqual(res, sum(range(30)))
            self.assertEqual(events, list(range(30)))


class TestP3AConstOriginPinned(unittest.TestCase):
    """Exercise MJConstOrigin (IMMEDIATE / IMMORTAL / PINNED) under heap-class
    mutation and garbage collection mid-loop."""

    def test_inlined_class_attr_mutated_and_gced_mid_loop(self):
        class Holder:
            attr = _Box(100)
            immortal_attr = None
            int_attr = 42
            flt_attr = 2.5

        def get_attrs(o):
            return o.attr, o.immortal_attr, o.int_attr, o.flt_attr

        def run_loop(obj, n, swap_at):
            out = []
            for i in range(n):
                a, im, iv, fv = get_attrs(obj)
                out.append((a.value, im, iv, fv))
                if i == swap_at:
                    Holder.attr = _Box(200)
                    Holder.int_attr = 99
                    Holder.flt_attr = 7.25
                    gc.collect()
            return out

        h = Holder()
        # Warm up and run across mutation + GC mid-loop
        for _ in range(6):
            Holder.attr = _Box(100)
            Holder.int_attr = 42
            Holder.flt_attr = 2.5
            res = run_loop(h, 50, 25)
            self.assertEqual(res[0], (100, None, 42, 2.5))
            self.assertEqual(res[25], (100, None, 42, 2.5))
            self.assertEqual(res[26], (200, None, 99, 7.25))
            self.assertEqual(res[-1], (200, None, 99, 7.25))

    def test_inlined_heap_class_collectable_after_jit_compile(self):
        """Ensure inlining GetAttr.ClassValue on a non-immortal heap attribute
        does not pin the class into an uncollectable reference cycle."""
        def read_attr(o):
            return o.payload

        def outer(o, n):
            s = 0
            for _ in range(n):
                s += read_attr(o).value
            return s

        refs = []
        for round_i in range(4):
            class Ephemeral:
                pass

            box = _Box(round_i + 1)
            Ephemeral.payload = box
            Ephemeral.back_ref = Ephemeral
            inst = Ephemeral()
            self.assertEqual(outer(inst, 40), 40 * (round_i + 1))
            refs.append((weakref.ref(Ephemeral), weakref.ref(box)))
            del inst, box, Ephemeral
            gc.collect()

        gc.collect()
        for cls_ref, box_ref in refs:
            self.assertIsNone(cls_ref())
            self.assertIsNone(box_ref())

    def test_inlined_class_attr_callee_respecialization_no_cross_type_leak(self):
        """Re-specializing a callee's GetAttr.ClassValue cache onto a different
        class must never leak the second class's non-immortal attribute through
        an already-compiled caller's baked type_version guard."""
        class ClassA:
            attr = [1, 2, 3]

        class ClassB:
            attr = [9, 9, 9]

        def get_attr(o):
            return o.attr

        def caller(o):
            return get_attr(o)

        a = ClassA()
        b = ClassB()
        for _ in range(30):
            self.assertEqual(caller(a), [1, 2, 3])
        for _ in range(250):
            self.assertEqual(get_attr(b), [9, 9, 9])
        for _ in range(30):
            self.assertEqual(caller(a), [1, 2, 3])
            self.assertEqual(caller(b), [9, 9, 9])

    def test_dead_no_ext_entry_branch_after_inlined_property_none(self):
        """Folding a BranchNone arm after an inlined @property returning None
        makes the dead arm's no_ext_entry blocks unreachable; codegen must not
        trip mj_verify_body_gates on unemitted dead blocks."""
        class Reader:
            def __init__(self):
                self.chunks = []

            def feed_data(self, data):
                self.chunks.append(data)

        class Proto:
            def __init__(self, reader):
                self._reader = reader

            @property
            def _stream_reader(self):
                return self._reader

            def data_received(self, data):
                reader = self._stream_reader
                if reader is not None:
                    reader.feed_data(data)

        p_none = Proto(None)
        for _ in range(30):
            p_none.data_received(b"x")
        r = Reader()
        p_live = Proto(r)
        for _ in range(30):
            p_live.data_received(b"hi")
        self.assertEqual(len(r.chunks), 30)


class TestP3AReachabilityAndDecomposedPasses(unittest.TestCase):
    """Exercise canonical reachability parity (V63/V64/V66) and the split passes:
    mask_fusion, foriter_idx, dom_opt, retire_inline, fwd_slots, late_cleanup,
    and sink_copies."""

    def test_mask_fusion_overflow_and_negative(self):
        def mul_mask_u32(a, b, n):
            acc = 0
            for i in range(n):
                x = a + i
                y = b + i * 3
                acc = (acc + ((x * y) & 0xFFFFFFFF)) & 0xFFFFFFFF
            return acc

        def mul_mask_u16(a, b):
            return (a * b) & 0xFFFF

        def mul_mask_fallback(seq):
            out = []
            for a, b in seq:
                out.append((a * b) & 0xFF)
            return out

        # Exercise values whose raw a*b overflows inline int51
        big_a = (1 << 40) + 12345
        big_b = (1 << 35) + 67891
        expected = 0
        for i in range(40):
            x = big_a + i
            y = big_b + i * 3
            expected = (expected + ((x * y) & 0xFFFFFFFF)) & 0xFFFFFFFF

        for _ in range(8):
            self.assertEqual(mul_mask_u32(big_a, big_b, 40), expected)
            self.assertEqual(mul_mask_u16(-1234567, 7654321),
                             ((-1234567) * 7654321) & 0xFFFF)
            self.assertEqual(
                mul_mask_fallback([(3, 5), (1 << 45, 1 << 45), (-7, 9)]),
                [(3 * 5) & 0xFF, ((1 << 45) * (1 << 45)) & 0xFF, (-63) & 0xFF],
            )

    def test_foriter_idx_containers_and_early_exit(self):
        def sum_all(lst, tup, dct, st):
            s = 0
            for x in lst:
                if x < 0:
                    break
                s += x
            for x in tup:
                s += x * 2
            for k in dct:
                s += k
            for v in dct.values():
                s += v
            for x in st:
                s += x
            return s

        lst = [1, 2, 3, 4, -1, 100]
        tup = (5, 6, 7)
        dct = {10: 20, 30: 40}
        st = {100, 200}
        expected = (1 + 2 + 3 + 4) + 2 * (5 + 6 + 7) + (10 + 30) + (20 + 40) + 300
        for _ in range(10):
            self.assertEqual(sum_all(lst, tup, dct, st), expected)

    def test_canonical_reachability_try_except_loops_and_retire_inline(self):
        def complex_cfg(xs, flag):
            total = 0
            for i, x in enumerate(xs):
                try:
                    if x == "bad":
                        raise KeyError("bad")
                    if flag and i % 3 == 0:
                        total += int(x)
                        continue
                    else:
                        total += len(str(x))
                except KeyError:
                    total += 100
                finally:
                    total += 1
                if total > 500:
                    return total
            return total

        data = [1, "ok", "bad", 4, "hello", 6, "bad", 8]
        # flag=True: i=0(+1+1), i=1(+2+1), i=2(+100+1), i=3(+4+1), i=4(+5+1),
        #            i=5(+1+1), i=6(+100+1), i=7(+1+1) -> 222
        # flag=False: i=0(+1+1), i=1(+2+1), i=2(+100+1), i=3(+1+1), i=4(+5+1),
        #             i=5(+1+1), i=6(+100+1), i=7(+1+1) -> 219
        for _ in range(10):
            self.assertEqual(complex_cfg(data, True), 222)
            self.assertEqual(complex_cfg(data, False), 219)

    def test_sink_copies_and_late_cleanup_cold_exit(self):
        def compute_with_cold_guard(items):
            acc = 0
            for item in items:
                a = item
                b = a
                c = b + 1
                if c > 1000:
                    # Cold exit exercising sunk temp copies & known-zero homes
                    return (a, b, c, acc)
                acc += c
            return acc

        normal = list(range(30))
        hot_expected = sum(i + 1 for i in normal)
        for _ in range(10):
            self.assertEqual(compute_with_cold_guard(normal), hot_expected)
        self.assertEqual(
            compute_with_cold_guard([1, 2, 1500, 4]),
            (1500, 1500, 1501, 5),
        )


if __name__ == "__main__":
    unittest.main()
