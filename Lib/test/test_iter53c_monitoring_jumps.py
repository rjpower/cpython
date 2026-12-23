"""Behavioral regression tests for Track 53C (monitoring & frame-jump fixes).

Covers:
  - Committed branch/jump callback raise: traceback tb_lineno / f_lineno stays
    at the source instruction while exception-handler lookup uses the
    destination (Opus R12 #4, Astra R12 #5a, preserving Opus R11 #2).
  - Committed branch/jump callback redirecting f_lineno and then raising still
    uses destination for exception-handler lookup (Astra R12 #3).
  - END_ASYNC_FOR unified destination exception-handler attribution and
    END_SEND-anchored branch offsets (Astra R12 #4).
  - ForIter exhaustion fires BRANCH_RIGHT before retiring the exhausted
    iterator, and defers elided edge source LINE events until after retirement
    (Astra R12 #5b).
  - async for statement and async comprehension co_branches() anchored at
    END_SEND, with no spurious BRANCH_LEFT for async comprehensions
    (Opus R12 #5).
  - Nested-loop frame.f_lineno jump retires discarded iterators strictly LIFO
    (Astra R12 #10).
  - Ordinary generator yield-event (sys.settrace 'return' / PY_YIELD)
    frame.f_lineno jumps succeed with upstream semantics (Astra R12 #11).
"""

import dis
import sys
import unittest
import warnings


