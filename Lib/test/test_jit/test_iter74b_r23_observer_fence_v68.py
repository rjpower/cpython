"""Regression & IR verifier (Rule V68) tests for post-Python-call observer
diversion across Method-JIT lowerings.

Exercises:
1. Single-word compact unpack (`be_emit_unpack_compact`, `run_count == 1`)
   and small-function polymorphic `Unpack.Generic`
   (`_PyMethodSpecial_ExpandUnpackGeneric` -> `obj.UnpackIterable`) arming
   `sys.monitoring` `E.LINE` and `sys.settrace` / `frame.f_trace`.
2. Fast numeric lowerings (`_PyMethodSpecial_ExpandBinaryGeneric` for `+`,
   `-`, `*` and `_PyMethodSpecial_ExpandUnaryNegFast` for `-x`) arming
   `sys.monitoring` `E.LINE`.
3. `_PyMethodJit_TryInlineCasesOp` cold fallbacks and direct-to-`next_bid`
   void fallbacks (`TryInlineBufferGetitem`, `TryInlineBufferSetitem`,
   `TryInlineDictContains`, `TryInlineDictStore`, `TryInlineSetAdd`,
   `TryInlineAttrGetL1`, `TryInlineAttrSetL1`).
4. Mode-0 inlined binary reflection (`inl_emit_binary_reflect_bid` ->
   `arith.BinaryAfterFirst` -> `RHS.__radd__`) arming `sys.monitoring`.
5. Virtual-iterator `obj.SlotStep` fallback (`lower/viter.c`, caught by
   Rule V68) arming `sys.monitoring` both on item yield and on exhaustion.
"""

import textwrap
import unittest

from test.test_jit._support import AVAILABLE, run


