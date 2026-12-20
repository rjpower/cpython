"""Behavioral regression tests for Iter 44 Track 44A (Round 5 sys.monitoring fixes).

Covers all 6 Round 5 sys.monitoring switch and offset parity faults:
  - R5-Astra-1: Method-JIT own.Close / __del__() enabling sys.monitoring drops next LINE
  - R5-Opus-1:  Trace-JIT set_local_events() inside sorted(key=...) on inlined callee drops LINE
  - R5-Opus-2:  Trace-JIT set_local_events() inside sorted(key=...) on traced function drops LINE
  - R5-Opus-3:  Fused compare/truth/for-iter branch enabling BRANCH_LEFT/RIGHT drops branch event
  - R5-Opus-4 / R5-Astra-2a: Propagated Python CALL RAISE offset vs synchronous failing CALL offset
  - R5-Opus-5 / R5-Astra-2b: EXCEPTION_HANDLED offset on elided COPY 3 cleanup handler entries
"""

import dis
import sys
import unittest

E = sys.monitoring.events


def _parse_exception_handlers(code):
    """Parse CPython's co_exceptiontable and return sorted handler target byte offsets."""
    data = code.co_exceptiontable
    i = 0
    n = len(data)
    handlers = []

    def read_varint():
        nonlocal i
        b = data[i]
        i += 1
        val = b & 0x3F
        while b & 0x40:
            b = data[i]
            i += 1
            val = (val << 6) | (b & 0x3F)
        return val

    while i < n:
        start = read_varint() * 2
        length = read_varint() * 2
        target = read_varint() * 2
        depth_lasti = read_varint()
        handlers.append((start, start + length, target, depth_lasti))
    return handlers


def _find_op_offsets(code, *opnames):
    return [ins.offset for ins in dis.get_instructions(code) if ins.opname in opnames]


def _find_pop_jumps(code):
    """Return list of (offset, fallthrough_offset, target_offset) for POP_JUMP_IF_*."""
    insns = list(dis.get_instructions(code))
    out = []
    for i, ins in enumerate(insns):
        if ins.opname.startswith("POP_JUMP_IF_"):
            nxt = i + 1
            if nxt + 1 < len(insns) and insns[nxt].opname == "NOT_TAKEN":
                nxt += 1
            out.append((ins.offset, insns[nxt].offset, ins.argval))
    return out


class MonitoringTestCase(unittest.TestCase):
    TOOL = 5

    def setUp(self):
        sys.monitoring.use_tool_id(self.TOOL, "test_iter44a_r5")

    def tearDown(self):
        sys.monitoring.set_events(self.TOOL, 0)
        for ev in (
            E.LINE,
            E.BRANCH_LEFT,
            E.BRANCH_RIGHT,
            E.CALL,
            E.C_RAISE,
            E.RAISE,
            E.RERAISE,
            E.EXCEPTION_HANDLED,
            E.PY_UNWIND,
        ):
            sys.monitoring.register_callback(self.TOOL, ev, None)
        sys.monitoring.free_tool_id(self.TOOL)


