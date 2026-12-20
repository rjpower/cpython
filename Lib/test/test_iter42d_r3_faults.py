"""Behavioral regression tests for Iter 42 Track 42D (Round 3 Fault-Hunt fixes).

Covers all 7 Round 3 bug families:
  - R3-P0-1: _PyExc_PrepReraiseStar with orig.__traceback__ is None
  - R3-P0-2: Method-JIT verify[dom_opt] dead no_ext_entry block after folding
  - R3-P0-3: array.array('f') / memoryview('f') float32 overflow & integer bounds
  - R3-P1-1: frame.f_lineno jumps inside/after nested with/for/try/pass blocks
  - R3-P1-2: sys.monitoring CALL DISABLE + C_RETURN/C_RAISE single- vs multi-tool
  - R3-P1-3: sys.monitoring LINE on finally: after return (yield from ...)
  - R3-P1-4: sys.monitoring LINE DISABLE on statements reached via multiple edges
"""

import array
import contextlib
import inspect
import math
import struct
import sys
import traceback
import unittest


class TestExceptStarNoTraceback(unittest.TestCase):
    """R3-P0-1: _PyExc_PrepReraiseStar must tolerate orig.__traceback__ is None."""

    def test_nested_same_frame_except_star_raises_and_leaves_unmatched(self):
        caught_keys = []

        def f():
            try:
                try:
                    raise ExceptionGroup("eg", [ValueError(1), TypeError(2)])
                except* ValueError:
                    raise KeyError(3)
            except* KeyError as eg:
                caught_keys.extend(type(e).__name__ for e in eg.exceptions)

        with self.assertRaises(ExceptionGroup) as cm:
            f()
        self.assertEqual(caught_keys, ["KeyError"])
        eg = cm.exception
        # Inner unmatched subgroup is preserved as a nested ExceptionGroup.
        self.assertEqual([type(e).__name__ for e in eg.exceptions], ["ExceptionGroup"])
        self.assertEqual([type(e).__name__ for e in eg.exceptions[0].exceptions], ["TypeError"])
        # Formatting the resulting exception must also succeed cleanly.
        formatted = "".join(traceback.format_exception(eg))
        self.assertIn("TypeError: 2", formatted)

    def test_nested_same_frame_except_star_all_caught(self):
        seen = []

        def f():
            try:
                try:
                    raise ExceptionGroup("eg", [ValueError(1), TypeError(2)])
                except* ValueError:
                    raise KeyError(3)
            except* KeyError as eg:
                seen.append(("K", [e.args for e in eg.exceptions]))
            except* TypeError as eg:
                seen.append(("T", [e.args for e in eg.exceptions[0].exceptions]))

        f()
        self.assertEqual(seen, [("K", [(3,)]), ("T", [(2,)])])

    def test_triple_nested_except_star(self):
        seen_keys = []

        def f():
            try:
                try:
                    try:
                        raise ExceptionGroup("g", [ValueError(1), TypeError(2), RuntimeError(3)])
                    except* ValueError:
                        raise KeyError(4)
                except* TypeError:
                    raise LookupError(5)
            except* KeyError as eg:
                seen_keys.append(len(eg.exceptions))

        with self.assertRaises(ExceptionGroup) as cm:
            f()
        self.assertEqual(seen_keys, [1])
        leaves = []

        def collect(exc):
            if isinstance(exc, BaseExceptionGroup):
                for sub in exc.exceptions:
                    collect(sub)
            else:
                leaves.append((type(exc).__name__, exc.args))

        collect(cm.exception)
        self.assertIn(("RuntimeError", (3,)), leaves)
        self.assertIn(("LookupError", (5,)), leaves)

    def test_bare_reraise_after_clearing_traceback_caught_by_except_star(self):
        caught = []

        def f():
            try:
                try:
                    raise ValueError("no-tb")
                except ValueError as e:
                    e.__traceback__ = None
                    raise
            except* ValueError as eg:
                caught.append((len(eg.exceptions), eg.exceptions[0].args))

        f()
        self.assertEqual(caught, [(1, ("no-tb",))])