ALL_MODES = (
    ("jit=on", {"PYTHON_TRACE": "off"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "on"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
)


def _check_all_modes(testcase, source, modes=ALL_MODES):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestIter74bObserverFenceAndV68(unittest.TestCase):
    """Verify exact observer-diversion parity with interpreter across all
    Method-JIT post-Python-call paths enforced by Rule V68."""

    def test_compact_unpack_single_word_monitoring(self):
        src = textwrap.dedent("""\
            import sys

            events = []
            armed = False

            class TriggerIter:
                def __init__(self, vals):
                    self.vals = vals
                def __iter__(self):
                    global armed
                    if armed:
                        armed = False
                        sys.monitoring.use_tool_id(2, "t74b_01a")
                        sys.monitoring.register_callback(
                            2, sys.monitoring.events.LINE,
                            lambda code, ln: events.append(ln - code.co_firstlineno),
                        )
                        sys.monitoring.set_local_events(
                            2, big_unpack.__code__, sys.monitoring.events.LINE
                        )
                    return iter(self.vals)

            def big_unpack(seqs, spin=0):
                total = 0
                for _ in range(spin):
                    total += 1
                if spin:
                    return total
                a0, b0, c0 = seqs[0]
                a1, b1, c1 = seqs[1]
                a2, b2, c2 = seqs[2]
                a3, b3, c3 = seqs[3]
                a4, b4, c4 = seqs[4]
                a5, b5, c5 = seqs[5]
                a6, b6, c6 = seqs[6]
                a7, b7, c7 = seqs[7]
                a8, b8, c8 = seqs[8]
                a9, b9, c9 = seqs[9]
                x0 = 100
                x1 = 101
                x2 = 102
                x3 = 103
                x4 = 104
                x5 = 105
                x6 = 106
                x7 = 107
                x8 = 108
                x9 = 109
                x10 = 110
                x11 = 111
                if a0 is None:
                    x11 = 0
                a10, b10, c10 = seqs[10]
                a11, b11, c11 = seqs[11]
                a12, b12, c12 = seqs[12]
                a13, b13, c13 = seqs[13]
                a14, b14, c14 = seqs[14]
                a15, b15, c15 = seqs[15]
                a16, b16, c16 = seqs[16]
                a17, b17, c17 = seqs[17]
                a18, b18, c18 = seqs[18]
                a19, b19, c19 = seqs[19]
                a20, b20, c20 = seqs[20]
                a21, b21, c21 = seqs[21]
                a22, b22, c22 = seqs[22]
                a23, b23, c23 = seqs[23]
                a24, b24, c24 = seqs[24]
                a25, b25, c25 = seqs[25]
                a26, b26, c26 = seqs[26]
                a27, b27, c27 = seqs[27]
                a28, b28, c28 = seqs[28]
                a29, b29, c29 = seqs[29]
                a30, b30, c30 = seqs[30]
                a31, b31, c31 = seqs[31]
                a32, b32, c32 = seqs[32]
                a33, b33, c33 = seqs[33]
                a34, b34, c34 = seqs[34]
                a35, b35, c35 = seqs[35]
                a36, b36, c36 = seqs[36]
                a37, b37, c37 = seqs[37]
                a38, b38, c38 = seqs[38]
                a39, b39, c39 = seqs[39]
                a40, b40, c40 = seqs[40]
                a41, b41, c41 = seqs[41]
                a42, b42, c42 = seqs[42]
                a43, b43, c43 = seqs[43]
                return a9 + x0 + x11 + a43

            raw = [(k, k + 1, k + 2) for k in range(44)]
            raw[9] = TriggerIter((9, 10, 11))
            for _ in range(5):
                big_unpack(raw, 0)
            for _ in range(25):
                big_unpack(raw, 50)

            armed = True
            try:
                res = big_unpack(raw, 0)
                print(res, len(events), events[:15])
            finally:
                try:
                    sys.monitoring.set_local_events(2, big_unpack.__code__, 0)
                    sys.monitoring.free_tool_id(2)
                except Exception:
                    pass
        """)
        out = _check_all_modes(self, src)
        self.assertTrue(out.startswith("263 48 "))

    def test_unpack_generic_monitoring_and_ftrace(self):
        src = textwrap.dedent("""\
            import sys

            mon = sys.monitoring
            TOOL = 2
            E = mon.events
            armed = False
            mon_lines = []
            trace_lines = []

            def on_line(code, lineno):
                if code.co_name == "unpack_mon":
                    mon_lines.append(lineno - code.co_firstlineno)

            def on_trace(frame, event, arg):
                if frame.f_code.co_name == "unpack_ftrace" and event == "line":
                    trace_lines.append(frame.f_lineno - frame.f_code.co_firstlineno)
                return on_trace

            class TrigMonIter:
                def __iter__(self):
                    global armed
                    if armed:
                        armed = False
                        mon.set_events(TOOL, E.LINE)
                    return iter((10, 20))

            class TrigTraceIter:
                def __iter__(self):
                    global armed
                    if armed:
                        armed = False
                        sys.settrace(on_trace)
                        sys._getframe(1).f_trace = on_trace
                    return iter((10, 20))

            def unpack_mon(src):
                u0, u1 = src
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (u0, u1, a, b, c, d)

            def unpack_ftrace(src):
                u0, u1 = src
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (u0, u1, a, b, c, d)

            mon.use_tool_id(TOOL, "t74b_01b")
            mon.register_callback(TOOL, E.LINE, on_line)
            try:
                for i in range(6000):
                    unpack_mon((1, 2) if (i & 1) else [1, 2])
                mon_lines.clear()
                armed = True
                r1 = unpack_mon(TrigMonIter())
                mon.set_events(TOOL, 0)
            finally:
                mon.free_tool_id(TOOL)

            for i in range(6000):
                unpack_ftrace((1, 2) if (i & 1) else [1, 2])
            trace_lines.clear()
            armed = True
            r2 = unpack_ftrace(TrigTraceIter())
            sys.settrace(None)
            print(r1, sorted(set(mon_lines)))
            print(r2, sorted(set(trace_lines)))
        """)
        out = _check_all_modes(self, src)
        self.assertIn("[2, 3, 4, 6, 7, 8]", out)

    def test_numeric_fast_binary_and_unary_monitoring(self):
        src = textwrap.dedent("""\
            import sys

            mon = sys.monitoring
            TOOL = 2
            E = mon.events
            armed = False
            lines = []

            def on_line(code, lineno):
                if code.co_name.startswith("fn_"):
                    lines.append(lineno - code.co_firstlineno)

            def arm():
                global armed
                if armed:
                    armed = False
                    mon.set_events(TOOL, E.LINE)

            class TrigNum:
                def __add__(self, other):
                    arm()
                    return 99
                def __sub__(self, other):
                    arm()
                    return 98
                def __mul__(self, other):
                    arm()
                    return 97
                def __neg__(self):
                    arm()
                    return -99

            def fn_add(x, y):
                r = x + y
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (r, a, b, c, d)

            def fn_sub(x, y):
                r = x - y
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (r, a, b, c, d)

            def fn_mul(x, y):
                r = x * y
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (r, a, b, c, d)

            def fn_neg(x):
                r = -x
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (r, a, b, c, d)

            mon.use_tool_id(TOOL, "t74b_02")
            mon.register_callback(TOOL, E.LINE, on_line)
            try:
                t = TrigNum()
                for name, fn, warm, trig in [
                    ("add", fn_add, [(1, 2), (1.5, 2.5)], (t, 1)),
                    ("sub", fn_sub, [(5, 2), (5.5, 2.5)], (t, 1)),
                    ("mul", fn_mul, [(2, 3), (2.5, 3.0)], (t, 1)),
                    ("neg", fn_neg, [(5,), (5.5,)], (t,)),
                ]:
                    for i in range(6000):
                        fn(*warm[i % len(warm)])
                    lines.clear()
                    armed = True
                    res = fn(*trig)
                    mon.set_events(TOOL, 0)
                    print(name, res, sorted(set(lines)))
            finally:
                mon.free_tool_id(TOOL)
        """)
        out = _check_all_modes(self, src)
        self.assertEqual(out.count("[2, 3, 4, 6, 7, 8]"), 4)

    def test_tryinline_cases_and_direct_void_fallbacks_monitoring(self):
        src = textwrap.dedent("""\
            import sys

            mon = sys.monitoring
            TOOL = 2
            E = mon.events
            armed = False
            lines = []

            def on_line(code, lineno):
                if code.co_name.startswith("fn_"):
                    lines.append(lineno - code.co_firstlineno)

            def arm():
                global armed
                if armed:
                    armed = False
                    mon.set_events(TOOL, E.LINE)

            class TrigSub:
                def __getitem__(self, k):
                    arm()
                    return 7
                def __setitem__(self, k, v):
                    arm()

            class TrigKey:
                def __hash__(self):
                    arm()
                    return 12345
                def __eq__(self, other):
                    return self is other

            class TrigAttr:
                @property
                def x(self):
                    arm()
                    return 42
                @x.setter
                def x(self, v):
                    arm()

            class Box:
                def __init__(self, x):
                    self.x = x

            def fn_buf_get(b, k):
                v = b[k]
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d = 4
                return (v, a, x, c, d)

            def fn_buf_set(b, k, spin=0):
                t = 0
                for _ in range(spin):
                    t += 1
                if spin:
                    return t
                b[k] = 1
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d = 4
                return (a, x, c, d)

            def fn_dict_contains(d, k):
                r = k in d
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d2 = 4
                return (r, a, x, c, d2)

            def fn_dict_set(d, k, spin=0):
                t = 0
                for _ in range(spin):
                    t += 1
                if spin:
                    return t
                d[k] = 1
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d2 = 4
                return (a, x, c, d2)

            def fn_set_add(s, k, spin=0):
                t = 0
                for _ in range(spin):
                    t += 1
                if spin:
                    return t
                s.add(k)
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d2 = 4
                return (a, x, c, d2)

            def fn_attr_get(o):
                v = o.x
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d2 = 4
                return (v, a, x, c, d2)

            def fn_attr_set(o, spin=0):
                t = 0
                for _ in range(spin):
                    t += 1
                if spin:
                    return t
                o.x = 1
                a = 1
                x = 2
                if a is None:
                    x = 0
                c = 3
                d2 = 4
                return (a, x, c, d2)

            mon.use_tool_id(TOOL, "t74b_03")
            mon.register_callback(TOOL, E.LINE, on_line)
            try:
                ba = bytearray(b"abcd")
                d0 = {1: 2}
                box = Box(1)

                def warm_buf_get():
                    for _ in range(6000):
                        fn_buf_get(ba, 0)

                def warm_buf_set():
                    for _ in range(24):
                        fn_buf_set(ba, 0, 0)
                    for _ in range(30):
                        fn_buf_set(ba, 0, 50)

                def warm_dict_contains():
                    for _ in range(6000):
                        fn_dict_contains(d0, 1)

                def warm_dict_set():
                    for _ in range(24):
                        fn_dict_set({"k": 1}, "k", 0)
                    for _ in range(30):
                        fn_dict_set({"k": 1}, "k", 50)

                def warm_set_add():
                    for _ in range(24):
                        fn_set_add({"k"}, "k", 0)
                    for _ in range(30):
                        fn_set_add({"k"}, "k", 50)

                def warm_attr_get():
                    for _ in range(6000):
                        fn_attr_get(box)

                def warm_attr_set():
                    for _ in range(24):
                        fn_attr_set(box, 0)
                    for _ in range(30):
                        fn_attr_set(box, 50)

                for name, fn, warm_fn, trig in [
                    ("buf_get", fn_buf_get, warm_buf_get, (TrigSub(), 0)),
                    ("buf_set", fn_buf_set, warm_buf_set, (TrigSub(), 0, 0)),
                    ("dict_contains", fn_dict_contains, warm_dict_contains, (d0, TrigKey())),
                    ("dict_set", fn_dict_set, warm_dict_set, ({}, TrigKey(), 0)),
                    ("set_add", fn_set_add, warm_set_add, (set(), TrigKey(), 0)),
                    ("attr_get", fn_attr_get, warm_attr_get, (TrigAttr(),)),
                    ("attr_set", fn_attr_set, warm_attr_set, (TrigAttr(), 0)),
                ]:
                    warm_fn()
                    lines.clear()
                    armed = True
                    res = fn(*trig)
                    mon.set_events(TOOL, 0)
                    print(name, res, sorted(set(lines)))
            finally:
                mon.free_tool_id(TOOL)
        """)
        out = _check_all_modes(self, src)
        self.assertIn("buf_get (7, 1, 2, 3, 4) [2, 3, 4, 6, 7, 8]", out)
        self.assertIn("buf_set (1, 2, 3, 4) [7, 8, 9, 11, 12, 13]", out)
        self.assertIn("dict_contains (False, 1, 2, 3, 4) [2, 3, 4, 6, 7, 8]", out)
        self.assertIn("dict_set (1, 2, 3, 4) [7, 8, 9, 11, 12, 13]", out)
        self.assertIn("set_add (1, 2, 3, 4) [7, 8, 9, 11, 12, 13]", out)
        self.assertIn("attr_get (42, 1, 2, 3, 4) [2, 3, 4, 6, 7, 8]", out)
        self.assertIn("attr_set (1, 2, 3, 4) [7, 8, 9, 11, 12, 13]", out)

    def test_inline_binary_reflect_monitoring(self):
        src = textwrap.dedent("""\
            import sys

            mon = sys.monitoring
            TOOL = 2
            E = mon.events
            armed = False
            lines = []

            def on_line(code, lineno):
                if code.co_name == "fn_reflect":
                    lines.append(lineno - code.co_firstlineno)

            class Mode0Lhs:
                def __init__(self, r):
                    self.r = r
                def __add__(self, other):
                    return self.r

            class TrigRAdd:
                def __radd__(self, other):
                    global armed
                    if armed:
                        armed = False
                        mon.set_events(TOOL, E.LINE)
                    return 99

            def fn_reflect(x, y):
                r = x + y
                a = 1
                b = 2
                if a is None:
                    b = 0
                c = 3
                d = 4
                return (r, a, b, c, d)

            mon.use_tool_id(TOOL, "t74b_04")
            mon.register_callback(TOOL, E.LINE, on_line)
            try:
                lhs_warm = Mode0Lhs(5)
                lhs_trig = Mode0Lhs(NotImplemented)
                rhs = TrigRAdd()
                for _ in range(6000):
                    fn_reflect(lhs_warm, rhs)
                lines.clear()
                armed = True
                res = fn_reflect(lhs_trig, rhs)
                mon.set_events(TOOL, 0)
                print(res, sorted(set(lines)))
            finally:
                mon.free_tool_id(TOOL)
        """)
        out = _check_all_modes(self, src)
        self.assertEqual(out, "(99, 1, 2, 3, 4) [2, 3, 4, 6, 7, 8]")

    def test_viter_slot_step_fallback_monitoring(self):
        """Regression test for the latent `lower/viter.c` `obj.SlotStep`
        observer-fence omission caught by Rule V68."""
        src = textwrap.dedent("""\
            import sys

            mon = sys.monitoring
            TOOL = 2
            E = mon.events
            armed = False
            lines = []

            def on_line(code, lineno):
                if code.co_name.startswith("viter_"):
                    lines.append(lineno - code.co_firstlineno)

            def arm():
                global armed
                if armed:
                    armed = False
                    mon.set_events(TOOL, E.LINE)

            class TrigYieldSeq:
                def __iter__(self):
                    arm()
                    yield 10
                    yield 20

            class TrigEndIter:
                def __iter__(self):
                    return self
                def __next__(self):
                    arm()
                    raise StopIteration

            def viter_enum_unpack(xs):
                total = 0
                for i, v in enumerate(xs):
                    a = i + v
                    b = a + 1
                    total += b
                c = total + 10
                d = c + 20
                return d

            def viter_enum_pair(xs):
                total = 0
                for pair in enumerate(xs):
                    a = pair[0] + pair[1]
                    b = a + 1
                    total += b
                c = total + 10
                d = c + 20
                return d

            mon.use_tool_id(TOOL, "t74b_viter")
            mon.register_callback(TOOL, E.LINE, on_line)
            try:
                for fn in (viter_enum_unpack, viter_enum_pair):
                    for _ in range(6000):
                        fn([1, 2, 3])
                    lines.clear()
                    armed = True
                    r_yield = fn(TrigYieldSeq())
                    mon.set_events(TOOL, 0)
                    print(fn.__name__, "yield", r_yield, sorted(set(lines)))

                    lines.clear()
                    armed = True
                    r_end = fn(TrigEndIter())
                    mon.set_events(TOOL, 0)
                    print(fn.__name__, "end", r_end, sorted(set(lines)))
            finally:
                mon.free_tool_id(TOOL)
        """)
        out = _check_all_modes(self, src)
        self.assertIn("viter_enum_unpack yield 63 [2, 3, 4, 5, 6, 7, 8]", out)
        self.assertIn("viter_enum_unpack end 30 [6, 7, 8]", out)
        self.assertIn("viter_enum_pair yield 63 [2, 3, 4, 5, 6, 7, 8]", out)
        self.assertIn("viter_enum_pair end 30 [6, 7, 8]", out)

    def test_v68_viter_call_before_raise_exit_observer_fence(self):
        # Caught by Rule V68 on Lib/pstats.py Stats.sort_stats: a Python call
        # inside a live virtual-iterator loop whose normal exit jumps directly
        # to an unexpanded EXIT_INTERPRET word (e.g. Raise.Throw) must still
        # emit fast_drain_after=1 before viter exit-sealing interposes a
        # materialization block tagged with the target word.
        src = textwrap.dedent("""\
            import sys

            mon = sys.monitoring
            TOOL = 4
            E = mon.events
            events = []
            armed = False

            def on_raise(code, offset, exc):
                if code.co_name == "check_types":
                    events.append(("raise", type(exc).__name__))

            class TriggerErr(TypeError):
                def __init__(self, msg):
                    global armed
                    super().__init__(msg)
                    if armed:
                        armed = False
                        mon.set_events(TOOL, E.RAISE)

            def check_types(seq, err_cls):
                first = type(seq[0])
                for item in seq[1:]:
                    if type(item) is not first:
                        raise err_cls("mixed")
                return len(seq)

            mon.use_tool_id(TOOL, "t74b_viter_raise")
            mon.register_callback(TOOL, E.RAISE, on_raise)
            try:
                for _ in range(6000):
                    check_types(("a", "b", "c"), TypeError)
                events.clear()
                armed = True
                try:
                    check_types(("a", 1), TriggerErr)
                except TriggerErr:
                    pass
                mon.set_events(TOOL, 0)
                print("events", events)
            finally:
                mon.free_tool_id(TOOL)
        """)
        out = _check_all_modes(self, src)
        self.assertIn("events [('raise', 'TriggerErr')]", out)


if __name__ == "__main__":
    unittest.main()
