"""Regression tests for Iter 81 Method-JIT Rule V68 virtual-iterator slot-step
unpack-bail observer fence (`lower/viter.c` `unpack_bail_bid`).

When an inner virtual iterator with 2-tuple unpacking (`enumerate()`, `zip()`,
adjacent-zip) is nested inside an outer virtual iterator, finalizing the outer
virtual iterator wraps `unpack_bail_bid -> interp_unpack` in an outer
materialization trampoline at `vl->unpack_w`.  `unpack_bail_bid` follows
`obj.SlotStep` (`drain_after=1`) and therefore must emit `fast_drain_after=1`
with `mj_make_drain_loc(m, hc->w, vl->unpack_w)` so Rule V68 holds and any
observer armed during `tp_iternext` or displaced-slot `__del__` diverts cleanly
before entering `vl->unpack_w`.
"""

import sys
import unittest
import weakref

E = sys.monitoring.events
TOOL_ID = 4


class _MonitorHelper:
    def __init__(self, target_code, events_to_register=(E.LINE,)):
        self.target = target_code
        self.events_to_register = events_to_register
        self.events = []

    def __enter__(self):
        sys.monitoring.use_tool_id(TOOL_ID, "iter81_viter_v68")
        if E.LINE in self.events_to_register:
            sys.monitoring.register_callback(TOOL_ID, E.LINE, self._on_line)
        return self

    def __exit__(self, *exc):
        sys.monitoring.set_events(TOOL_ID, 0)
        for ev in self.events_to_register:
            sys.monitoring.register_callback(TOOL_ID, ev, None)
        sys.monitoring.free_tool_id(TOOL_ID)

    def _on_line(self, code, line):
        if code is self.target:
            self.events.append(("L", line - code.co_firstlineno))