class TestMethodJitDeadBlockVerify(unittest.TestCase):
    """R3-P0-2: verify[dom_opt] must not verify unreachable no_ext_entry blocks."""

    def test_folded_walrus_dead_else_closure(self):
        def _v(fn):
            return fn()

        def f(x, i):
            y = 1
            if (t := _v(lambda: isinstance(x, int))) is not None:
                a = x + y
            else:
                a = 0
            return a + i

        total = 0
        for i in range(200):
            total += f(i, 1)
        self.assertEqual(total, sum(i + 2 for i in range(200)))

    def test_nested_dead_else_with_captures_and_try(self):
        def _id(fn):
            return fn()

        def g(x, n):
            acc = 0
            for k in range(n):
                if (flag := _id(lambda: isinstance(x, int))) is not None:
                    acc += x + k + int(flag)
                else:
                    try:
                        acc -= x
                    except Exception:
                        acc = -1
            return acc

        for _ in range(100):
            self.assertEqual(g(3, 5), sum(3 + k + 1 for k in range(5)))


class TestArrayFloatOverflowAndTypecodes(unittest.TestCase):
    """R3-P0-3: float32 overflow must raise OverflowError; all typecodes exact."""

    def test_array_f_overflow_and_specials_in_hot_loop(self):
        a = array.array("f", [1.5, 2.5, 3.5, 4.5])
        flt_max = struct.unpack("f", struct.pack("f", 3.4028234663852886e+38))[0]
        # Smallest IEEE-754 double that rounds to +inf in float32
        just_over = 3.4028235677973366e+38

        def store(arr, idx, val):
            arr[idx] = val

        # Warm up on valid values so JIT / trace compiles the store site
        for i in range(200):
            store(a, i & 3, float(i))

        # Finite values exceeding FLT_MAX must raise OverflowError and not mutate
        for bad in (1e39, -1e39, just_over, -just_over, 1e308, -1e308):
            a[0] = 7.25
            for _ in range(50):
                with self.assertRaises(OverflowError):
                    store(a, 0, bad)
                self.assertEqual(a[0], 7.25)

        # FLT_MAX, -FLT_MAX, +/-inf, nan, -0.0, 0.0, int must all succeed
        for _ in range(50):
            store(a, 0, flt_max)
            self.assertEqual(a[0], flt_max)
            store(a, 0, -flt_max)
            self.assertEqual(a[0], -flt_max)
            store(a, 1, float("inf"))
            self.assertTrue(math.isinf(a[1]) and a[1] > 0)
            store(a, 1, float("-inf"))
            self.assertTrue(math.isinf(a[1]) and a[1] < 0)
            store(a, 2, float("nan"))
            self.assertTrue(math.isnan(a[2]))
            store(a, 3, -0.0)
            self.assertEqual(math.copysign(1.0, a[3]), -1.0)
            store(a, 3, 42)
            self.assertEqual(a[3], 42.0)

    def test_memoryview_f_1d_and_2d_overflow(self):
        buf = array.array("f", [0.0] * 4)
        mv1 = memoryview(buf)
        mv2 = mv1.cast("B").cast("f", shape=(2, 2))

        def store1(m, i, v):
            m[i] = v

        def store2(m, r, c, v):
            m[r, c] = v

        for i in range(200):
            store1(mv1, i & 3, float(i))
            store2(mv2, i & 1, (i >> 1) & 1, float(i))

        mv1[0] = 3.0
        for _ in range(50):
            with self.assertRaises(ValueError):
                store1(mv1, 0, 1e39)
            self.assertEqual(mv1[0], 3.0)
            with self.assertRaises(ValueError):
                store2(mv2, 0, 0, -1e39)
            self.assertEqual(mv2[0, 0], 3.0)

        store1(mv1, 1, float("inf"))
        self.assertTrue(math.isinf(mv1[1]) and mv1[1] > 0)
        store2(mv2, 1, 1, float("-inf"))
        self.assertTrue(math.isinf(mv2[1, 1]) and mv2[1, 1] < 0)
        store2(mv2, 1, 0, float("nan"))
        self.assertTrue(math.isnan(mv2[1, 0]))

    def test_array_d_and_all_integer_typecode_bounds_in_hot_loop(self):
        ad = array.array("d", [0.0, 0.0])

        def set_item(arr, i, v):
            arr[i] = v

        for i in range(200):
            set_item(ad, i & 1, float(i))
        set_item(ad, 0, float("inf"))
        set_item(ad, 1, float("nan"))
        self.assertTrue(math.isinf(ad[0]) and math.isnan(ad[1]))

        signed_types = ["b", "h", "i", "l", "q"]
        unsigned_types = ["B", "H", "I", "L", "Q"]

        for tc in signed_types + unsigned_types:
            arr = array.array(tc, [0, 0, 0, 0])
            bits = arr.itemsize * 8
            if tc in signed_types:
                lo = -(1 << (bits - 1))
                hi = (1 << (bits - 1)) - 1
            else:
                lo = 0
                hi = (1 << bits) - 1

            def store_tc(a, i, v):
                a[i] = v

            # Warm up
            for i in range(200):
                store_tc(arr, i & 3, i & 127)

            # Boundary values must succeed
            store_tc(arr, 0, lo)
            store_tc(arr, 1, hi)
            self.assertEqual(arr[0], lo, f"typecode={tc}")
            self.assertEqual(arr[1], hi, f"typecode={tc}")

            # Out-of-range values must raise OverflowError without mutating
            for _ in range(20):
                with self.assertRaises(OverflowError, msg=f"typecode={tc} lo-1"):
                    store_tc(arr, 0, lo - 1)
                self.assertEqual(arr[0], lo, f"typecode={tc}")
                with self.assertRaises(OverflowError, msg=f"typecode={tc} hi+1"):
                    store_tc(arr, 1, hi + 1)
                self.assertEqual(arr[1], hi, f"typecode={tc}")


