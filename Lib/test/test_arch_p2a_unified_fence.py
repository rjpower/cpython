"""Regression tests for Track P2A: Unified Observer / Risky-State Fallback Fence.

Covers:
- Monotonic observer epoch across global/local monitoring, sys.settrace, and
  nested C-callback / generator activations.
- Trace-JIT sunk container & ordinary own.Close exits preserving prev -> next
  line/edge transitions (including elided `try:` lines) and gating linked side
  traces (R6-Astra-1, R6-Astra-4).
- Method-JIT PEA-sunk single/multi-element tuple and list closes, live PEA
  tuples across del, caller-saved register preservation across cold drain
  without switch, and inlined callee closes (R6-Astra-2).
"""

import sys
import unittest
import weakref


class UnifiedObserverFenceTests(unittest.TestCase):
    def setUp(self):
        self._tool_id = 0
        self._tool_used = False
        self._saved_trace = sys.gettrace()

    def tearDown(self):
        sys.settrace(self._saved_trace)
        if self._tool_used:
            try:
                sys.monitoring.set_events(self._tool_id, 0)
            finally:
                sys.monitoring.free_tool_id(self._tool_id)
                self._tool_used = False

    def _use_tool(self, name):
        sys.monitoring.use_tool_id(self._tool_id, name)
        self._tool_used = True
        return self._tool_id

    def test_r6_astra_01_trace_sink_del_monitoring(self):
        """R6-Astra-1: Trace-JIT sunk tuple/list del enables monitoring;
        must not skip elided `try:` LINE or body LINE into a linked side trace."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_r6_1")
        ev = []

        class V:
            def __init__(self, i):
                self.i = i

            def __del__(self):
                if self.i == 45:
                    m.set_events(t, E.LINE | E.RAISE)

        def hot():
            acc = 0
            for i in range(60):
                items = (V(i), i) if i % 2 else [V(i), i]
                acc += items[1]
                del items
                try:
                    acc += 10 // (i - 45)
                except ZeroDivisionError:
                    acc ^= 1
            return acc

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(("LINE", ln - c.co_firstlineno))
            if c is hot.__code__ else None,
        )
        m.register_callback(
            t, E.RAISE,
            lambda c, off, exc: ev.append(("RAISE", type(exc).__name__))
            if c is hot.__code__ else None,
        )
        hot()
        self.assertEqual(
            ev[:5],
            [("LINE", 6), ("LINE", 7), ("RAISE", "ZeroDivisionError"),
             ("LINE", 8), ("LINE", 9)],
        )

    def test_r6_astra_02_method_pea_single_tuple_del_monitoring(self):
        """R6-Astra-2: Method-JIT PEA-sunk 1-tuple del enables monitoring."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_r6_2")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT)

        def work(i):
            a, b = i + 3, i - 1
            v = V()
            box = (v,)
            del v
            del box
            if i & 1:
                return a + b
            return a - b

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(("LINE", ln - c.co_firstlineno))
            if c is work.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_LEFT,
            lambda c, off, dst: ev.append("BL") if c is work.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_RIGHT,
            lambda c, off, dst: ev.append("BR") if c is work.__code__ else None,
        )
        for i in range(150):
            armed[0] = (i == 145)
            work(i)
        self.assertEqual(ev[:4], [("LINE", 6), "BL", ("LINE", 7), ("LINE", 1)])

    def test_method_pea_multi_tuple_del_monitoring(self):
        """Multi-element PEA-sunk tuple del (frame.DrainFinalizers path)."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_pea_t2")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT)

        def work(i):
            a, b = i + 3, i - 1
            v1 = V()
            v2 = V()
            box = (v1, v2)
            del v1
            del v2
            del box
            if i & 1:
                return a + b
            return a - b

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(("LINE", ln - c.co_firstlineno))
            if c is work.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_LEFT,
            lambda c, off, dst: ev.append("BL") if c is work.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_RIGHT,
            lambda c, off, dst: ev.append("BR") if c is work.__code__ else None,
        )
        for i in range(150):
            armed[0] = (i == 145)
            work(i)
        self.assertEqual(ev[:4], [("LINE", 8), "BL", ("LINE", 9), ("LINE", 1)])

    def test_method_pea_list_del_monitoring(self):
        """PEA-sunk 1-element and 2-element list del enabling monitoring."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_pea_list")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT)

        def work1(i):
            a, b = i + 3, i - 1
            v = V()
            box = [v]
            del v
            del box
            if i & 1:
                return a + b
            return a - b

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(("LINE", ln - c.co_firstlineno))
            if c is work1.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_LEFT,
            lambda c, off, dst: ev.append("BL") if c is work1.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_RIGHT,
            lambda c, off, dst: ev.append("BR") if c is work1.__code__ else None,
        )
        for i in range(150):
            armed[0] = (i == 145)
            work1(i)
        self.assertEqual(ev[:4], [("LINE", 6), "BL", ("LINE", 7), ("LINE", 1)])

    def test_method_pea_live_tuple_across_del_monitoring(self):
        """PEA-sunk tuple still live across del v whose __del__ enables monitoring."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_pea_live")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT)

        def work(i):
            a, b = i + 3, i - 1
            box = (a, b)
            v = V()
            del v
            if i & 1:
                return box[0] + box[1]
            return box[0] - box[1]

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(("LINE", ln - c.co_firstlineno))
            if c is work.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_LEFT,
            lambda c, off, dst: ev.append("BL") if c is work.__code__ else None,
        )
        m.register_callback(
            t, E.BRANCH_RIGHT,
            lambda c, off, dst: ev.append("BR") if c is work.__code__ else None,
        )
        results = []
        for i in range(150):
            armed[0] = (i == 145)
            results.append(work(i))
        self.assertEqual(results[145], (145 + 3) + (145 - 1))
        self.assertEqual(ev[:4], [("LINE", 5), "BL", ("LINE", 6), ("LINE", 1)])

    def test_r6_astra_04_trace_del_settrace_drops_line(self):
        """R6-Astra-4: Trace-JIT del v attaching sys.settrace + f.f_trace."""
        lines = []
        live = [False]

        def trace(f, ev, arg):
            if f.f_code is target.__code__:
                lines.append((ev, f.f_lineno - f.f_code.co_firstlineno))
                return trace

        class V:
            def __del__(self):
                if live[0]:
                    f = sys._getframe(1)
                    sys.settrace(trace)
                    f.f_trace = trace

        def target():
            s = 0
            for i in range(65):
                if i == 45:
                    v = V()
                    del v
                s += i
                for j in range(2):
                    s += j
                s += 1
            return s

        for _ in range(48):
            target()
        live[0] = True
        res = target()
        self.assertEqual(res, sum(range(65)) + 65 * 2)
        self.assertEqual(
            lines[:5],
            [("line", 6), ("line", 7), ("line", 8), ("line", 7), ("line", 8)],
        )

    def test_nested_c_callback_local_monitoring_monotonic_epoch(self):
        """Inner C callback #1 sets local events on outer code; callback #2
        runs in observing evaluator and returns; outer frame must still switch."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_nested_local")
        ev = []
        armed = [False]

        def outer(xs):
            def key(x):
                if armed[0] and x == 3:
                    armed[0] = False
                    m.set_local_events(t, outer.__code__, E.LINE)
                return -x

            ys = sorted(xs, key=key)
            s = ys[0] + ys[-1]
            return s

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(ln - c.co_firstlineno)
            if c is outer.__code__ else None,
        )
        try:
            for i in range(150):
                armed[0] = (i == 145)
                res = outer([3, 1, 2, 0])
                self.assertEqual(res, 3)
        finally:
            m.set_local_events(t, outer.__code__, 0)
        self.assertEqual(ev[:3], [8, 9, 1])

    def test_generator_drain_callback_enables_outer_monitoring(self):
        """Generator drain (list(gen())) where yield item enables local events
        on outer frame must propagate the monotonic observer epoch."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_gen_drain")
        ev = []
        armed = [False]

        def gen(n, code):
            for i in range(n):
                if armed[0] and i == 1:
                    armed[0] = False
                    m.set_local_events(t, code, E.LINE)
                yield i * 2

        def outer():
            vals = list(gen(4, outer.__code__))
            total = vals[0] + vals[-1]
            return total

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(ln - c.co_firstlineno)
            if c is outer.__code__ else None,
        )
        try:
            for i in range(150):
                armed[0] = (i == 145)
                self.assertEqual(outer(), 6)
        finally:
            m.set_local_events(t, outer.__code__, 0)
        self.assertEqual(ev[:3], [2, 3, 1])

    def test_live_regs_preserved_across_cold_drain_and_switch(self):
        """Caller-saved live arithmetic intermediates across del v / del box
        must stay intact when __del__ runs without switching AND when switching."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_live_regs")
        ev = []
        armed = [False]
        dels = [0]

        class V:
            def __del__(self):
                dels[0] += 1
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE)

        def compute(x, y):
            p = x * 3 + 1
            q = y * 5 - 2
            r = p + q
            v = V()
            box = (v,)
            del v
            del box
            return p + q + r

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(ln - c.co_firstlineno)
            if c is compute.__code__ else None,
        )
        for i in range(150):
            armed[0] = (i == 145)
            got = compute(i, i + 1)
            p = i * 3 + 1
            q = (i + 1) * 5 - 2
            self.assertEqual(got, p + q + (p + q))
        self.assertEqual(dels[0], 150)
        self.assertEqual(ev[:2], [8, 1])

    def test_inlined_callee_mode1_del_monitoring(self):
        """Mode-1 inlined callee with owned local del enables monitoring."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_inline_m1_del")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE)

        def callee(x):
            v = V()
            del v
            y = x + 1
            return y

        def caller(i):
            r = callee(i)
            z = r * 2
            return z

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append((c.co_name, ln - c.co_firstlineno))
            if c in (callee.__code__, caller.__code__) else None,
        )
        for i in range(200):
            armed[0] = (i == 195)
            self.assertEqual(caller(i), (i + 1) * 2)
        self.assertEqual(
            ev[:4],
            [("callee", 3), ("callee", 4), ("caller", 2), ("caller", 3)],
        )

    def test_inlined_callee_mode0_return_close_monitoring(self):
        """Mode-0 inlined callee returning to caller whose temp arg close
        triggers __del__ enabling monitoring must not drop caller's next LINE."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_inline_m0_close")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE)

        def callee(v, x):
            return x + 1

        def caller(i):
            r = callee(V(), i)
            z = r * 2
            return z

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append((c.co_name, ln - c.co_firstlineno))
            if c in (callee.__code__, caller.__code__) else None,
        )
        for i in range(200):
            armed[0] = (i == 195)
            self.assertEqual(caller(i), (i + 1) * 2)
        self.assertEqual(
            ev[:4],
            [("caller", 2), ("caller", 3), ("caller", 1), ("callee", 1)],
        )

    def test_inlined_callee_param_del_requires_mode1_sync_del(self):
        """An otherwise pure callee executing `del param` must require Mode-1
        inlining so __del__ runs synchronously inside the callee (before the
        following callee statements) rather than deferring to caller commit."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_inline_param_del")
        ev = []
        armed = [False]

        class V:
            def __del__(self):
                if armed[0]:
                    armed[0] = False
                    m.set_events(t, E.LINE)

        def callee(v, x):
            del v
            y = x + 1
            return y

        def caller(i):
            r = callee(V(), i)
            z = r * 2
            return z

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append((c.co_name, ln - c.co_firstlineno))
            if c in (callee.__code__, caller.__code__) else None,
        )
        for i in range(200):
            armed[0] = (i == 195)
            self.assertEqual(caller(i), (i + 1) * 2)
        self.assertEqual(
            ev[:4],
            [("callee", 2), ("callee", 3), ("caller", 2), ("caller", 3)],
        )

    def test_weakref_callback_del_monitoring(self):
        """Weakref callback on del obj inside hot loop enables monitoring."""
        m, E = sys.monitoring, sys.monitoring.events
        t = self._use_tool("p2a_weakref")
        ev = []
        armed = [False]

        class Box:
            pass

        def on_dead(_ref):
            if armed[0]:
                armed[0] = False
                m.set_events(t, E.LINE)

        def hot():
            s = 0
            refs = []
            for i in range(80):
                b = Box()
                refs.append(weakref.ref(b, on_dead))
                if i == 50:
                    armed[0] = True
                del b
                s += i
            return s

        m.register_callback(
            t, E.LINE,
            lambda c, ln: ev.append(ln - c.co_firstlineno)
            if c is hot.__code__ else None,
        )
        self.assertEqual(hot(), sum(range(80)))
        self.assertEqual(ev[:2], [9, 3])


if __name__ == "__main__":
    unittest.main()
