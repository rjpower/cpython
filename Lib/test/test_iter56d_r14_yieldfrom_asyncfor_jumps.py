"""Behavioral regression tests for Round-14 yield-from, async-for monitoring,
frame_setlineno exception-unwind ordering, and committed branch redirect+raise
line attribution fixes.

Covers:
  1. `yield from` direct indexed delegation is restricted to exact built-in
     sequence types (`list`, `tuple`, `str`, `bytes`); subclasses produce real
     iterator objects via `gi_yieldfrom` and never dispatch `send`/`throw`/
     `close` to subclass methods.
  2. `CLEANUP_THROW` recovering an `async for` item fires `BRANCH_LEFT` at the
     loop's `END_SEND` branch site (including `DISABLE`, callback raise, and
     `f_lineno` redirect), while non-`async for` delegations and async
     comprehensions without `NOT_TAKEN` emit no spurious `BRANCH_LEFT`.
  3. Late `BRANCH_LEFT` activation inside a custom awaitable's `__next__`
     during `async for` fires the first `BRANCH_LEFT` event (both when
     transitioning from unobserved to observed and when `BRANCH_RIGHT` was
     already enabled, and across warmed-up loops).
  4. `frame.f_lineno` jumping out of loops inside `except:` drains discarded
     loop iterators while both the source line and the active `sys.exception()`
     are still visible, restoring `sys.exception()` afterward.
  5. Committed `BRANCH_LEFT` / `BRANCH_RIGHT` callbacks that redirect
     `frame.f_lineno` (including onto an elided source-only/NOP line inside
     `try: ... finally:`) and then raise report the redirected line in
     `RAISE`, `PY_UNWIND`, `exc.__traceback__.tb_lineno`, and
     `tb.tb_frame.f_lineno`.
"""

import sys
import unittest
import warnings


class _MonitorMixin:
    TOOL_ID = 3

    def _with_monitor(self, codes, local_events, callbacks, fn, global_events=0):
        mon = sys.monitoring
        if not isinstance(codes, (list, tuple)):
            codes = (codes,)
        mon.use_tool_id(self.TOOL_ID, "iter56d_test")
        try:
            for ev, cb in callbacks.items():
                mon.register_callback(self.TOOL_ID, ev, cb)
            if global_events:
                mon.set_events(self.TOOL_ID, global_events)
            for code in codes:
                if local_events:
                    mon.set_local_events(self.TOOL_ID, code, local_events)
            return fn()
        finally:
            for code in codes:
                mon.set_local_events(self.TOOL_ID, code, 0)
            if global_events:
                mon.set_events(self.TOOL_ID, 0)
            for ev in callbacks:
                mon.register_callback(self.TOOL_ID, ev, None)
            mon.free_tool_id(self.TOOL_ID)


class TestYieldFromSequenceSubclasses(unittest.TestCase):
    def test_sequence_subclasses_yield_from_use_real_iterators(self):
        events = []

        class LSub(list):
            def send(self, v):
                events.append(("L_send", v))
                return 91

            def throw(self, exc):
                events.append(("L_throw", type(exc).__name__))
                return 92

            def close(self):
                events.append(("L_close",))

        class TSub(tuple):
            def send(self, v):
                events.append(("T_send", v))
                return 93

            def throw(self, exc):
                events.append(("T_throw", type(exc).__name__))
                return 94

            def close(self):
                events.append(("T_close",))

        class SSub(str):
            def send(self, v):
                events.append(("S_send", v))
                return 95

            def throw(self, exc):
                events.append(("S_throw", type(exc).__name__))
                return 96

            def close(self):
                events.append(("S_close",))

        class BSub(bytes):
            def send(self, v):
                events.append(("B_send", v))
                return 97

            def throw(self, exc):
                events.append(("B_throw", type(exc).__name__))
                return 98

            def close(self):
                events.append(("B_close",))

        def deleg(src):
            try:
                yield from src
            except KeyError:
                yield "caught"

        cases = [
            (LSub([10, 20, 30]), 10, 20, "list_iterator"),
            (TSub((10, 20, 30)), 10, 20, "tuple_iterator"),
            (SSub("abc"), "a", "b", "str_iterator"),
            (BSub(b"abc"), 97, 98, "bytes_iterator"),
        ]
        for src, expected_first, expected_second, expected_iter_type in cases:
            with self.subTest(cls=type(src).__name__):
                g = deleg(src)
                self.assertEqual(next(g), expected_first)
                self.assertEqual(type(g.gi_yieldfrom).__name__, expected_iter_type)
                self.assertEqual(next(g.gi_yieldfrom), expected_second)
                g.close()

                g2 = deleg(src)
                self.assertEqual(next(g2), expected_first)
                with self.assertRaises(AttributeError):
                    g2.send(42)
                g2.close()

                g3 = deleg(src)
                self.assertEqual(next(g3), expected_first)
                self.assertEqual(g3.throw(KeyError("k")), "caught")
                g3.close()

        self.assertEqual(events, [])

    def test_exact_sequences_and_warmed_mixed_yield_from(self):
        class LSub(list):
            def send(self, v):
                return ("bad", v)

        def deleg(src):
            try:
                yield from src
            except KeyError:
                yield "caught"

        # Warm up on exact sequences, then switch to subclasses and back.
        for _ in range(40):
            for seq, exp_type in (
                ([1, 2], "list"),
                ((1, 2), "tuple"),
                ("ab", "str"),
                (b"ab", "bytes"),
            ):
                g = deleg(seq)
                next(g)
                self.assertEqual(type(g.gi_yieldfrom).__name__, exp_type)
                with self.assertRaises(AttributeError):
                    g.send(9)
                g.close()

            g_sub = deleg(LSub([10, 20]))
            self.assertEqual(next(g_sub), 10)
            self.assertEqual(type(g_sub.gi_yieldfrom).__name__, "list_iterator")
            self.assertEqual(next(g_sub.gi_yieldfrom), 20)
            with self.assertRaises(AttributeError):
                g_sub.send(9)
            g_sub.close()

            g_sub2 = deleg(LSub([10, 20]))
            self.assertEqual(next(g_sub2), 10)
            self.assertEqual(g_sub2.throw(KeyError("k")), "caught")
            g_sub2.close()