class TestFrameLinenoJumps(unittest.TestCase):
    """R3-P1-1: Valid f_lineno jumps succeed; invalid jumps into blocks still fail."""

    def _run_with_jump(self, fn, from_offset, to_offset):
        first = fn.__code__.co_firstlineno
        jumped = False
        errors = []

        def trace(frame, event, arg):
            nonlocal jumped
            if event == "line" and not jumped and frame.f_lineno == first + from_offset:
                jumped = True
                try:
                    frame.f_lineno = first + to_offset
                except Exception as exc:
                    errors.append(exc)
            return trace

        old = sys.gettrace()
        sys.settrace(trace)
        try:
            res = fn()
        finally:
            sys.settrace(old)
        return res, jumped, errors

    def test_jump_after_nested_with_for_with(self):
        def target():
            out = []
            with contextlib.nullcontext():
                for i in range(2):
                    with contextlib.nullcontext():
                        out.append(i)
            out.append("a")       # +6
            out.append("skip")    # +7
            out.append("b")       # +8
            return out

        res, jumped, errors = self._run_with_jump(target, 7, 8)
        self.assertTrue(jumped)
        self.assertEqual(errors, [])
        self.assertEqual(res, [0, 1, "a", "b"])

    def test_jump_inside_with_with_complex_temp_owners(self):
        class Box:
            def __init__(self):
                self.d = {0: 10}
                self.i = [0]

        def target():
            b = Box()
            out = []
            with contextlib.nullcontext():
                b.d[b.i[0]] += 1
                out.append(b.d[0])
                out.append("skipped")
                out.append("after")
            return out

        lines, start = inspect.getsourcelines(target)
        off_skip = next(i for i, s in enumerate(lines) if '"skipped"' in s)
        off_after = next(i for i, s in enumerate(lines) if '"after"' in s)
        res, jumped, errors = self._run_with_jump(target, off_skip, off_after)
        self.assertTrue(jumped)
        self.assertEqual(errors, [])
        self.assertEqual(res, [11, "after"])

    def test_jump_onto_and_from_pass_inside_for(self):
        def target():
            out = []
            for x in (1, 2):
                out.append(("start", x))
                pass
                out.append(("end", x))
            return out

        lines, _ = inspect.getsourcelines(target)
        off_start = next(i for i, s in enumerate(lines) if '"start"' in s)
        off_pass = next(i for i, s in enumerate(lines) if s.strip() == "pass")
        off_end = next(i for i, s in enumerate(lines) if '"end"' in s)

        # Jump from start to pass
        res, jumped, errors = self._run_with_jump(target, off_start, off_pass)
        self.assertTrue(jumped)
        self.assertEqual(errors, [])
        self.assertEqual(res, [("end", 1), ("start", 2), ("end", 2)])

        # Jump from pass to end
        res2, jumped2, errors2 = self._run_with_jump(target, off_pass, off_end)
        self.assertTrue(jumped2)
        self.assertEqual(errors2, [])
        self.assertEqual(res2, [("start", 1), ("end", 1), ("start", 2), ("end", 2)])

    def test_jump_inside_nested_for_within_with(self):
        def target():
            out = []
            with contextlib.nullcontext():
                for x in (1, 2):
                    out.append(("a", x))
                    out.append(("skip", x))
                    out.append(("b", x))
                out.append("after_for")
            return out

        lines, _ = inspect.getsourcelines(target)
        off_skip = next(i for i, s in enumerate(lines) if '"skip"' in s)
        off_b = next(i for i, s in enumerate(lines) if '"b"' in s)
        res, jumped, errors = self._run_with_jump(target, off_skip, off_b)
        self.assertTrue(jumped)
        self.assertEqual(errors, [])
        self.assertEqual(res, [("a", 1), ("b", 1), ("a", 2), ("skip", 2), ("b", 2), "after_for"])

    def test_invalid_jumps_into_blocks_still_rejected(self):
        def into_for():
            x = 1
            for i in (10, 20):
                x += i
            return x

        lines, _ = inspect.getsourcelines(into_for)
        off_x = next(i for i, s in enumerate(lines) if "x = 1" in s)
        off_body = next(i for i, s in enumerate(lines) if "x += i" in s)
        res, jumped, errors = self._run_with_jump(into_for, off_x, off_body)
        self.assertTrue(jumped)
        self.assertEqual(len(errors), 1)
        self.assertIsInstance(errors[0], ValueError)
        self.assertEqual(res, 31)

        def into_with():
            x = 1
            with contextlib.nullcontext():
                x += 5
            return x

        lines, _ = inspect.getsourcelines(into_with)
        off_x = next(i for i, s in enumerate(lines) if "x = 1" in s)
        off_body = next(i for i, s in enumerate(lines) if "x += 5" in s)
        res, jumped, errors = self._run_with_jump(into_with, off_x, off_body)
        self.assertTrue(jumped)
        self.assertEqual(len(errors), 1)
        self.assertIsInstance(errors[0], ValueError)
        self.assertEqual(res, 6)

        def into_except():
            x = 1
            try:
                x += 2
            except ValueError:
                x += 10
            return x

        lines, _ = inspect.getsourcelines(into_except)
        off_x = next(i for i, s in enumerate(lines) if "x = 1" in s)
        off_exc = next(i for i, s in enumerate(lines) if "x += 10" in s)
        res, jumped, errors = self._run_with_jump(into_except, off_x, off_exc)
        self.assertTrue(jumped)
        self.assertEqual(len(errors), 1)
        self.assertIsInstance(errors[0], ValueError)
        self.assertEqual(res, 3)