class TestDelFinalizerMonitoringSwitch(MonitoringTestCase):
    """R5-Astra-1: __del__ enabling monitoring inside Method-JIT own.Close."""

    def test_del_enables_global_line_inside_hot_callee(self):
        tool = self.TOOL
        seen = []

        class V:
            armed = False

            def __del__(self):
                if V.armed:
                    V.armed = False
                    sys.monitoring.set_events(tool, E.LINE)

        def callee(n):
            acc = 0
            for i in range(n):
                v = V()
                del v
                acc += i
            return acc

        def driver():
            for _ in range(100):
                callee(2)
            V.armed = True
            return callee(3)

        base = callee.__code__.co_firstlineno

        def on_line(code, lineno):
            if code is callee.__code__:
                seen.append(lineno - base)

        sys.monitoring.register_callback(tool, E.LINE, on_line)
        res = driver()
        self.assertEqual(res, 3)
        # On i=0, del v arms monitoring on line +4, so line +5 (acc += i)
        # MUST fire immediately, followed by loop iterations i=1, i=2 and return.
        self.assertEqual(seen, [5, 2, 3, 4, 5, 2, 3, 4, 5, 2, 6])

    def test_del_enables_local_line_with_live_locals_and_merge(self):
        tool = self.TOOL
        seen = []

        class V:
            armed = False
            target = None

            def __del__(self):
                if V.armed:
                    V.armed = False
                    sys.monitoring.set_local_events(tool, V.target, E.LINE)

        def callee(flag):
            a = 10
            b = 20
            v = V()
            del v
            if flag:
                c = a + b
            else:
                c = a - b
            return c + a

        V.target = callee.__code__
        base = callee.__code__.co_firstlineno

        def on_line(code, lineno):
            if code is callee.__code__:
                seen.append(lineno - base)

        sys.monitoring.register_callback(tool, E.LINE, on_line)
        for _ in range(250):
            callee(True)
            callee(False)
        V.armed = True
        self.assertEqual(callee(True), 40)
        self.assertEqual(seen, [5, 6, 9])

        seen.clear()
        sys.monitoring.set_local_events(tool, callee.__code__, 0)
        V.armed = True
        self.assertEqual(callee(False), 0)
        self.assertEqual(seen, [5, 8, 9])

    def test_overwrite_finalizer_enables_line(self):
        tool = self.TOOL
        seen = []

        class V:
            armed = False

            def __del__(self):
                if V.armed:
                    V.armed = False
                    sys.monitoring.set_events(tool, E.LINE)

        def callee(n):
            acc = 0
            for i in range(n):
                v = V()
                v = None
                acc += i + (0 if v is None else 1)
            return acc

        base = callee.__code__.co_firstlineno

        def on_line(code, lineno):
            if code is callee.__code__:
                seen.append(lineno - base)

        sys.monitoring.register_callback(tool, E.LINE, on_line)
        for _ in range(200):
            callee(2)
        V.armed = True
        self.assertEqual(callee(2), 1)
        self.assertEqual(seen, [5, 2, 3, 4, 5, 2, 6])

    def test_del_inside_generator_preserves_caller_switch(self):
        tool = self.TOOL
        seen = []

        class V:
            armed = False

            def __del__(self):
                if V.armed:
                    V.armed = False
                    sys.monitoring.set_events(tool, E.LINE)

        def gen():
            v = V()
            yield 1
            del v
            yield 2

        def caller():
            g = gen()
            a = next(g)
            b = next(g)
            return a + b

        base = caller.__code__.co_firstlineno

        def on_line(code, lineno):
            if code is caller.__code__:
                seen.append(lineno - base)

        sys.monitoring.register_callback(tool, E.LINE, on_line)
        for _ in range(200):
            caller()
        V.armed = True
        self.assertEqual(caller(), 3)
        self.assertEqual(seen, [4])


class TestTraceLocalMonitoringSwitch(MonitoringTestCase):
    """R5-Opus-1 & R5-Opus-2: set_local_events() inside C callbacks exits traces immediately."""

    def test_local_line_on_inlined_callee_from_sorted_key(self):
        tool = self.TOOL
        lines = []
        state = {"armed": False}

        def target(x):
            y = x + 1
            z = y * 2
            return z - 1

        def key_fn(x):
            if state["armed"]:
                state["armed"] = False
                sys.monitoring.set_local_events(tool, target.__code__, E.LINE)
            return x

        def hot(n):
            s = 0
            for i in range(n):
                if i == 192:
                    state["armed"] = True
                    sorted([2, 1], key=key_fn)
                s += target(i)
            return s

        sys.monitoring.register_callback(
            tool, E.LINE, lambda c, l: lines.append(l - target.__code__.co_firstlineno)
        )
        res = hot(256)
        self.assertEqual(res, sum((i + 1) * 2 - 1 for i in range(256)))
        # i = 192..255 inclusive = 64 calls * 3 lines = 192 LINE events.
        self.assertEqual(len(lines), 64 * 3)
        self.assertEqual(lines[:6], [1, 2, 3, 1, 2, 3])
        sys.monitoring.set_local_events(tool, target.__code__, 0)

    def test_local_line_on_traced_function_self_from_sorted_key(self):
        tool = self.TOOL
        lines = []
        state = {"armed": False}

        def hot(n):
            s = 0
            for i in range(n):
                if i == 220:
                    state["armed"] = True
                    sorted([2, 1], key=key_fn)
                s += i
            return s

        def key_fn(x):
            if state["armed"]:
                state["armed"] = False
                sys.monitoring.set_local_events(tool, hot.__code__, E.LINE)
            return x

        base = hot.__code__.co_firstlineno
        sys.monitoring.register_callback(
            tool, E.LINE, lambda c, l: lines.append(l - base)
        )
        res = hot(256)
        self.assertEqual(res, sum(range(256)))
        # Immediately after sorted() on i=220, line +6 (s += i) MUST fire,
        # followed by 35 remaining iterations (+2, +3, +6) and loop exit (+2, +7).
        self.assertEqual(lines[:5], [6, 2, 3, 6, 2])
        self.assertEqual(len(lines), 1 + 35 * 3 + 2)
        sys.monitoring.set_local_events(tool, hot.__code__, 0)

    def test_local_line_from_min_key_and_map(self):
        tool = self.TOOL
        lines = []
        state = {"armed": False}

        def callee(x):
            a = x + 2
            return a

        def key_fn(x):
            if state["armed"]:
                state["armed"] = False
                sys.monitoring.set_local_events(tool, callee.__code__, E.LINE)
            return x

        def hot_min(n):
            acc = 0
            for i in range(n):
                if i == 200:
                    state["armed"] = True
                    min([3, 1, 2], key=key_fn)
                acc += callee(i)
            return acc

        sys.monitoring.register_callback(
            tool, E.LINE, lambda c, l: lines.append(l - callee.__code__.co_firstlineno)
        )
        self.assertEqual(hot_min(220), sum(i + 2 for i in range(220)))
        self.assertEqual(len(lines), 20 * 2)
        sys.monitoring.set_local_events(tool, callee.__code__, 0)