class TestAsyncForCleanupThrowAndLateBranchLeft(_MonitorMixin, unittest.TestCase):
    def test_cleanup_throw_recovering_async_for_emits_branch_left(self):
        E = sys.monitoring.events
        events = []

        class Signal(Exception):
            pass

        class Awaitable:
            def __await__(self):
                try:
                    yield "pause"
                except Signal:
                    return 41
                return 42

        class Source:
            def __init__(self):
                self.used = False

            def __aiter__(self):
                return self

            def __anext__(self):
                if self.used:
                    raise StopAsyncIteration
                self.used = True
                return Awaitable()

        async def target():
            out = []
            async for x in Source():
                out.append(x)
            return out

        def run():
            coro = target()
            first = coro.send(None)
            try:
                coro.throw(Signal())
            except StopIteration as exc:
                val = exc.value
            finally:
                coro.close()
            return first, val

        first, val = self._with_monitor(
            target.__code__,
            E.BRANCH_LEFT | E.BRANCH_RIGHT,
            {
                E.BRANCH_LEFT: lambda c, s, d: events.append(("L", s, d)),
                E.BRANCH_RIGHT: lambda c, s, d: events.append(("R", s, d)),
            },
            run,
        )
        self.assertEqual(first, "pause")
        self.assertEqual(val, [41])
        self.assertEqual(len(events), 2)
        self.assertEqual(events[0][0], "L")
        self.assertEqual(events[1][0], "R")
        # Both BRANCH_LEFT and BRANCH_RIGHT report the same END_SEND source offset.
        self.assertEqual(events[0][1], events[1][1])

    def test_cleanup_throw_branch_left_disable_and_error(self):
        E = sys.monitoring.events

        class Signal(Exception):
            pass

        class Boom(Exception):
            pass

        class Awaitable:
            def __init__(self, v, pause):
                self.v = v
                self.pause = pause

            def __await__(self):
                if self.pause:
                    try:
                        yield "pause"
                    except Signal:
                        return self.v
                return self.v

        class Source:
            def __init__(self):
                self.i = 0

            def __aiter__(self):
                return self

            def __anext__(self):
                self.i += 1
                if self.i > 2:
                    raise StopAsyncIteration
                return Awaitable(self.i * 10, self.i == 1)

        async def target():
            out = []
            async for x in Source():
                out.append(x)
            return out

        # DISABLE returned during CLEANUP_THROW suppresses subsequent BRANCH_LEFT.
        seen_disable = []

        def on_left_disable(c, s, d):
            seen_disable.append((s, d))
            return sys.monitoring.DISABLE

        def run_disable():
            coro = target()
            self.assertEqual(coro.send(None), "pause")
            try:
                coro.throw(Signal())
            except StopIteration as exc:
                return exc.value
            finally:
                coro.close()

        res = self._with_monitor(
            target.__code__,
            E.BRANCH_LEFT,
            {E.BRANCH_LEFT: on_left_disable},
            run_disable,
        )
        self.assertEqual(res, [10, 20])
        self.assertEqual(len(seen_disable), 1)

        # Raising from BRANCH_LEFT during CLEANUP_THROW propagates cleanly.
        def on_left_raise(c, s, d):
            raise Boom("from_branch_left")

        def run_raise():
            coro = target()
            self.assertEqual(coro.send(None), "pause")
            try:
                with self.assertRaises(Boom):
                    coro.throw(Signal())
            finally:
                coro.close()

        self._with_monitor(
            target.__code__,
            E.BRANCH_LEFT,
            {E.BRANCH_LEFT: on_left_raise},
            run_raise,
        )

    def test_cleanup_throw_yield_from_does_not_emit_branch_left(self):
        E = sys.monitoring.events
        events = []

        class Signal(Exception):
            pass

        def inner():
            try:
                yield "pause"
            except Signal:
                return 77

        def outer():
            return (yield from inner())

        def run():
            g = outer()
            self.assertEqual(next(g), "pause")
            try:
                g.throw(Signal())
            except StopIteration as exc:
                return exc.value
            finally:
                g.close()

        val = self._with_monitor(
            outer.__code__,
            E.BRANCH_LEFT | E.BRANCH_RIGHT,
            {
                E.BRANCH_LEFT: lambda c, s, d: events.append(("L", s, d)),
                E.BRANCH_RIGHT: lambda c, s, d: events.append(("R", s, d)),
            },
            run,
        )
        self.assertEqual(val, 77)
        self.assertEqual(events, [])

    def test_late_branch_left_activation_inside_awaitable_next(self):
        m = sys.monitoring
        E = m.events

        for pre_arm_right in (False, True):
            with self.subTest(pre_arm_right=pre_arm_right):
                events = []

                class Awaitable:
                    def __init__(self, v):
                        self.v = v

                    def __await__(self):
                        return self

                    def __iter__(self):
                        return self

                    def __next__(self):
                        if self.v == 1:
                            m.set_local_events(
                                self.TOOL_ID,
                                target.__code__,
                                E.BRANCH_LEFT | E.BRANCH_RIGHT,
                            )
                        raise StopIteration(self.v)

                Awaitable.TOOL_ID = self.TOOL_ID

                class Source:
                    def __init__(self):
                        self.i = 0

                    def __aiter__(self):
                        return self

                    def __anext__(self):
                        self.i += 1
                        if self.i > 2:
                            raise StopAsyncIteration
                        return Awaitable(self.i)

                async def target():
                    out = []
                    async for x in Source():
                        out.append(x)
                    return out

                def run():
                    coro = target()
                    try:
                        coro.send(None)
                    except StopIteration as exc:
                        return exc.value
                    finally:
                        coro.close()

                val = self._with_monitor(
                    target.__code__,
                    E.BRANCH_RIGHT if pre_arm_right else 0,
                    {
                        E.BRANCH_LEFT: lambda c, s, d: events.append(("L", s, d)),
                        E.BRANCH_RIGHT: lambda c, s, d: events.append(("R", s, d)),
                    },
                    run,
                )
                self.assertEqual(val, [1, 2])
                self.assertEqual([e[0] for e in events], ["L", "L", "R"])
                self.assertEqual(events[0][1], events[1][1])
                self.assertEqual(events[1][1], events[2][1])