class TestMonitoringCallDisableMultitool(unittest.TestCase):
    """R3-P1-2: CALL DISABLE + C_RETURN/C_RAISE parity across single & multi tools."""

    def _make_fresh_target(self, raise_in_c):
        ns = {}
        if raise_in_c:
            src = (
                "def f(n):\n"
                "    total = 0\n"
                "    for _ in range(n):\n"
                "        try:\n"
                "            int('bad')\n"
                "        except ValueError:\n"
                "            total += 1\n"
                "    return total\n"
            )
        else:
            src = (
                "def f(n):\n"
                "    total = 0\n"
                "    for _ in range(n):\n"
                "        total += len((1, 2))\n"
                "    return total\n"
            )
        exec(src, ns)
        return ns["f"]

    def _run_case(self, t1_events, t2_events, raise_in_c=False):
        mon = sys.monitoring
        E = mon.events
        T1, T2 = 1, 2
        log = []
        f = self._make_fresh_target(raise_in_c)

        mon.use_tool_id(T1, "t1")
        if t2_events:
            mon.use_tool_id(T2, "t2")
        try:
            def t1_call(code, off, callable_obj, arg0):
                log.append(("T1", "CALL"))
                return mon.DISABLE

            def t1_cret(code, off, callable_obj, arg0):
                log.append(("T1", "C_RETURN"))

            def t1_craise(code, off, callable_obj, arg0):
                log.append(("T1", "C_RAISE"))

            mon.register_callback(T1, E.CALL, t1_call)
            mon.register_callback(T1, E.C_RETURN, t1_cret)
            mon.register_callback(T1, E.C_RAISE, t1_craise)
            if t1_events & E.LINE:
                mon.register_callback(T1, E.LINE, lambda c, l: None)
            mon.set_local_events(T1, f.__code__, t1_events)

            if t2_events:
                if t2_events & E.CALL:
                    mon.register_callback(T2, E.CALL, lambda c, o, fn, a: log.append(("T2", "CALL")))
                if t2_events & E.LINE:
                    mon.register_callback(T2, E.LINE, lambda c, l: None)
                mon.set_local_events(T2, f.__code__, t2_events)

            self.assertEqual(f(2), 2 if raise_in_c else 4)
            return log
        finally:
            mon.set_local_events(T1, f.__code__, 0)
            mon.free_tool_id(T1)
            if t2_events:
                mon.set_local_events(T2, f.__code__, 0)
                mon.free_tool_id(T2)

    def test_single_tool_preserves_inflight_creturn_and_craise(self):
        E = sys.monitoring.events
        log = self._run_case(E.CALL | E.C_RETURN | E.C_RAISE, 0, raise_in_c=False)
        # First loop executes range(2) (CALL+C_RETURN) then len((1, 2)) (CALL+C_RETURN);
        # second iteration has both sites disabled.
        self.assertEqual(log, [
            ("T1", "CALL"), ("T1", "C_RETURN"),
            ("T1", "CALL"), ("T1", "C_RETURN"),
        ])

        log_exc = self._run_case(E.CALL | E.C_RETURN | E.C_RAISE, 0, raise_in_c=True)
        self.assertEqual(log_exc, [
            ("T1", "CALL"), ("T1", "C_RETURN"),
            ("T1", "CALL"), ("T1", "C_RAISE"),
        ])

    def test_disjoint_second_tool_preserves_inflight_creturn(self):
        E = sys.monitoring.events
        log = self._run_case(E.CALL | E.C_RETURN | E.C_RAISE, E.LINE, raise_in_c=False)
        self.assertEqual(log, [
            ("T1", "CALL"), ("T1", "C_RETURN"),
            ("T1", "CALL"), ("T1", "C_RETURN"),
        ])

    def test_overlapping_line_tool_suppresses_inflight_creturn(self):
        E = sys.monitoring.events
        log = self._run_case(E.CALL | E.C_RETURN | E.C_RAISE | E.LINE, E.LINE, raise_in_c=False)
        self.assertEqual(log, [("T1", "CALL"), ("T1", "CALL")])

    def test_overlapping_call_tool_suppresses_inflight_creturn(self):
        E = sys.monitoring.events
        log = self._run_case(E.CALL | E.C_RETURN | E.C_RAISE, E.CALL, raise_in_c=False)
        # No extra T1 C_RETURN; T2 fires on range + both len calls; T1 fires once per site.
        self.assertNotIn(("T1", "C_RETURN"), log)
        self.assertEqual(log.count(("T1", "CALL")), 2)
        self.assertEqual(log.count(("T2", "CALL")), 3)

    def test_restart_events_rearms_after_multitool_disable(self):
        mon = sys.monitoring
        E = mon.events
        T1, T2 = 1, 2
        t1_calls = 0

        def f():
            return len((1, 2, 3))

        mon.use_tool_id(T1, "t1")
        mon.use_tool_id(T2, "t2")
        try:
            def on_t1(code, off, fn, arg0):
                nonlocal t1_calls
                t1_calls += 1
                return mon.DISABLE

            mon.register_callback(T1, E.CALL, on_t1)
            mon.register_callback(T2, E.CALL, lambda c, o, fn, a: None)
            mon.set_local_events(T1, f.__code__, E.CALL | E.C_RETURN | E.C_RAISE)
            mon.set_local_events(T2, f.__code__, E.CALL)

            self.assertEqual(f(), 3)
            self.assertEqual(f(), 3)
            self.assertEqual(t1_calls, 1)

            mon.restart_events()
            self.assertEqual(f(), 3)
            self.assertEqual(t1_calls, 2)
        finally:
            mon.set_local_events(T1, f.__code__, 0)
            mon.set_local_events(T2, f.__code__, 0)
            mon.free_tool_id(T1)
            mon.free_tool_id(T2)