class Iter81ViterV68Tests(unittest.TestCase):
    def test_nested_zip_enumerate_default_mode_trace_unviable(self):
        # >10 branches in the inner enumerate() loop makes MJ_VITER_ENUM
        # compile even in default PYTHON_JIT=on PYTHON_TRACE=on mode.
        def f_nested_prod(a, b, d_seq, c):
            acc = 0
            for x, y in zip(a, b):
                for j, w in enumerate(d_seq):
                    if j == 100: acc += 1
                    if j == 101: acc += 1
                    if j == 102: acc += 1
                    if j == 103: acc += 1
                    if j == 104: acc += 1
                    if j == 105: acc += 1
                    if j == 106: acc += 1
                    if j == 107: acc += 1
                    if j == 108: acc += 1
                    if j == 109: acc += 1
                    if j == 110: acc += 1
                    if j == 1:
                        z = c[y]; c[y] = None; z = None
                        acc += x + y + w
            return acc

        xs = list(range(6))
        ys = list(range(6))
        ds = [10, 20, 30]
        expected = sum(x + y + 20 for x, y in zip(xs, ys))
        for _ in range(2000):
            self.assertEqual(f_nested_prod(xs, ys, ds, [0] * 6), expected)

    def test_nested_zip_enumerate_dynamic_start_and_observer_arm(self):
        armed = False
        ev = []

        class Trigger:
            def __init__(self, k, arm=False):
                self.k = k
                self.arm = arm

            def __del__(self):
                if armed and self.arm:
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                    ev.append(("ARM", self.k))

        def f_nested_dyn(a, b, d_seq, start, c):
            acc = 0
            for x, y in zip(a, b):
                for j, w in enumerate(d_seq, start):
                    if j == 100: acc += 1
                    if j == 101: acc += 1
                    if j == 102: acc += 1
                    if j == 103: acc += 1
                    if j == 104: acc += 1
                    if j == 105: acc += 1
                    if j == 106: acc += 1
                    if j == 107: acc += 1
                    if j == 108: acc += 1
                    if j == 109: acc += 1
                    if j == 110: acc += 1
                    if j == start + 1:
                        z = c[y]; c[y] = None; z = None
                        acc += x + y + w + j
            return acc

        t = Trigger(0)
        xs = list(range(6))
        ys = list(range(6))
        ds = [10, 20, 30]
        expected = sum(x + y + 20 + 6 for x, y in zip(xs, ys))
        for _ in range(2000):
            self.assertEqual(f_nested_dyn(xs, ys, ds, 5, [t] * 6), expected)

        items = [Trigger(i, i == 2) for i in range(6)]
        refs = [weakref.ref(obj) for obj in items]
        ev.clear()
        with _MonitorHelper(f_nested_dyn.__code__) as mon:
            mon.events = ev
            armed = True
            try:
                res = f_nested_dyn(xs, ys, ds, 5, items)
            finally:
                armed = False
        items.clear()
        self.assertEqual(res, expected)
        self.assertTrue(ev and ev[0] == ("ARM", 2), msg=f"unexpected events: {ev}")
        self.assertTrue(len(ev) >= 3, msg=f"missing LINE events after ARM: {ev}")
        self.assertTrue(all(r() is None for r in refs))

    def test_nested_viter_matrix_variants(self):
        # Nested zip-in-zip, zip-in-enumerate, enumerate-in-slice, and
        # adj-zip-in-zip — all with >10 inner branches so Method-JIT compiles
        # the nested viters under both default mode and JIT=always.
        def f_zip_in_zip(a, b, p, q):
            acc = 0
            for x, y in zip(a, b):
                for u, v in zip(p, q):
                    if u == 100: acc += 1
                    if u == 101: acc += 1
                    if u == 102: acc += 1
                    if u == 103: acc += 1
                    if u == 104: acc += 1
                    if u == 105: acc += 1
                    if u == 106: acc += 1
                    if u == 107: acc += 1
                    if u == 108: acc += 1
                    if u == 109: acc += 1
                    if u == 110: acc += 1
                    acc += x + y + u + v
            return acc

        def f_enum_in_slice(a, d_seq):
            acc = 0
            for x in a[1:5]:
                for j, w in enumerate(d_seq):
                    if j == 100: acc += 1
                    if j == 101: acc += 1
                    if j == 102: acc += 1
                    if j == 103: acc += 1
                    if j == 104: acc += 1
                    if j == 105: acc += 1
                    if j == 106: acc += 1
                    if j == 107: acc += 1
                    if j == 108: acc += 1
                    if j == 109: acc += 1
                    if j == 110: acc += 1
                    acc += x + j + w
            return acc

        def f_adj_zip_in_zip(a, b, s):
            acc = 0
            for x, y in zip(a, b):
                for u, v in zip(s, s[1:]):
                    if u == 100: acc += 1
                    if u == 101: acc += 1
                    if u == 102: acc += 1
                    if u == 103: acc += 1
                    if u == 104: acc += 1
                    if u == 105: acc += 1
                    if u == 106: acc += 1
                    if u == 107: acc += 1
                    if u == 108: acc += 1
                    if u == 109: acc += 1
                    if u == 110: acc += 1
                    acc += x + y + u + v
            return acc

        def f_zip_in_enum(a, p, q):
            acc = 0
            for idx, x in enumerate(a):
                for u, v in zip(p, q):
                    if u == 100: acc += 1
                    if u == 101: acc += 1
                    if u == 102: acc += 1
                    if u == 103: acc += 1
                    if u == 104: acc += 1
                    if u == 105: acc += 1
                    if u == 106: acc += 1
                    if u == 107: acc += 1
                    if u == 108: acc += 1
                    if u == 109: acc += 1
                    if u == 110: acc += 1
                    acc += idx + x + u + v
            return acc

        a = [1, 2, 3, 4, 5, 6]
        b = [10, 20, 30, 40, 50, 60]
        p = [2, 4, 6]
        q = [3, 5, 7]
        s = (1, 3, 6, 10)

        exp_zz = sum(x + y + u + v for x, y in zip(a, b) for u, v in zip(p, q))
        exp_es = sum(x + j + w for x in a[1:5] for j, w in enumerate(p))
        exp_az = sum(x + y + u + v for x, y in zip(a, b) for u, v in zip(s, s[1:]))
        exp_ze = sum(idx + x + u + v for idx, x in enumerate(a) for u, v in zip(p, q))

        for _ in range(1500):
            self.assertEqual(f_zip_in_zip(a, b, p, q), exp_zz)
            self.assertEqual(f_enum_in_slice(a, p), exp_es)
            self.assertEqual(f_adj_zip_in_zip(a, b, s), exp_az)
            self.assertEqual(f_zip_in_enum(a, p, q), exp_ze)

    def test_nested_viter_slot_step_unpack_bail_runtime_and_monitoring(self):
        # Directly exercise the materialized SlotStep -> unpack_bail_bid path
        # with an outer zip() viter live: warm up with built-in enumerate, then
        # shadow enumerate in the function's globals with a custom iterator
        # yielding non-tuple 2-element lists (and arming sys.monitoring inside
        # __next__ right before unpack_bail_bid exits to vl->unpack_w).
        src = """
def run_bail(a, b, d_seq):
    acc = 0
    for x, y in zip(a, b):
        for j, w in enumerate(d_seq):
            if j == 100: acc += 1
            if j == 101: acc += 1
            if j == 102: acc += 1
            if j == 103: acc += 1
            if j == 104: acc += 1
            if j == 105: acc += 1
            if j == 106: acc += 1
            if j == 107: acc += 1
            if j == 108: acc += 1
            if j == 109: acc += 1
            if j == 110: acc += 1
            acc += x + y + j + w
    return acc
"""
        ns = {}
        exec(compile(src, "<iter81_unpack_bail>", "exec"), ns)
        fn = ns["run_bail"]

        xs = [1, 2, 3, 4]
        ys = [10, 20, 30, 40]
        ds = [5, 6, 7]
        expected = sum(x + y + j + w for x, y in zip(xs, ys) for j, w in enumerate(ds))

        for _ in range(2000):
            self.assertEqual(fn(xs, ys, ds), expected)

        ev = []
        armed = False

        class ListPairIter:
            def __init__(self, seq):
                self._seq = seq
                self._i = 0

            def __iter__(self):
                return self

            def __next__(self):
                if self._i >= len(self._seq):
                    raise StopIteration
                idx = self._i
                val = self._seq[idx]
                self._i += 1
                if armed and idx == 1:
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                    ev.append(("ARM_NEXT", idx))
                # Yield a list (not an exact tuple) so slot_item_bid guards
                # fail and jump through unpack_bail_bid -> interp_unpack.
                return [idx, val]

        ns["enumerate"] = ListPairIter
        try:
            self.assertEqual(fn(xs, ys, ds), expected)
            with _MonitorHelper(fn.__code__) as mon:
                mon.events = ev
                armed = True
                try:
                    res = fn(xs, ys, ds)
                finally:
                    armed = False
            self.assertEqual(res, expected)
            self.assertTrue(any(e == ("ARM_NEXT", 1) for e in ev), msg=f"ev={ev}")
            self.assertTrue(any(isinstance(e, tuple) and e[0] == "L" for e in ev),
                            msg=f"missing LINE events after unpack_bail: {ev}")
        finally:
            ns.pop("enumerate", None)


if __name__ == "__main__":
    unittest.main()