class TestFusedCompareBranchMonitoring(MonitoringTestCase):
    """R5-Opus-3: Mid-word monitoring enable inside fused compare/truth/for-iter branches."""

    def test_fused_eq_branch_left_and_right(self):
        tool = self.TOOL
        events = []

        class K:
            armed = False

            def __eq__(self, other):
                if K.armed:
                    K.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                return True

        def f(k):
            x = 0
            if k == 1:
                x += 1
            if k == 1:
                x += 2
            return x

        sys.monitoring.register_callback(
            tool,
            E.BRANCH_LEFT,
            lambda c, o, d: events.append(("BL", o, d)) if c is f.__code__ else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_RIGHT,
            lambda c, o, d: events.append(("BR", o, d)) if c is f.__code__ else None,
        )

        k = K()
        for _ in range(200):
            f(k)
        K.armed = True
        self.assertEqual(f(k), 3)
        sys.monitoring.set_events(tool, 0)

        jumps = _find_pop_jumps(f.__code__)
        self.assertEqual(len(jumps), 2)
        expected = [
            ("BL", jumps[0][0], jumps[0][1]),
            ("BL", jumps[1][0], jumps[1][1]),
        ]
        self.assertEqual(events, expected)

    def test_fused_lt_and_temp_eq_branches(self):
        tool = self.TOOL
        events = []

        class KLt:
            armed = False

            def __lt__(self, other):
                if KLt.armed:
                    KLt.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                return False

        class KTemp:
            armed = False

            def __eq__(self, other):
                if KTemp.armed:
                    KTemp.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                return True

        def f_lt(k):
            x = 0
            if k < 1:
                x += 1
            if k < 1:
                x += 2
            return x

        def f_temp():
            x = 0
            if KTemp() == 1:
                x += 1
            if KTemp() == 1:
                x += 2
            return x

        watched = {f_lt.__code__, f_temp.__code__}
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_LEFT,
            lambda c, o, d: events.append(("BL", o, d)) if c in watched else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_RIGHT,
            lambda c, o, d: events.append(("BR", o, d)) if c in watched else None,
        )

        k = KLt()
        for _ in range(200):
            f_lt(k)
        KLt.armed = True
        self.assertEqual(f_lt(k), 0)
        sys.monitoring.set_events(tool, 0)
        lt_jumps = [
            ins
            for ins in dis.get_instructions(f_lt.__code__)
            if ins.opname.startswith("POP_JUMP_IF_")
        ]
        self.assertEqual(
            events,
            [
                ("BR", lt_jumps[0].offset, lt_jumps[0].argval),
                ("BR", lt_jumps[1].offset, lt_jumps[1].argval),
            ],
        )

        events.clear()
        for _ in range(200):
            f_temp()
        KTemp.armed = True
        self.assertEqual(f_temp(), 3)
        sys.monitoring.set_events(tool, 0)
        self.assertEqual(len(events), 2)
        self.assertEqual([e[0] for e in events], ["BL", "BL"])

    def test_fused_contains_and_set_membership_branches(self):
        tool = self.TOOL
        events = []

        class Box:
            armed = False

            def __contains__(self, item):
                if Box.armed:
                    Box.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                return True

        class Key:
            armed = False

            def __hash__(self):
                return 7

            def __eq__(self, other):
                if Key.armed:
                    Key.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                return True

        def f_contains(b):
            x = 0
            if 1 in b:
                x += 1
            if 1 in b:
                x += 2
            return x

        def f_set_in(k, s):
            x = 0
            if k in s:
                x += 1
            if k in s:
                x += 2
            return x

        watched = {f_contains.__code__, f_set_in.__code__}
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_LEFT,
            lambda c, o, d: events.append(("BL", o, d)) if c in watched else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_RIGHT,
            lambda c, o, d: events.append(("BR", o, d)) if c in watched else None,
        )

        b = Box()
        for _ in range(200):
            f_contains(b)
        Box.armed = True
        self.assertEqual(f_contains(b), 3)
        sys.monitoring.set_events(tool, 0)
        self.assertEqual([e[0] for e in events], ["BL", "BL"])

        events.clear()
        s = {Key()}
        k = Key()
        for _ in range(200):
            f_set_in(k, s)
        Key.armed = True
        self.assertEqual(f_set_in(k, s), 3)
        sys.monitoring.set_events(tool, 0)
        self.assertEqual([e[0] for e in events], ["BL", "BL"])

    def test_fused_bool_truth_branch_specialized_slot(self):
        tool = self.TOOL
        events = []

        class Truth:
            armed = False

            def __bool__(self):
                if Truth.armed:
                    Truth.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                return True

        def f_bool(k):
            x = 0
            if k:
                x += 1
            if k:
                x += 2
            return x

        sys.monitoring.register_callback(
            tool,
            E.BRANCH_LEFT,
            lambda c, o, d: events.append(("BL", o, d)) if c is f_bool.__code__ else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_RIGHT,
            lambda c, o, d: events.append(("BR", o, d)) if c is f_bool.__code__ else None,
        )

        k = Truth()
        for _ in range(200):
            f_bool(k)
        Truth.armed = True
        self.assertEqual(f_bool(k), 3)
        sys.monitoring.set_events(tool, 0)
        jumps = _find_pop_jumps(f_bool.__code__)
        self.assertEqual(
            events,
            [
                ("BL", jumps[0][0], jumps[0][1]),
                ("BL", jumps[1][0], jumps[1][1]),
            ],
        )

    def test_fused_for_iter_branch_and_line(self):
        tool = self.TOOL
        events = []

        class Iter:
            armed = False
            ev = 0

            def __init__(self, n):
                self.n = n

            def __iter__(self):
                return self

            def __next__(self):
                if Iter.armed:
                    Iter.armed = False
                    sys.monitoring.set_events(tool, Iter.ev)
                if self.n <= 0:
                    raise StopIteration
                self.n -= 1
                return self.n

        def f_iter(it):
            x = 0
            for v in it:
                x += v
            return x

        base = f_iter.__code__.co_firstlineno
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_LEFT,
            lambda c, o, d: events.append(("BL", o, d)) if c is f_iter.__code__ else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.BRANCH_RIGHT,
            lambda c, o, d: events.append(("BR", o, d)) if c is f_iter.__code__ else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.LINE,
            lambda c, l: events.append(("L", l - base)) if c is f_iter.__code__ else None,
        )

        for _ in range(200):
            f_iter(Iter(2))
        Iter.ev = E.BRANCH_LEFT | E.BRANCH_RIGHT
        Iter.armed = True
        self.assertEqual(f_iter(Iter(2)), 1)
        sys.monitoring.set_events(tool, 0)
        # FOR_ITER is a single CPython opcode (not fused), so enabling
        # BRANCH_LEFT/BRANCH_RIGHT inside __next__ does not retroactively fire
        # for the in-flight FOR_ITER; the remaining 2 iterations fire BL, BR.
        self.assertEqual([e[0] for e in events], ["BL", "BR"])

        events.clear()
        Iter.ev = E.LINE
        Iter.armed = True
        self.assertEqual(f_iter(Iter(2)), 1)
        sys.monitoring.set_events(tool, 0)
        # Enabling LINE inside __next__ immediately fires the loop body line (+3).
        self.assertEqual(events, [("L", 3), ("L", 2), ("L", 3), ("L", 2), ("L", 4)])

    def test_fused_branch_callback_raises_exception(self):
        tool = self.TOOL

        class Boom(Exception):
            pass

        class K:
            armed = False

            def __eq__(self, other):
                if K.armed:
                    K.armed = False
                    sys.monitoring.set_events(tool, E.BRANCH_LEFT)
                return True

        def f(k):
            if k == 1:
                return 1
            return 0

        def on_bl(code, off, dst):
            if code is f.__code__:
                raise Boom("branch boom")

        sys.monitoring.register_callback(tool, E.BRANCH_LEFT, on_bl)
        k = K()
        for _ in range(200):
            self.assertEqual(f(k), 1)
        K.armed = True
        with self.assertRaises(Boom):
            f(k)

    def test_fused_branch_enabled_while_line_already_observing(self):
        tool = self.TOOL
        events = []

        class K:
            armed = False

            def __eq__(self, other):
                if K.armed:
                    K.armed = False
                    sys.monitoring.set_events(tool, E.LINE | E.BRANCH_LEFT)
                return True

        def f(k):
            x = 0
            if k == 1: x += 1
            if k == 1: x += 2
            return x

        sys.monitoring.register_callback(
            tool,
            E.BRANCH_LEFT,
            lambda c, o, d: events.append(("BL", o, d)) if c is f.__code__ else None,
        )
        sys.monitoring.register_callback(tool, E.LINE, lambda c, l: None)
        sys.monitoring.set_events(tool, E.LINE)
        K.armed = True
        self.assertEqual(f(K()), 3)
        sys.monitoring.set_events(tool, 0)
        jumps = _find_pop_jumps(f.__code__)
        self.assertEqual(
            events,
            [("BL", jumps[0][0], jumps[0][1]), ("BL", jumps[1][0], jumps[1][1])],
        )