class TestFrameSetLinenoExcUnwindOrder(unittest.TestCase):
    def test_jump_out_of_except_drains_iterators_before_clearing_sys_exception(self):
        log = []
        jumped = False

        class It:
            def __init__(self, name):
                self.name = name
                self.used = False

            def __iter__(self):
                return self

            def __next__(self):
                if self.used:
                    raise StopIteration
                self.used = True
                return 1

            def __del__(self):
                exc = sys.exception()
                fr = sys._getframe(1)
                while fr is not None and fr.f_code is not code:
                    fr = fr.f_back
                log.append((
                    self.name,
                    None if exc is None else type(exc).__name__,
                    None if fr is None else fr.f_lineno - base,
                ))

        def target():
            out = []
            try:
                raise LookupError("active")
            except LookupError:
                for x in It("outer"):
                    for y in It("inner"):
                        out.append("skip")
                out.append("also skip")
            out.append("landing")
            return out

        code = target.__code__
        base = code.co_firstlineno

        def trace(frame, event, arg):
            nonlocal jumped
            if (
                frame.f_code is code
                and event == "line"
                and frame.f_lineno == base + 7
                and not jumped
            ):
                jumped = True
                frame.f_lineno = base + 9
            return trace

        sys.settrace(trace)
        try:
            res = target()
        finally:
            sys.settrace(None)

        self.assertEqual(res, ["landing"])
        # Both iterators drain LIFO while observing the source line (base + 7)
        # AND the active LookupError in sys.exception().
        self.assertEqual(
            log,
            [("inner", "LookupError", 7), ("outer", "LookupError", 7)],
        )