class TestMonitoringLineYieldFromFinally(unittest.TestCase):
    """R3-P1-3: LINE event must fire on finally: after return (yield from ...)."""

    def _run_yield_from_case(self, warmup_leaf=False, disable_on_line=False):
        mon = sys.monitoring
        E = mon.events
        T = 1
        seen_lines = []
        finally_ran = []

        def leaf(x):
            yield x
            return x + 1

        def relay(x):
            try:
                return (yield from leaf(x))
            finally:
                finally_ran.append(x)

        if warmup_leaf:
            for i in range(300):
                g = leaf(i)
                self.assertEqual(next(g), i)
                with self.assertRaises(StopIteration) as cm:
                    next(g)
                self.assertEqual(cm.exception.value, i + 1)

        base = relay.__code__.co_firstlineno
        lines, _ = inspect.getsourcelines(relay)
        finally_body_rel = next(i for i, s in enumerate(lines) if "finally_ran.append" in s)

        mon.use_tool_id(T, "t_yf")
        try:
            def on_line(code, lineno):
                seen_lines.append(lineno - base)
                if disable_on_line:
                    return mon.DISABLE

            mon.register_callback(T, E.LINE, on_line)
            mon.set_local_events(T, relay.__code__, E.LINE)

            g = relay(5)
            self.assertEqual(next(g), 5)
            with self.assertRaises(StopIteration) as cm:
                next(g)
            self.assertEqual(cm.exception.value, 6)
            self.assertEqual(finally_ran, [5])
            self.assertIn(finally_body_rel, seen_lines)
        finally:
            mon.set_local_events(T, relay.__code__, 0)
            mon.free_tool_id(T)

    def test_line_on_finally_after_yield_from_cold(self):
        self._run_yield_from_case(warmup_leaf=False, disable_on_line=False)
        self._run_yield_from_case(warmup_leaf=False, disable_on_line=True)

    def test_line_on_finally_after_yield_from_warmed_leaf(self):
        self._run_yield_from_case(warmup_leaf=True, disable_on_line=False)
        self._run_yield_from_case(warmup_leaf=True, disable_on_line=True)

    def test_nested_yield_from_with_finally(self):
        mon = sys.monitoring
        E = mon.events
        T = 1
        seen = []
        cleaned = []

        def leaf(x):
            yield x
            yield x + 1
            return x + 2

        def mid(x):
            try:
                return (yield from leaf(x))
            finally:
                cleaned.append(("mid", x))

        def outer(x):
            return (yield from mid(x))

        base = mid.__code__.co_firstlineno
        lines, _ = inspect.getsourcelines(mid)
        finally_rel = next(i for i, s in enumerate(lines) if "cleaned.append" in s)

        mon.use_tool_id(T, "t_yf3")
        try:
            mon.register_callback(T, E.LINE, lambda c, l: seen.append(l - base))
            mon.set_local_events(T, mid.__code__, E.LINE)

            g = outer(10)
            self.assertEqual(next(g), 10)
            self.assertEqual(next(g), 11)
            with self.assertRaises(StopIteration) as cm:
                next(g)
            self.assertEqual(cm.exception.value, 12)
            self.assertEqual(cleaned, [("mid", 10)])
            self.assertIn(finally_rel, seen)
        finally:
            mon.set_local_events(T, mid.__code__, 0)
            mon.free_tool_id(T)