class TestBranchJumpErrorAttribution(unittest.TestCase):
    TOOL_ID = 3

    def _with_monitor(self, code, events, callbacks, fn):
        mon = sys.monitoring
        mon.use_tool_id(self.TOOL_ID, "iter53c_test")
        try:
            for ev, cb in callbacks.items():
                mon.register_callback(self.TOOL_ID, ev, cb)
            mon.set_local_events(self.TOOL_ID, code, events)
            return fn()
        finally:
            mon.set_local_events(self.TOOL_ID, code, 0)
            for ev in callbacks:
                mon.register_callback(self.TOOL_ID, ev, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_branch_left_and_right_tb_lineno_is_source(self):
        E = sys.monitoring.events

        def f(x):
            if x:
                return "taken"
            return "not taken"

        base = f.__code__.co_firstlineno

        def cb(code, src, dst):
            raise LookupError("hook")

        for ev, arg in ((E.BRANCH_LEFT, 1), (E.BRANCH_RIGHT, 0)):
            with self.subTest(ev=ev, arg=arg):
                def run():
                    try:
                        f(arg)
                    except LookupError as exc:
                        tb = exc.__traceback__.tb_next
                        return (tb.tb_lineno - base, tb.tb_frame.f_lineno - base)
                    self.fail("expected LookupError")

                self.assertEqual(
                    self._with_monitor(f.__code__, ev, {ev: cb}, run),
                    (1, 1),
                )

    def test_jump_backedge_and_forward_tb_lineno_is_source(self):
        E = sys.monitoring.events

        def f_loop(n):
            while n:
                n -= 1
                try:
                    pass
                except LookupError:
                    return "caught-in-f"
            return "done"

        def f_if_else(x):
            if x:
                x += 1
            else:
                x += 2
            pass
            return x + 1

        def cb(code, src, dst):
            raise LookupError(src, dst)

        base_loop = f_loop.__code__.co_firstlineno

        def run_loop():
            try:
                f_loop(2)
            except LookupError as exc:
                tb = exc.__traceback__.tb_next
                return (tb.tb_lineno - base_loop, tb.tb_frame.f_lineno - base_loop)
            self.fail("expected LookupError")

        self.assertEqual(
            self._with_monitor(f_loop.__code__, E.JUMP, {E.JUMP: cb}, run_loop),
            (4, 4),
        )

        base_if = f_if_else.__code__.co_firstlineno

        def run_if():
            try:
                f_if_else(1)
            except LookupError as exc:
                tb = exc.__traceback__.tb_next
                return (tb.tb_lineno - base_if, tb.tb_frame.f_lineno - base_if)
            self.fail("expected LookupError")

        self.assertEqual(
            self._with_monitor(f_if_else.__code__, E.JUMP, {E.JUMP: cb}, run_if),
            (2, 2),
        )

    def test_branch_into_try_catches_with_source_tb_lineno(self):
        E = sys.monitoring.events

        def g():
            return 1

        def f(x):
            if x:
                y = 1
            try: return g()
            except KeyError as exc:
                return ("caught", exc.__traceback__.tb_lineno - f.__code__.co_firstlineno)

        def cb(code, src, dst):
            raise KeyError("br")

        self.assertEqual(
            self._with_monitor(
                f.__code__, E.BRANCH_RIGHT, {E.BRANCH_RIGHT: cb}, lambda: f(False)
            ),
            ("caught", 1),
        )

    def test_branch_out_of_try_escapes_with_source_tb_lineno(self):
        E = sys.monitoring.events

        def f(x):
            try:
                if x: y = 1
            except KeyError:
                return "caught"
            return 3

        base = f.__code__.co_firstlineno

        def cb(code, src, dst):
            raise KeyError("br")

        def run():
            try:
                f(False)
            except KeyError as exc:
                tb = exc.__traceback__.tb_next
                return ("escaped", tb.tb_lineno - base, tb.tb_frame.f_lineno - base)
            self.fail("expected KeyError")

        self.assertEqual(
            self._with_monitor(f.__code__, E.BRANCH_RIGHT, {E.BRANCH_RIGHT: cb}, run),
            ("escaped", 2, 2),
        )

    def test_foriter_branch_tb_lineno_is_header(self):
        E = sys.monitoring.events

        def f(xs):
            for x in xs:
                x += 1
            return 0

        base = f.__code__.co_firstlineno

        def cb(code, src, dst):
            raise KeyError("for")

        for ev, xs in ((E.BRANCH_LEFT, [1]), (E.BRANCH_RIGHT, [])):
            with self.subTest(ev=ev, xs=xs):
                def run():
                    try:
                        f(xs)
                    except KeyError as exc:
                        tb = exc.__traceback__.tb_next
                        return (tb.tb_lineno - base, tb.tb_frame.f_lineno - base)
                    self.fail("expected KeyError")

                self.assertEqual(
                    self._with_monitor(f.__code__, ev, {ev: cb}, run),
                    (1, 1),
                )


class TestBranchRedirectThenRaise(unittest.TestCase):
    TOOL_ID = 3

    def test_branch_right_redirect_and_raise_uses_dest_handler(self):
        mon = sys.monitoring
        E = mon.events

        def f(x):
            try:
                if x:
                    return 1
                x = 2
            except KeyError as exc:
                return ("caught", exc.__traceback__.tb_lineno - f.__code__.co_firstlineno)
            return 3

        def cb(code, src, dst):
            sys._getframe(1).f_lineno = code.co_firstlineno + 7
            raise KeyError

        mon.use_tool_id(self.TOOL_ID, "iter53c_b3")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, cb)
            mon.set_local_events(self.TOOL_ID, f.__code__, E.BRANCH_RIGHT)
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                self.assertEqual(f(False), ("caught", 7))
        finally:
            mon.set_local_events(self.TOOL_ID, f.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_jump_redirect_and_raise_uses_dest_handler(self):
        mon = sys.monitoring
        E = mon.events

        def f(x):
            try:
                if x:
                    y = 1
                else:
                    y = 2
                y += 1
            except KeyError as exc:
                return ("caught", exc.__traceback__.tb_lineno - f.__code__.co_firstlineno)
            return y

        def cb(code, src, dst):
            sys._getframe(1).f_lineno = code.co_firstlineno + 9
            raise KeyError

        mon.use_tool_id(self.TOOL_ID, "iter53c_b3_jmp")
        try:
            mon.register_callback(self.TOOL_ID, E.JUMP, cb)
            mon.set_local_events(self.TOOL_ID, f.__code__, E.JUMP)
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                self.assertEqual(f(True), ("caught", 9))
        finally:
            mon.set_local_events(self.TOOL_ID, f.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.JUMP, None)
            mon.free_tool_id(self.TOOL_ID)


class TestEndAsyncForAndAsyncBranches(unittest.TestCase):
    TOOL_ID = 3

    def test_end_async_for_before_try_escapes_with_source_line(self):
        mon = sys.monitoring
        E = mon.events

        async def empty():
            if False:
                yield

        async def f():
            async for x in empty():
                pass
            try:
                y = int("4")
            except KeyError:
                return "caught"
            return y

        base = f.__code__.co_firstlineno
        branches = list(f.__code__.co_branches())
        expected_src, _, expected_right = branches[0]

        def cb(code, src, dst):
            raise KeyError(src, dst)

        mon.use_tool_id(self.TOOL_ID, "iter53c_b4")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, cb)
            mon.set_local_events(self.TOOL_ID, f.__code__, E.BRANCH_RIGHT)
            coro = f()
            try:
                coro.send(None)
            except KeyError as exc:
                self.assertEqual(exc.args, (expected_src, expected_right))
                tb = exc.__traceback__.tb_next
                self.assertEqual(tb.tb_lineno - base, 1)
                self.assertEqual(tb.tb_frame.f_lineno - base, 1)
            else:
                self.fail("expected KeyError")
        finally:
            mon.set_local_events(self.TOOL_ID, f.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_end_async_for_inside_try_and_out_of_try(self):
        mon = sys.monitoring
        E = mon.events

        async def empty():
            if False:
                yield

        async def inside_try():
            try:
                async for x in empty():
                    pass
                y = int("4")
                return y
            except KeyError:
                return "caught"

        async def out_of_try():
            try:
                async for x in empty():
                    pass
            except KeyError:
                return "caught"
            return "after"

        def cb(code, src, dst):
            raise KeyError("eaf")

        mon.use_tool_id(self.TOOL_ID, "iter53c_b4_io")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, cb)
            mon.set_local_events(self.TOOL_ID, inside_try.__code__, E.BRANCH_RIGHT)
            with self.assertRaises(StopIteration) as cm:
                inside_try().send(None)
            self.assertEqual(cm.exception.value, "caught")
            mon.set_local_events(self.TOOL_ID, inside_try.__code__, 0)

            mon.set_local_events(self.TOOL_ID, out_of_try.__code__, E.BRANCH_RIGHT)
            with self.assertRaises(KeyError):
                out_of_try().send(None)
            mon.set_local_events(self.TOOL_ID, out_of_try.__code__, 0)
        finally:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_async_for_and_comp_co_branches_and_events(self):
        mon = sys.monitoring
        E = mon.events

        class AIt:
            def __init__(self, n):
                self.n = n

            def __aiter__(self):
                return self

            async def __anext__(self):
                if self.n <= 0:
                    raise StopAsyncIteration
                self.n -= 1
                return self.n

        async def stmt(n):
            async for v in AIt(n):
                pass

        async def list_comp(n):
            return [v async for v in AIt(n)]

        async def set_comp(n):
            return {v async for v in AIt(n)}

        def expected_async_branch(code):
            ins = list(dis.get_instructions(code))
            by_off = {i.offset: idx for idx, i in enumerate(ins)}
            eaf = next(i for i in ins if i.opname == "END_ASYNC_FOR")
            end_send = next(i for i in ins if i.opname == "END_SEND")
            eaf_next = ins[by_off[eaf.offset] + 1].offset
            return (end_send.offset, end_send.offset + 4, eaf_next)

        log = []
        mon.use_tool_id(self.TOOL_ID, "iter53c_b5")
        try:
            mon.register_callback(
                self.TOOL_ID, E.BRANCH_LEFT,
                lambda c, s, d: log.append(("BRANCH_LEFT", s, d)),
            )
            mon.register_callback(
                self.TOOL_ID, E.BRANCH_RIGHT,
                lambda c, s, d: log.append(("BRANCH_RIGHT", s, d)),
            )

            # async for statement: emits BOTH BRANCH_LEFT and BRANCH_RIGHT
            exp_stmt = expected_async_branch(stmt.__code__)
            self.assertEqual(list(stmt.__code__.co_branches()), [exp_stmt])
            mon.set_local_events(
                self.TOOL_ID, stmt.__code__, E.BRANCH_LEFT | E.BRANCH_RIGHT
            )
            log.clear()
            with self.assertRaises(StopIteration):
                stmt(2).send(None)
            self.assertEqual(
                log,
                [
                    ("BRANCH_LEFT", exp_stmt[0], exp_stmt[1]),
                    ("BRANCH_LEFT", exp_stmt[0], exp_stmt[1]),
                    ("BRANCH_RIGHT", exp_stmt[0], exp_stmt[2]),
                ],
            )
            mon.set_local_events(self.TOOL_ID, stmt.__code__, 0)

            # async comprehensions: co_branches anchored at END_SEND, NO BRANCH_LEFT
            for fn in (list_comp, set_comp):
                with self.subTest(fn=fn.__name__):
                    exp = expected_async_branch(fn.__code__)
                    self.assertEqual(list(fn.__code__.co_branches()), [exp])
                    mon.set_local_events(
                        self.TOOL_ID, fn.__code__, E.BRANCH_LEFT | E.BRANCH_RIGHT
                    )
                    log.clear()
                    with self.assertRaises(StopIteration):
                        fn(2).send(None)
                    self.assertEqual(log, [("BRANCH_RIGHT", exp[0], exp[2])])
                    mon.set_local_events(self.TOOL_ID, fn.__code__, 0)
        finally:
            mon.register_callback(self.TOOL_ID, E.BRANCH_LEFT, None)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)


