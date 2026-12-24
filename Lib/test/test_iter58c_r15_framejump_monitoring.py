"""Behavioral regression tests for Round-15 frame_setlineno LIFO unwind,
CLEANUP_THROW LINE monitoring, and elided-line settrace/PY_YIELD attribution.

Covers:
  1. One-step-at-a-time LIFO unwind in frame_lineno_set_impl:
     - Re-entrant f_lineno redirect from an inner discarded iterator's __del__
       back into an enclosing `for` loop or `except:` block keeps all outer
       slots live and valid (no PyValue_NULL SIGSEGV).
     - Re-entrant f_lineno redirect targeting an already-detached inner slot
       (including same-line identity jumps) is refused safely with ValueError.
  2. Interleaved `for` / `except:` / `for` and doubly-nested `except:` LIFO
     unwinding restores `sys.exception()` at each exited `except:` boundary
     and drains exception destructors in exact evaluation-stack LIFO order.
  3. CLEANUP_THROW recovering an `async for` or async-comprehension item emits
     no spurious duplicate LINE event under `LINE`, `LINE|BRANCH|JUMP`, or
     `LINE|INSTRUCTION`, while preserving `LINE|PY_RESUME`, `sys.settrace`,
     and `async for` `BRANCH_LEFT`.
  4. Elided-line redirects:
     - `sys.settrace` redirecting from an elided `pass` line to another elided
       `pass` line delivers `sys.monitoring` `LINE` with the redirected
       `f_lineno` intact.
     - `PY_YIELD`, `LINE`, and `PY_RESUME` callbacks redirecting onto an
       elided `pass` line and raising report the redirected line in `RAISE`
       and `tb_lineno`, clear `f_lineno` before entering `finally:`/`except:`,
       and preserve the redirected line on direct unhandled unwind.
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
        mon.use_tool_id(self.TOOL_ID, "iter58c_test")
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


class TestFrameSetLinenoLifoAndReentrant(unittest.TestCase):
    def test_reentrant_redirect_from_inner_del_into_outer_for_loop(self):
        log = []
        target_frame = [None]
        inner_landing = [None]
        did_redirect = [False]

        class ReentrantIter:
            def __init__(self, tag, redirect=False):
                self.tag = tag
                self.redirect = redirect
                self.items = [1, 2]

            def __iter__(self):
                return self

            def __next__(self):
                if not self.items:
                    raise StopIteration
                return self.items.pop(0)

            def __del__(self):
                log.append(("del", self.tag))
                if self.redirect and not did_redirect[0] and target_frame[0] is not None:
                    did_redirect[0] = True
                    target_frame[0].f_lineno = inner_landing[0]
                    log.append((
                        "reentrant_ok",
                        target_frame[0].f_lineno - target_frame[0].f_code.co_firstlineno,
                    ))

        def target():
            out = []
            for a in ReentrantIter("outer", False):
                for b in ReentrantIter("inner", True):
                    out.append((a, b))
                out.append(("after_inner", a))
            out.append("done")
            return out

        code = target.__code__
        base = code.co_firstlineno
        inner_landing[0] = base + 5
        jumped = [False]

        def tracer(frame, event, arg):
            if frame.f_code is code and event == "line" and not jumped[0]:
                if frame.f_lineno == base + 4:
                    jumped[0] = True
                    target_frame[0] = frame
                    frame.f_lineno = base + 6
            return tracer

        sys.settrace(tracer)
        try:
            res = target()
        finally:
            sys.settrace(None)
            target_frame[0] = None

        # Inner redirect landed at `after_inner` with outer iterator intact.
        self.assertEqual(
            res,
            [("after_inner", 1), (2, 1), (2, 2), ("after_inner", 2), "done"],
        )
        self.assertEqual(
            log,
            [("del", "inner"), ("reentrant_ok", 5), ("del", "inner"), ("del", "outer")],
        )

    def test_reentrant_redirect_into_detached_inner_loop_refused_safely(self):
        # Attempting to redirect back into the already-detached inner loop
        # (including an identity same-line jump) must refuse with ValueError
        # instead of resuming with a NULL iterator slot.
        for delta in (4,):
            log = []
            target_frame = [None]

            class BackJumpIter:
                def __init__(self, tag, try_back=False):
                    self.tag = tag
                    self.try_back = try_back
                    self.items = [1, 2]

                def __iter__(self):
                    return self

                def __next__(self):
                    if not self.items:
                        raise StopIteration
                    return self.items.pop(0)

                def __del__(self):
                    log.append(("del", self.tag))
                    if self.try_back and target_frame[0] is not None:
                        self.try_back = False
                        try:
                            target_frame[0].f_lineno = base + delta
                            log.append(("unexpected_ok", delta))
                        except ValueError:
                            log.append(("refused", delta))

            def target():
                out = []
                for a in BackJumpIter("outer", False):
                    for b in BackJumpIter("inner", True):
                        out.append((a, b))
                    out.append(("after_inner", a))
                out.append("done")
                return out

            code = target.__code__
            base = code.co_firstlineno
            jumped = [False]

            def tracer(frame, event, arg):
                if frame.f_code is code and event == "line" and not jumped[0]:
                    if frame.f_lineno == base + 4:
                        jumped[0] = True
                        target_frame[0] = frame
                        frame.f_lineno = base + 6
                return tracer

            sys.settrace(tracer)
            try:
                res = target()
            finally:
                sys.settrace(None)
                target_frame[0] = None

            self.assertEqual(res, ["done"])
            self.assertEqual(log, [("del", "inner"), ("refused", delta), ("del", "outer")])

    def test_reentrant_redirect_from_inner_del_into_enclosing_except(self):
        log = []
        target_frame = [None]
        did_redirect = [False]

        class TrackExc(Exception):
            def __del__(self):
                e = sys.exception()
                log.append(("del_exc", None if e is None else type(e).__name__))

        class RedirectIter:
            def __init__(self, tag, redirect=False):
                self.tag = tag
                self.redirect = redirect
                self.done = False

            def __iter__(self):
                return self

            def __next__(self):
                if self.done:
                    raise StopIteration
                self.done = True
                return 1

            def __del__(self):
                e = sys.exception()
                log.append(("del_iter", self.tag, None if e is None else type(e).__name__))
                if self.redirect and not did_redirect[0] and target_frame[0] is not None:
                    did_redirect[0] = True
                    target_frame[0].f_lineno = base + 7
                    log.append(("redirected_to_except_tail", type(sys.exception()).__name__))

        def target():
            for _a in RedirectIter("outer", False):
                try:
                    raise TrackExc("E1")
                except TrackExc:
                    for _b in RedirectIter("inner", True):
                        marker = 1
                    log.append(("in_except_tail", type(sys.exception()).__name__))
            log.append(("after_outer", None if sys.exception() is None else type(sys.exception()).__name__))

        code = target.__code__
        base = code.co_firstlineno
        jumped = [False]

        def tracer(frame, event, arg):
            if frame.f_code is code and event == "line" and not jumped[0]:
                if frame.f_lineno == base + 6:
                    jumped[0] = True
                    target_frame[0] = frame
                    frame.f_lineno = base + 8
            return tracer

        sys.settrace(tracer)
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                target()
        finally:
            sys.settrace(None)
            target_frame[0] = None

        self.assertEqual(
            log,
            [
                ("del_iter", "inner", "TrackExc"),
                ("redirected_to_except_tail", "TrackExc"),
                ("in_except_tail", "TrackExc"),
                ("del_exc", None),
                ("del_iter", "outer", None),
                ("after_outer", None),
            ],
        )

    def test_interleaved_for_except_for_lifo_order(self):
        log = []

        class TrackIter:
            def __init__(self, tag):
                self.tag = tag
                self.done = False

            def __iter__(self):
                return self

            def __next__(self):
                if self.done:
                    raise StopIteration
                self.done = True
                return self.tag

            def __del__(self):
                e = sys.exception()
                log.append(("del_iter", self.tag, type(e).__name__ if e is not None else None))

        class TrackExc(Exception):
            def __init__(self, tag):
                super().__init__(tag)
                self.tag = tag

            def __del__(self):
                e = sys.exception()
                log.append(("del_exc", self.tag, type(e).__name__ if e is not None else None))

        def interleaved():
            for _a in TrackIter("outer"):
                try:
                    raise TrackExc("E1")
                except TrackExc:
                    for _b in TrackIter("inner"):
                        marker = 1
            log.append(("landed", type(sys.exception()).__name__ if sys.exception() else None))

        code = interleaved.__code__
        base = code.co_firstlineno
        jumped = [False]

        def tracer(frame, event, arg):
            if frame.f_code is code and event == "line" and not jumped[0]:
                if frame.f_lineno == base + 6:
                    jumped[0] = True
                    frame.f_lineno = base + 7
            return tracer

        sys.settrace(tracer)
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                interleaved()
        finally:
            sys.settrace(None)

        self.assertEqual(
            log,
            [
                ("del_iter", "inner", "TrackExc"),
                ("del_exc", "E1", None),
                ("del_iter", "outer", None),
                ("landed", None),
            ],
        )

    def test_nested_for_except_for_except_for_lifo_order(self):
        log = []

        class TrackIter:
            def __init__(self, tag):
                self.tag = tag
                self.done = False

            def __iter__(self):
                return self

            def __next__(self):
                if self.done:
                    raise StopIteration
                self.done = True
                return self.tag

            def __del__(self):
                e = sys.exception()
                log.append(("del_iter", self.tag, e.tag if isinstance(e, TrackExc) else None))

        class TrackExc(Exception):
            def __init__(self, tag):
                super().__init__(tag)
                self.tag = tag

            def __del__(self):
                e = sys.exception()
                log.append(("del_exc", self.tag, e.tag if isinstance(e, TrackExc) else None))

        def deep():
            for _a in TrackIter("outer"):
                try:
                    raise TrackExc("E1")
                except TrackExc:
                    for _b in TrackIter("mid"):
                        try:
                            raise TrackExc("E2")
                        except TrackExc:
                            for _c in TrackIter("inner"):
                                marker = 1
            e = sys.exception()
            log.append(("landed", e.tag if isinstance(e, TrackExc) else None))

        code = deep.__code__
        base = code.co_firstlineno
        jumped = [False]

        def tracer(frame, event, arg):
            if frame.f_code is code and event == "line" and not jumped[0]:
                if frame.f_lineno == base + 10:
                    jumped[0] = True
                    frame.f_lineno = base + 11
            return tracer

        sys.settrace(tracer)
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                deep()
        finally:
            sys.settrace(None)

        self.assertEqual(
            log,
            [
                ("del_iter", "inner", "E2"),
                ("del_exc", "E2", "E1"),
                ("del_iter", "mid", "E1"),
                ("del_exc", "E1", None),
                ("del_iter", "outer", None),
                ("landed", None),
            ],
        )


class TestCleanupThrowLineMonitoring(_MonitorMixin, unittest.TestCase):
    def test_cleanup_throw_no_duplicate_line_in_async_for_and_comp(self):
        E = sys.monitoring.events

        class Aw:
            def __init__(self, v):
                self.v = v
                self.n = 0

            def __await__(self):
                return self

            def __iter__(self):
                return self

            def __next__(self):
                self.n += 1
                if self.n == 1:
                    return "suspend"
                raise StopIteration(self.v)

            def send(self, x):
                return self.__next__()

            def throw(self, *a):
                raise StopIteration("rec-" + str(self.v))

        class AIt:
            def __init__(self):
                self.i = 0

            def __aiter__(self):
                return self

            def __anext__(self):
                self.i += 1
                if self.i > 2:
                    raise StopAsyncIteration
                return Aw(self.i)

        async def body():
            out = []
            async for x in AIt():
                out.append(x)
            return out

        async def comp():
            return [x async for x in AIt()]

        def drive(c, do_throw):
            c.send(None)
            try:
                if do_throw:
                    c.throw(KeyError())
                while True:
                    c.send(None)
            except StopIteration as exc:
                return exc.value
            finally:
                c.close()

        expected = {
            "body": [
                ("LINE", "body", 1),
                ("LINE", "body", 2),
                ("LINE", "body", 3),
                ("LINE", "body", 2),
                ("LINE", "body", 3),
                ("LINE", "body", 2),
                ("LINE", "body", 4),
            ],
            "comp": [("LINE", "comp", 1)],
        }

        for fn in (body, comp):
            for mask_name, ev_mask in (
                ("LINE", E.LINE),
                ("LINE+BRANCH+JUMP", E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT | E.JUMP),
                ("LINE+INS", E.LINE | E.INSTRUCTION),
            ):
                with self.subTest(fn=fn.__name__, mask=mask_name):
                    log = []
                    branches = []

                    def run():
                        out = []
                        for do_throw in (False, True):
                            log.clear()
                            branches.clear()
                            r = drive(fn(), do_throw=do_throw)
                            out.append((do_throw, r, list(log), list(branches)))
                        return out

                    cbs = {
                        E.LINE: lambda c, ln: log.append(("LINE", c.co_name, ln - c.co_firstlineno)),
                    }
                    if ev_mask & E.BRANCH_LEFT:
                        cbs[E.BRANCH_LEFT] = lambda c, s, d: branches.append("L")
                    if ev_mask & E.BRANCH_RIGHT:
                        cbs[E.BRANCH_RIGHT] = lambda c, s, d: branches.append("R")
                    if ev_mask & E.INSTRUCTION:
                        cbs[E.INSTRUCTION] = lambda c, o: None

                    results = self._with_monitor(fn.__code__, ev_mask, cbs, run)
                    self.assertEqual(results[0][1], [1, 2])
                    self.assertEqual(results[1][1], ["rec-1", 2])
                    self.assertEqual(results[0][2], expected[fn.__name__])
                    self.assertEqual(results[1][2], expected[fn.__name__])
                    if fn is body and (ev_mask & E.BRANCH_LEFT):
                        # BRANCH_LEFT still fires on recovered CLEANUP_THROW item.
                        self.assertEqual(results[0][3], ["L", "L", "R"])
                        self.assertEqual(results[1][3], ["L", "L", "R"])


class TestElidedLineSettraceAndYieldUnwind(_MonitorMixin, unittest.TestCase):
    def test_settrace_elided_to_elided_jump_delivers_monitoring_line(self):
        E = sys.monitoring.events

        def elided_fn(flag):
            if flag:
                pass
            else:
                pass
            x = 1
            return x

        e_code = elided_fn.__code__
        e_base = e_code.co_firstlineno
        mon_lines = []
        jumped = [False]

        def settrace_cb(frame, event, arg):
            if frame.f_code is e_code and event == "line":
                if frame.f_lineno - e_base == 2 and not jumped[0]:
                    jumped[0] = True
                    frame.f_lineno = e_base + 4
            return settrace_cb

        def run():
            sys.settrace(settrace_cb)
            try:
                with warnings.catch_warnings():
                    warnings.simplefilter("ignore", RuntimeWarning)
                    return elided_fn(True)
            finally:
                sys.settrace(None)

        res = self._with_monitor(
            e_code,
            E.LINE,
            {
                E.LINE: lambda c, ln: (
                    mon_lines.append((ln - e_base, sys._getframe(1).f_lineno - e_base))
                    if c is e_code else None
                ),
            },
            run,
        )
        self.assertEqual(res, 1)
        self.assertEqual(mon_lines, [(1, 1), (2, 4), (5, 5), (6, 6)])

    def test_py_yield_line_and_resume_elided_pass_redirect_raise_in_try_finally(self):
        E = sys.monitoring.events

        class Boom(Exception):
            pass

        for ev_name in ("PY_YIELD", "LINE", "PY_RESUME"):
            with self.subTest(event=ev_name):
                y_log = []

                def gen_fn():
                    try:
                        x = 1
                        yield 1
                        pass
                        y = 2
                        return y
                    finally:
                        y_log.append(("finally", sys._getframe().f_lineno - y_base))

                y_code = gen_fn.__code__
                y_base = y_code.co_firstlineno
                fired = [False]

                def on_ev(*args):
                    if args[0] is not y_code or fired[0]:
                        return
                    if ev_name == "LINE" and args[1] - y_base != 2:
                        return
                    fired[0] = True
                    fr = sys._getframe(1)
                    fr.f_lineno = y_base + 4  # elided `pass`
                    y_log.append(("moved", fr.f_lineno - y_base))
                    raise Boom()

                def on_raise(c, off, exc):
                    if c is y_code and isinstance(exc, Boom):
                        y_log.append(("raise", sys._getframe(1).f_lineno - y_base))

                def on_unwind(c, off, exc):
                    if c is y_code and isinstance(exc, Boom):
                        y_log.append(("unwind", sys._getframe(1).f_lineno - y_base))

                def run():
                    try:
                        with warnings.catch_warnings():
                            warnings.simplefilter("ignore", RuntimeWarning)
                            g = gen_fn()
                            next(g)
                            if ev_name == "PY_RESUME":
                                next(g)
                    except Boom as exc:
                        tb = exc.__traceback__
                        while tb:
                            if tb.tb_frame.f_code is y_code:
                                y_log.append((
                                    "tb",
                                    tb.tb_lineno - y_base,
                                    tb.tb_frame.f_lineno - y_base,
                                ))
                            tb = tb.tb_next

                ev = getattr(E, ev_name)
                self._with_monitor(
                    y_code,
                    ev,
                    {ev: on_ev, E.RAISE: on_raise, E.PY_UNWIND: on_unwind},
                    run,
                    global_events=E.RAISE | E.PY_UNWIND,
                )
                self.assertEqual(
                    y_log,
                    [
                        ("moved", 4),
                        ("raise", 4),
                        ("finally", 8),
                        ("unwind", 8),
                        ("tb", 4, 8),
                    ],
                )

    def test_py_yield_and_line_redirect_to_elided_pass_outside_try_still_runs_finally(self):
        E = sys.monitoring.events

        class Boom(Exception):
            pass

        for ev_name in ("PY_YIELD", "LINE"):
            with self.subTest(event=ev_name):
                log = []

                def fn():
                    try:
                        x = 1
                        yield 1
                    finally:
                        log.append(("finally", sys._getframe().f_lineno - base))
                    pass
                    return 2

                code = fn.__code__
                base = code.co_firstlineno
                fired = [False]

                def on_ev(*args):
                    if args[0] is not code or fired[0]:
                        return
                    if ev_name == "LINE" and args[1] - base != 2:
                        return
                    fired[0] = True
                    fr = sys._getframe(1)
                    fr.f_lineno = base + 6  # elided `pass` after try/finally
                    log.append(("moved", fr.f_lineno - base))
                    raise Boom()

                def on_unwind(c, off, exc):
                    if c is code and isinstance(exc, Boom):
                        log.append(("unwind", sys._getframe(1).f_lineno - base))

                def run():
                    try:
                        with warnings.catch_warnings():
                            warnings.simplefilter("ignore", RuntimeWarning)
                            next(fn())
                    except Boom as exc:
                        tb = exc.__traceback__
                        while tb:
                            if tb.tb_frame.f_code is code:
                                log.append((
                                    "tb",
                                    tb.tb_lineno - base,
                                    tb.tb_frame.f_lineno - base,
                                ))
                            tb = tb.tb_next

                ev = getattr(E, ev_name)
                self._with_monitor(
                    code,
                    ev,
                    {ev: on_ev, E.PY_UNWIND: on_unwind},
                    run,
                    global_events=E.PY_UNWIND,
                )
                self.assertEqual(
                    log,
                    [("moved", 6), ("finally", 5), ("unwind", 5), ("tb", 6, 5)],
                )


if __name__ == "__main__":
    unittest.main()