class TestRaiseAndExceptionHandledOffsets(MonitoringTestCase):
    """R5-Opus-4, R5-Opus-5, R5-Astra-2a, R5-Astra-2b: exact RAISE & EXCEPTION_HANDLED offsets."""

    def test_propagated_python_call_raise_offsets(self):
        tool = self.TOOL
        events = []

        def callee(a, b=0):
            raise KeyError(a + b)

        class Obj:
            def meth(self, a):
                raise KeyError(a)

        def caller_pos():
            try:
                callee(1)
            except KeyError:
                pass

        def caller_kw():
            try:
                callee(1, b=2)
            except KeyError:
                pass

        def caller_ex():
            args = (1,)
            try:
                callee(*args)
            except KeyError:
                pass

        def caller_meth():
            o = Obj()
            try:
                o.meth(1)
            except KeyError:
                pass

        watched = {
            callee.__code__,
            Obj.meth.__code__,
            caller_pos.__code__,
            caller_kw.__code__,
            caller_ex.__code__,
            caller_meth.__code__,
        }

        def on_raise(code, offset, exc):
            if code in watched:
                events.append((code.co_name, offset, type(exc).__name__))

        sys.monitoring.register_callback(tool, E.RAISE, on_raise)
        sys.monitoring.set_events(tool, E.RAISE)

        cases = [
            (caller_pos, callee.__code__, "CALL"),
            (caller_kw, callee.__code__, "CALL_KW"),
            (caller_ex, callee.__code__, "CALL_FUNCTION_EX"),
            (caller_meth, Obj.meth.__code__, "CALL"),
        ]
        for caller_fn, callee_code, call_op in cases:
            events.clear()
            sys.monitoring.set_events(tool, E.RAISE)
            caller_fn()
            sys.monitoring.set_events(tool, 0)
            callee_raise = _find_op_offsets(callee_code, "RAISE_VARARGS")[0]
            caller_call = _find_op_offsets(caller_fn.__code__, call_op)[-1]
            # DIV-MON-001: RAISE reports the register-IR word's clean co_code
            # offset (the CALL instruction start offset, not call_offset - 2).
            self.assertEqual(
                events,
                [
                    (callee_code.co_name, callee_raise, "KeyError"),
                    (caller_fn.__code__.co_name, caller_call, "KeyError"),
                ],
                msg=f"mismatch for {caller_fn.__name__} ({call_op})",
            )

    def test_synchronous_failing_c_call_raise_offset(self):
        tool = self.TOOL
        events = []

        def f():
            try:
                len(0)
            except TypeError:
                pass

        for name, ev in (("CALL", E.CALL), ("C_RAISE", E.C_RAISE), ("RAISE", E.RAISE)):
            sys.monitoring.register_callback(
                tool,
                ev,
                lambda c, o, *rest, _n=name: events.append((_n, o))
                if c is f.__code__
                else None,
            )
        sys.monitoring.set_events(tool, E.CALL | E.RAISE)
        f()
        sys.monitoring.set_events(tool, 0)

        call_off = _find_op_offsets(f.__code__, "CALL")[0]
        # DIV-MON-001: CALL, C_RAISE, and RAISE all report CALL's clean word offset.
        self.assertEqual(
            events,
            [("CALL", call_off), ("C_RAISE", call_off), ("RAISE", call_off)],
        )

    def test_exception_handled_cleanup_handler_offsets(self):
        tool = self.TOOL
        handled = []

        def f():
            try:
                try:
                    raise KeyError("k")
                except KeyError:
                    raise
            except KeyError:
                pass

        sys.monitoring.register_callback(
            tool,
            E.EXCEPTION_HANDLED,
            lambda c, o, e: handled.append((o, type(e).__name__))
            if c is f.__code__
            else None,
        )
        sys.monitoring.set_events(tool, E.EXCEPTION_HANDLED)
        f()
        sys.monitoring.set_events(tool, 0)

        # Three EXCEPTION_HANDLED events: inner except, inner cleanup, and
        # outer except. Under DIV-MON-001, offsets are word-granular (even,
        # valid co_code offsets landing on the handler IR word, e.g. POP_EXCEPT
        # when leading COPY 3 is elided).
        self.assertEqual(len(handled), 3)
        self.assertEqual([t for _, t in handled], ["KeyError", "KeyError", "KeyError"])
        ins_by_off = {ins.offset: ins for ins in dis.get_instructions(f.__code__)}
        for off, _ in handled:
            self.assertEqual(off % 2, 0)
            self.assertIn(off, ins_by_off)
        self.assertIn(ins_by_off[handled[1][0]].opname, ("COPY", "POP_EXCEPT"))

    def test_nested_fail_and_caller_full_exception_trace(self):
        tool = self.TOOL
        events = []

        def fail():
            try:
                raise KeyError("k")
            except KeyError:
                raise

        def caller():
            try:
                fail()
            except KeyError:
                pass

        watched = {fail.__code__, caller.__code__}
        for name, ev in (
            ("RAISE", E.RAISE),
            ("EXCEPTION_HANDLED", E.EXCEPTION_HANDLED),
            ("RERAISE", E.RERAISE),
            ("PY_UNWIND", E.PY_UNWIND),
        ):
            sys.monitoring.register_callback(
                tool,
                ev,
                lambda c, o, exc, _n=name: events.append((_n, c.co_name, o))
                if c in watched
                else None,
            )
        sys.monitoring.set_events(
            tool, E.RAISE | E.EXCEPTION_HANDLED | E.RERAISE | E.PY_UNWIND
        )
        caller()
        sys.monitoring.set_events(tool, 0)

        fail_raises = _find_op_offsets(fail.__code__, "RAISE_VARARGS")
        fail_reraises = _find_op_offsets(fail.__code__, "RERAISE")
        fail_pop_excepts = _find_op_offsets(fail.__code__, "POP_EXCEPT")
        fail_handlers = [t for _, _, t, _ in _parse_exception_handlers(fail.__code__)]
        caller_call = _find_op_offsets(caller.__code__, "CALL")[0]
        caller_handlers = [t for _, _, t, _ in _parse_exception_handlers(caller.__code__)]

        # DIV-MON-001: exception events report clean register-IR word offsets;
        # the inner cleanup handler's elided COPY 3 maps to POP_EXCEPT.
        self.assertEqual(
            events,
            [
                ("RAISE", "fail", fail_raises[0]),
                ("EXCEPTION_HANDLED", "fail", fail_handlers[0]),
                ("RERAISE", "fail", fail_raises[1]),
                ("EXCEPTION_HANDLED", "fail", fail_pop_excepts[-1]),
                ("RERAISE", "fail", fail_reraises[-1]),
                ("PY_UNWIND", "fail", fail_reraises[-1]),
                ("RAISE", "caller", caller_call),
                ("EXCEPTION_HANDLED", "caller", caller_handlers[0]),
            ],
        )


if __name__ == "__main__":
    unittest.main()