class TestForIterExhaustionEventOrder(unittest.TestCase):
    TOOL_ID = 3

    def test_branch_right_fires_before_iterator_del_on_raise_and_normal(self):
        mon = sys.monitoring
        E = mon.events
        out = []

        class It:
            def __iter__(self):
                return self

            def __next__(self):
                raise StopIteration

            def __del__(self):
                out.append("del")

        def f():
            for x in It():
                pass
            pass
            out.append("after")

        base = f.__code__.co_firstlineno

        mon.use_tool_id(self.TOOL_ID, "iter53c_b5b")
        try:
            # Normal return + elided pass LINE event: BR -> del -> LINE(pass) -> LINE(after)
            mon.register_callback(
                self.TOOL_ID, E.BRANCH_RIGHT, lambda c, s, d: out.append("callback")
            )
            mon.register_callback(
                self.TOOL_ID, E.LINE, lambda c, ln: out.append(("L", ln - base))
            )
            mon.set_local_events(self.TOOL_ID, f.__code__, E.BRANCH_RIGHT | E.LINE)
            f()
            self.assertEqual(
                out,
                [("L", 1), "callback", "del", ("L", 3), ("L", 4), "after"],
            )

            # Callback raises: callback -> RAISE -> del -> escaped
            out.clear()

            def cb_raise(c, s, d):
                out.append("callback")
                raise KeyError

            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, cb_raise)
            mon.register_callback(
                self.TOOL_ID, E.RAISE, lambda c, o, e: out.append(("RAISE", type(e).__name__))
            )
            mon.set_local_events(self.TOOL_ID, f.__code__, E.BRANCH_RIGHT | E.RAISE)
            try:
                f()
            except KeyError:
                out.append("escaped")
            self.assertEqual(
                out,
                [("RAISE", "StopIteration"), "callback", ("RAISE", "KeyError"), "del", "escaped"],
            )
            mon.set_local_events(self.TOOL_ID, f.__code__, 0)
        finally:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.register_callback(self.TOOL_ID, E.LINE, None)
            mon.register_callback(self.TOOL_ID, E.RAISE, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_foriter_branch_right_redirect_closes_iterator(self):
        mon = sys.monitoring
        E = mon.events
        out = []

        class It:
            def __iter__(self):
                return self

            def __next__(self):
                raise StopIteration

            def __del__(self):
                out.append("del")

        def f():
            for x in It():
                pass
            out.append("skipped")
            out.append("landed")

        def cb(code, s, d):
            out.append("callback")
            sys._getframe(1).f_lineno = code.co_firstlineno + 4

        mon.use_tool_id(self.TOOL_ID, "iter53c_b5b_redir")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, cb)
            mon.set_local_events(self.TOOL_ID, f.__code__, E.BRANCH_RIGHT)
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                f()
            self.assertEqual(out, ["callback", "del", "landed"])
            mon.set_local_events(self.TOOL_ID, f.__code__, 0)
        finally:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)