class TestMonitoringLineDisableMultiEdge(unittest.TestCase):
    """R3-P1-4: LINE returning DISABLE must disable across all incoming CFG edges."""

    def test_disable_try_statement_reached_via_multiple_edges(self):
        mon = sys.monitoring
        E = mon.events
        T = 1
        counts = {}

        def work(n):
            acc = 0
            for i in range(n):
                if i & 3 == 0 and i > 20:
                    continue
                try:
                    acc += i
                except ValueError:
                    acc -= 1
            return acc

        mon.use_tool_id(T, "t_multi_try")
        try:
            def on_line(code, lineno):
                counts[lineno] = counts.get(lineno, 0) + 1
                return mon.DISABLE

            mon.register_callback(T, E.LINE, on_line)
            mon.set_local_events(T, work.__code__, E.LINE)

            res = work(40)
            self.assertEqual(res, sum(i for i in range(40) if not (i & 3 == 0 and i > 20)))
            lines, base = inspect.getsourcelines(work)
            try_line = base + next(i for i, s in enumerate(lines) if s.strip() == "try:")
            acc_line = base + next(i for i, s in enumerate(lines) if "acc += i" in s)
            self.assertEqual(counts.get(try_line), 1, f"try: line fired {counts.get(try_line)} times")
            self.assertEqual(counts.get(acc_line), 1, f"acc += i line fired {counts.get(acc_line)} times")

            # restart_events() must re-arm every line cleanly once
            mon.restart_events()
            counts.clear()
            self.assertEqual(work(40), res)
            self.assertEqual(counts.get(try_line), 1, f"after restart, try: fired {counts.get(try_line)} times")
            self.assertEqual(counts.get(acc_line), 1, f"after restart, acc += i fired {counts.get(acc_line)} times")
        finally:
            mon.set_local_events(T, work.__code__, 0)
            mon.free_tool_id(T)

    def test_disable_pass_statement_reached_via_three_edges(self):
        mon = sys.monitoring
        E = mon.events
        T = 1
        counts = {}

        def work(n):
            acc = 0
            for i in range(n):
                if (i & 1 == 0) and (i % 3 == 0) and (i > 10):
                    continue
                pass
                acc += i
            return acc

        mon.use_tool_id(T, "t_multi_pass")
        try:
            def on_line(code, lineno):
                counts[lineno] = counts.get(lineno, 0) + 1
                return mon.DISABLE

            mon.register_callback(T, E.LINE, on_line)
            mon.set_local_events(T, work.__code__, E.LINE)

            work(30)
            lines, base = inspect.getsourcelines(work)
            pass_line = base + next(i for i, s in enumerate(lines) if s.strip() == "pass")
            acc_line = base + next(i for i, s in enumerate(lines) if "acc += i" in s)
            self.assertEqual(counts.get(pass_line), 1, f"pass line fired {counts.get(pass_line)} times")
            self.assertEqual(counts.get(acc_line), 1, f"acc += i line fired {counts.get(acc_line)} times")
        finally:
            mon.set_local_events(T, work.__code__, 0)
            mon.free_tool_id(T)


if __name__ == "__main__":
    unittest.main()