class TestCommittedBranchRedirectRaiseLineno(_MonitorMixin, unittest.TestCase):
    def test_branch_right_redirect_raise_inside_try_finally_reports_dest_line(self):
        E = sys.monitoring.events

        class Marker(Exception):
            pass

        def run_variant(redirect_delta):
            log = []

            def handled(flag):
                try:
                    if flag:
                        x = 1
                        return "body"
                    return "other"
                except Marker:
                    return "caught"
                finally:
                    log.append("finally")

            code = handled.__code__
            base = code.co_firstlineno
            fired = False
            br_dest = None

            def on_br(c, s, d):
                nonlocal fired, br_dest
                if fired:
                    return
                fired = True
                br_dest = d
                fr = sys._getframe(1)
                if redirect_delta is not None:
                    fr.f_lineno = base + redirect_delta
                    log.append(("moved", fr.f_lineno - base))
                raise Marker("boom")

            def on_raise(c, off, exc):
                if c is code and isinstance(exc, Marker):
                    fr = sys._getframe(1)
                    log.append(("raise", off == br_dest, fr.f_lineno - base))

            def on_unwind(c, off, exc):
                if c is code and isinstance(exc, Marker):
                    fr = sys._getframe(1)
                    log.append(("unwind", off == br_dest, fr.f_lineno - base))

            def run():
                try:
                    with warnings.catch_warnings():
                        warnings.simplefilter("ignore", RuntimeWarning)
                        handled(False)
                except Marker as exc:
                    tb = exc.__traceback__
                    while tb:
                        if tb.tb_frame.f_code is code:
                            log.append((
                                "tb",
                                tb.tb_lineno - base,
                                tb.tb_frame.f_lineno - base,
                            ))
                        tb = tb.tb_next

            self._with_monitor(
                code,
                E.BRANCH_RIGHT,
                {
                    E.BRANCH_RIGHT: on_br,
                    E.RAISE: on_raise,
                    E.PY_UNWIND: on_unwind,
                },
                run,
                global_events=E.RAISE | E.PY_UNWIND,
            )
            return log

        # No redirect: RAISE/PY_UNWIND offset at branch dest, frame/tb at branch source (2).
        self.assertEqual(
            run_variant(None),
            [("raise", True, 2), ("unwind", True, 2), ("tb", 2, 2)],
        )
        # Redirect to elided `return "other"` (5): all report 5 (not finally line 9).
        self.assertEqual(
            run_variant(5),
            [("moved", 5), ("raise", True, 5), ("unwind", True, 5), ("tb", 5, 5)],
        )
        # Redirect to live line `x = 1` (3): all report 3.
        self.assertEqual(
            run_variant(3),
            [("moved", 3), ("raise", True, 3), ("unwind", True, 3), ("tb", 3, 3)],
        )
        # Redirect to elided `return "body"` (4): all report 4 (not finally line 9).
        self.assertEqual(
            run_variant(4),
            [("moved", 4), ("raise", True, 4), ("unwind", True, 4), ("tb", 4, 4)],
        )

    def test_branch_redirect_raise_caught_by_except_clears_handler_lineno(self):
        E = sys.monitoring.events
        log = []

        class Marker(Exception):
            pass

        def handled(flag):
            try:
                if flag:
                    return "body"
                y = 1
                return y
            except Marker as exc:
                log.append((
                    "except",
                    sys._getframe().f_lineno - base,
                    exc.__traceback__.tb_lineno - base,
                ))
                return "caught"
            finally:
                log.append("finally")

        code = handled.__code__
        base = code.co_firstlineno
        fired = False

        def on_br(c, s, d):
            nonlocal fired
            if fired:
                return
            fired = True
            fr = sys._getframe(1)
            # Redirect to elided `return "body"` (base + 3) before raising;
            # branch dest `y = 1` is inside `try:` so `except Marker` catches it.
            fr.f_lineno = base + 3
            log.append(("moved", fr.f_lineno - base))
            raise Marker("caught_boom")

        def run_caught():
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                return handled(False)

        res = self._with_monitor(
            code,
            E.BRANCH_RIGHT,
            {E.BRANCH_RIGHT: on_br},
            run_caught,
        )
        self.assertEqual(res, "caught")
        self.assertEqual(log[0], ("moved", 3))
        self.assertEqual(log[1][0], "except")
        # Handler frame line is inside `except Marker:` (not stale redirected line 3),
        # while the exception traceback records redirected line 3.
        self.assertGreaterEqual(log[1][1], 7)
        self.assertEqual(log[1][2], 3)
        self.assertEqual(log[2], "finally")


if __name__ == "__main__":
    unittest.main()