class TestFrameJumpLifoAndYieldEvent(unittest.TestCase):
    TOOL_ID = 3

    def test_nested_for_loops_jump_teardown_is_lifo(self):
        log = []

        class It:
            def __init__(self, name):
                self.name = name

            def __iter__(self):
                return self

            def __next__(self):
                return 1

            def __del__(self):
                log.append(self.name)

        def f2():
            for x in It("outer"):
                for y in It("inner"):
                    return 0
            return 1

        def f3():
            for a in It("L1"):
                for b in It("L2"):
                    for c in It("L3"):
                        return 0
            return 3

        def trace2(frame, event, arg):
            if (frame.f_code is f2.__code__ and event == "line" and
                    frame.f_lineno == f2.__code__.co_firstlineno + 3):
                frame.f_lineno += 1
            return trace2

        def trace3(frame, event, arg):
            if (frame.f_code is f3.__code__ and event == "line" and
                    frame.f_lineno == f3.__code__.co_firstlineno + 4):
                frame.f_lineno += 1
            return trace3

        sys.settrace(trace2)
        try:
            self.assertEqual(f2(), 1)
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["inner", "outer"])

        log.clear()
        sys.settrace(trace3)
        try:
            self.assertEqual(f3(), 3)
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["L3", "L2", "L1"])

    def test_generator_yield_event_jump_settrace_and_monitoring(self):
        log = []

        def f():
            yield 1
            yield 2
            yield 3

        def trace(frame, event, arg):
            if frame.f_code is f.__code__ and event == "return" and arg == 1:
                frame.f_lineno = f.__code__.co_firstlineno + 3
                log.append("ok")
            return trace

        sys.settrace(trace)
        try:
            self.assertEqual(list(f()), [3])
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["ok"])

        # Direct sys.monitoring PY_YIELD jump
        mon = sys.monitoring
        E = mon.events

        def cb(code, off, val):
            if val == 1:
                sys._getframe(1).f_lineno = code.co_firstlineno + 3

        mon.use_tool_id(self.TOOL_ID, "iter53c_b11")
        try:
            mon.register_callback(self.TOOL_ID, E.PY_YIELD, cb)
            mon.set_local_events(self.TOOL_ID, f.__code__, E.PY_YIELD)
            self.assertEqual(list(f()), [3])
        finally:
            mon.set_local_events(self.TOOL_ID, f.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.PY_YIELD, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_generator_yield_event_jump_out_of_for_and_except_and_self(self):
        # Jump out of a for loop on yield
        log = []

        class It:
            def __iter__(self):
                return self

            def __next__(self):
                return 1

            def __del__(self):
                log.append("it_del")

        def g_loop():
            for x in It():
                yield x
            yield 99

        def tr_loop(fr, ev, arg):
            if fr.f_code is g_loop.__code__ and ev == "return" and arg == 1:
                fr.f_lineno = g_loop.__code__.co_firstlineno + 3
            return tr_loop

        sys.settrace(tr_loop)
        try:
            self.assertEqual(list(g_loop()), [99])
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["it_del"])

        # Self-jump on yield re-evaluates the yield expression
        calls = [0]

        def mk():
            calls[0] += 1
            return calls[0]

        def g_self():
            yield mk()
            yield 99

        jumped = [False]

        def tr_self(fr, ev, arg):
            if fr.f_code is g_self.__code__ and ev == "return" and not jumped[0]:
                jumped[0] = True
                fr.f_lineno = g_self.__code__.co_firstlineno + 1
            return tr_self

        sys.settrace(tr_self)
        try:
            self.assertEqual(list(g_self()), [2, 99])
        finally:
            sys.settrace(None)
        self.assertEqual(calls, [2])

        # Jump out of an except handler on yield
        def g_exc():
            try:
                raise ValueError("boom")
            except ValueError:
                yield 1
                yield 2
            yield 3

        def tr_exc(fr, ev, arg):
            if fr.f_code is g_exc.__code__ and ev == "return" and arg == 1:
                fr.f_lineno = g_exc.__code__.co_firstlineno + 6
            return tr_exc

        sys.settrace(tr_exc)
        try:
            self.assertEqual(list(g_exc()), [3])
        finally:
            sys.settrace(None)


if __name__ == "__main__":
    unittest.main()
