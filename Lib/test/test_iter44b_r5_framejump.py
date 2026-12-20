"""Behavioral regression tests for Round 5 frame.f_lineno jump faults (R5-Opus-6..9).

Covers:
  - R5-Opus-6: Same-line self-jump and general jump with warnings.showwarning
    redirect (outer assignment wins, no infinite loop).
  - R5-Opus-7: Jumps out of finally to sibling except (body and header),
    backward/forward jumps within nested except across try/with/for, and
    jumps around inlined comprehensions inside try/finally.
  - R5-Opus-8: Backward jump from inner for FOR_ITER (2nd hit) to enclosing
    for header continues/exits via END_FOR instead of restarting the outer loop.
  - R5-Opus-9: Backward jump from with CM(2): try/except to with CM(1): runs
    CM(2).__exit__() rather than skipping the context-manager exit protocol.
"""

import sys
import unittest
import warnings


class _LogCM:
    def __init__(self, log, tag):
        self.log = log
        self.tag = tag

    def __enter__(self):
        self.log.append(("in", self.tag))
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.log.append(("out", self.tag, exc_type.__name__ if exc_type else None))
        return False


def _run_jump(fn, src_rel, dst_rel, *, nth=1, args=(), record_warnings=True):
    """Run fn(*args) under sys.settrace, jumping from F+src_rel to F+dst_rel
    (or self-jumping when dst_rel is None) on the nth hit."""
    code = fn.__code__
    first = code.co_firstlineno
    state = {"hits": 0, "done": False, "status": None, "after_line": None}

    def trace(frame, event, arg):
        if frame.f_code is not code:
            return None
        if event == "line" and not state["done"] and frame.f_lineno - first == src_rel:
            state["hits"] += 1
            if state["hits"] == nth:
                state["done"] = True
                try:
                    target = frame.f_lineno if dst_rel is None else first + dst_rel
                    frame.f_lineno = target
                    state["status"] = "ok"
                    state["after_line"] = frame.f_lineno - first
                except Exception as exc:
                    state["status"] = type(exc).__name__
        return trace

    with warnings.catch_warnings(record=record_warnings) as caught:
        warnings.simplefilter("always")
        sys.settrace(trace)
        try:
            result = fn(*args)
        finally:
            sys.settrace(None)
    msgs = [str(w.message) for w in caught] if caught is not None else []
    return state["status"], result, msgs, state["after_line"]


class TestR5Opus6WarningHookRedirect(unittest.TestCase):
    """R5-Opus-6 / DIV-JUMP-001: showwarning re-entrant f_lineno redirect refuses safely."""

    def test_self_jump_recursive_warning_hook_redirect_terminates(self):
        def sj(n):
            v0 = n
            u1 = 1
            del u1
            if n > 100:
                u2 = 2
            v1 = v0 + 1
            u0 = 0
            return v1

        hooks = []
        first = sj.__code__.co_firstlineno

        def hook(msg, cat, fn, lno, file=None, line=None):
            hooks.append(cat.__name__)
            fr = sys._getframe(1)
            while fr is not None and fr.f_code is not sj.__code__:
                fr = fr.f_back
            if fr is not None:
                try:
                    fr.f_lineno = first + 1
                except Exception as exc:
                    hooks.append(type(exc).__name__)

        def tr(fr, ev, arg):
            if fr.f_code is sj.__code__ and ev == "line" and fr.f_lineno == first + 6:
                fr.f_lineno = fr.f_lineno
                return None
            return tr

        with warnings.catch_warnings():
            warnings.showwarning = hook
            warnings.simplefilter("always")
            sys.settrace(tr)
            try:
                with self.assertRaisesRegex(ValueError, r"^PyJIT DIV-JUMP-001:"):
                    sj(1)
            finally:
                sys.settrace(None)

        self.assertGreater(len(hooks), 10)
        self.assertEqual(hooks[:2], ["RuntimeWarning", "RuntimeWarning"])
        self.assertIn("RecursionError", hooks)

    def test_self_jump_single_warning_hook_redirect_refuses_outer(self):
        log = []

        def f(n):
            log.append("L1")
            if n > 100:
                u = 1
            log.append("L4")
            return n

        first = f.__code__.co_firstlineno
        redirected = [False]
        seen = []
        outer_err = []

        def hook(msg, cat, fn, lno, file=None, line=None):
            seen.append(cat.__name__)
            if not redirected[0]:
                redirected[0] = True
                fr = sys._getframe(1)
                while fr is not None and fr.f_code is not f.__code__:
                    fr = fr.f_back
                fr.f_lineno = first + 1

        jumped = [False]

        def tr(fr, ev, arg):
            if fr.f_code is f.__code__ and ev == "line" and not jumped[0]:
                if fr.f_lineno == first + 4:
                    jumped[0] = True
                    try:
                        fr.f_lineno = fr.f_lineno
                    except ValueError as exc:
                        outer_err.append(str(exc))
            return tr

        with warnings.catch_warnings():
            warnings.showwarning = hook
            warnings.simplefilter("always")
            sys.settrace(tr)
            try:
                res = f(7)
            finally:
                sys.settrace(None)

        # DIV-JUMP-001: outer assignment refuses atomically; inner redirect to L1 stands.
        self.assertEqual(res, 7)
        self.assertEqual(log, ["L1", "L1", "L4"])
        self.assertEqual(seen, ["RuntimeWarning", "RuntimeWarning"])
        self.assertEqual(len(outer_err), 1)
        self.assertTrue(outer_err[0].startswith("PyJIT DIV-JUMP-001:"))

    def test_forward_jump_warning_hook_redirect_refuses_outer(self):
        log = []

        def f(n):
            log.append("L1")
            log.append("L2")
            if n > 100:
                u = 1
            log.append("L5")
            log.append("L6")
            return u

        first = f.__code__.co_firstlineno
        redirected = [False]
        outer_err = []

        def hook(msg, cat, fn, lno, file=None, line=None):
            if not redirected[0]:
                redirected[0] = True
                fr = sys._getframe(1)
                while fr is not None and fr.f_code is not f.__code__:
                    fr = fr.f_back
                fr.f_lineno = first + 1

        jumped = [False]

        def tr(fr, ev, arg):
            if fr.f_code is f.__code__ and ev == "line" and not jumped[0]:
                if fr.f_lineno == first + 2:
                    jumped[0] = True
                    try:
                        fr.f_lineno = first + 6
                    except ValueError as exc:
                        outer_err.append(str(exc))
            return tr

        with warnings.catch_warnings():
            warnings.showwarning = hook
            warnings.simplefilter("always")
            sys.settrace(tr)
            try:
                res = f(3)
            finally:
                sys.settrace(None)

        # DIV-JUMP-001: outer forward jump refuses atomically; inner redirect to L1 stands.
        self.assertIsNone(res)
        self.assertEqual(log, ["L1", "L1", "L2", "L5", "L6"])
        self.assertEqual(len(outer_err), 1)
        self.assertTrue(outer_err[0].startswith("PyJIT DIV-JUMP-001:"))

    def test_self_jump_warning_hook_redirect_onto_pass_refuses_outer(self):
        log = []

        def f(n):
            pass
            log.append("L2")
            if n > 100:
                u = 1
            log.append("L5")
            return u

        first = f.__code__.co_firstlineno
        redirected = [False]
        outer_err = []

        def hook(msg, cat, fn, lno, file=None, line=None):
            if not redirected[0]:
                redirected[0] = True
                fr = sys._getframe(1)
                while fr is not None and fr.f_code is not f.__code__:
                    fr = fr.f_back
                fr.f_lineno = first + 1

        jumped = [False]

        def tr(fr, ev, arg):
            if fr.f_code is f.__code__ and ev == "line" and not jumped[0]:
                if fr.f_lineno == first + 5:
                    jumped[0] = True
                    try:
                        fr.f_lineno = fr.f_lineno
                    except ValueError as exc:
                        outer_err.append(str(exc))
            return tr

        with warnings.catch_warnings():
            warnings.showwarning = hook
            warnings.simplefilter("always")
            sys.settrace(tr)
            try:
                res = f(3)
            finally:
                sys.settrace(None)

        # DIV-JUMP-001: outer self-jump refuses atomically; inner redirect to pass stands.
        self.assertIsNone(res)
        self.assertEqual(log, ["L2", "L2", "L5"])
        self.assertEqual(len(outer_err), 1)
        self.assertTrue(outer_err[0].startswith("PyJIT DIV-JUMP-001:"))


class TestR5Opus7ExceptFinallyAndNestedJumps(unittest.TestCase):
    """R5-Opus-7: valid upstream jumps out of finally, within except, and around comps."""

    def test_jump_out_of_finally_to_sibling_except_body(self):
        def fj():
            r = []
            try:
                try:
                    raise ValueError("x")
                finally:
                    r.append("f0")
                    r.append("f1")
            except ValueError as e:
                r.append(("caught", repr(e), repr(sys.exception())))
            r.append(("after", repr(sys.exception())))
            return r

        status, out, msgs, _ = _run_jump(fj, 6, 9)
        self.assertEqual(status, "ok")
        self.assertEqual(
            out,
            [("caught", "None", "ValueError('x')"), ("after", "None")],
        )
        self.assertEqual(msgs, ["assigning None to 1 unbound local"])
        self.assertIsNone(sys.exception())

    def test_jump_out_of_finally_to_sibling_except_header(self):
        def fj():
            r = []
            try:
                try:
                    raise ValueError("x")
                finally:
                    r.append("f0")
                    r.append("f1")
            except ValueError as e:
                r.append(("caught", repr(e), repr(sys.exception())))
            r.append(("after", repr(sys.exception())))
            return r

        status, out, msgs, _ = _run_jump(fj, 6, 8)
        self.assertEqual(status, "ok")
        self.assertEqual(
            out,
            [("caught", "ValueError('x')", "ValueError('x')"), ("after", "None")],
        )
        self.assertEqual(msgs, ["assigning None to 1 unbound local"])
        self.assertIsNone(sys.exception())

    def test_jump_out_of_for_in_finally_to_sibling_except(self):
        def fj():
            r = []
            try:
                try:
                    raise ValueError("x")
                finally:
                    r.append("f0")
                    for j in range(2):
                        r.append(("fl", j))
            except ValueError as e:
                r.append(("caught", repr(e)))
            r.append(("end", repr(sys.exception())))
            return r

        status, out, msgs, _ = _run_jump(fj, 8, 10)
        self.assertEqual(status, "ok")
        self.assertEqual(out, ["f0", ("caught", "None"), ("end", "None")])
        self.assertEqual(msgs, ["assigning None to 1 unbound local"])
        self.assertIsNone(sys.exception())

    def test_jump_within_nested_except_across_try_and_with(self):
        log = []

        def ee():
            r = []
            try:
                raise ValueError("0")
            except ValueError:
                r.append(("in0", repr(sys.exception())))
                try:
                    raise KeyError("1")
                except KeyError:
                    r.append(("in1", repr(sys.exception())))
                    with _LogCM(log, 1):
                        r.append(("w1", repr(sys.exception())))
                    try:
                        raise TypeError("2")
                    except TypeError:
                        r.append(("in2", repr(sys.exception())))
                        r.append(("tail2", repr(sys.exception())))
                    r.append(("tail1", repr(sys.exception())))
                r.append(("tail0", repr(sys.exception())))
            r.append(("after", repr(sys.exception())))
            return r

        # Backward within except KeyError across nested with + try/except TypeError.
        log.clear()
        status, out, _, _ = _run_jump(ee, 17, 9)
        self.assertEqual(status, "ok")
        self.assertEqual(
            out,
            [
                ("in0", "ValueError('0')"),
                ("in1", "KeyError('1')"),
                ("w1", "KeyError('1')"),
                ("in2", "TypeError('2')"),
                ("tail2", "TypeError('2')"),
                ("in1", "KeyError('1')"),
                ("w1", "KeyError('1')"),
                ("in2", "TypeError('2')"),
                ("tail2", "TypeError('2')"),
                ("tail1", "KeyError('1')"),
                ("tail0", "ValueError('0')"),
                ("after", "None"),
            ],
        )
        self.assertIsNone(sys.exception())

        # Forward within except ValueError skipping nested try/except KeyError.
        log.clear()
        status, out, _, _ = _run_jump(ee, 5, 18)
        self.assertEqual(status, "ok")
        self.assertEqual(
            out,
            [("tail0", "ValueError('0')"), ("after", "None")],
        )
        self.assertEqual(log, [])
        self.assertIsNone(sys.exception())

    def test_jump_backward_within_except_across_with_inside_for(self):
        log = []

        def fn():
            r = []
            for i0 in range(2):
                try:
                    r.append(8)
                    raise ValueError(9)
                except ValueError:
                    pass
                    r.append(10)
                    with _LogCM(log, i0):
                        r.append(12)
            return r

        status, out, _, _ = _run_jump(fn, 10, 7, nth=2)
        self.assertEqual(status, "ok")
        self.assertEqual(out, [8, 10, 12, 8, 10, 10, 12])
        self.assertEqual(
            log,
            [("in", 0), ("out", 0, None), ("in", 1), ("in", 1), ("out", 1, None)],
        )
        self.assertIsNone(sys.exception())

    def test_jump_around_inlined_comprehension_in_try_finally(self):
        log = []

        def nest(n):
            out = []
            for i in range(n):
                out.append(("top", i))
                with _LogCM(log, i):
                    match i:
                        case 0 | 1:
                            out.append(("m", i))
                        case _:
                            try:
                                out.append(("t", i, [k for k in range(i) if k]))
                                raise KeyError(i)
                            finally:
                                out.append(("fin", i))
                out.append(("bottom", i))
            return out

        # Warm before tracing to exercise JIT compilation alongside tracing.
        for _ in range(50):
            try:
                nest(2)
            except KeyError:
                pass
        log.clear()

        with self.assertRaises(KeyError):
            _run_jump(nest, 3, 2, nth=2, args=(4,))

        # Verify jump succeeded cleanly when catching KeyError.
        log.clear()
        code = nest.__code__
        first = code.co_firstlineno
        st = {"hits": 0, "status": None}

        def tr(fr, ev, arg):
            if fr.f_code is code and ev == "line" and fr.f_lineno - first == 3:
                st["hits"] += 1
                if st["hits"] == 2:
                    fr.f_lineno = first + 2
                    st["status"] = "ok"
            return tr

        with warnings.catch_warnings(record=True) as ws:
            warnings.simplefilter("always")
            sys.settrace(tr)
            try:
                with self.assertRaises(KeyError):
                    nest(4)
            finally:
                sys.settrace(None)
        self.assertEqual(st["status"], "ok")
        self.assertEqual(len(ws), 1)
        self.assertIsNone(sys.exception())

    def test_invalid_jumps_still_rejected(self):
        def into_except():
            r = []
            r.append(1)
            try:
                raise ValueError("x")
            except ValueError:
                r.append(2)
            return r

        status, out, _, _ = _run_jump(into_except, 2, 6)
        self.assertEqual(status, "ValueError")
        self.assertEqual(out, [1, 2])

        def except_to_deeper_except():
            r = []
            try:
                raise ValueError("0")
            except ValueError:
                r.append("e0")
                try:
                    raise KeyError("1")
                except KeyError:
                    r.append("e1")
            return r

        status, out, _, _ = _run_jump(except_to_deeper_except, 5, 9)
        self.assertEqual(status, "ValueError")
        self.assertEqual(out, ["e0", "e1"])


class TestR5Opus8NestedForHeaderJump(unittest.TestCase):
    """R5-Opus-8: backward jump from inner FOR_ITER to enclosing for header."""

    def test_backward_jump_from_inner_for_second_hit_to_outer_for_header(self):
        def tj():
            r = []
            for i0 in range(3):
                for i1 in range(1):
                    for i2 in range(1):
                        r.append(1)
                        r.append(2)
                    pass
                r.append(3)
            r.append(4)
            return r

        status, out, _, after = _run_jump(tj, 4, 3, nth=2)
        self.assertEqual(status, "ok")
        self.assertEqual(after, 3)
        self.assertEqual(out, [1, 2, 3, 1, 2, 3, 1, 2, 3, 4])

    def test_backward_jump_from_inner_for_first_hit_restarts_outer_for(self):
        def tj():
            r = []
            for i0 in range(2):
                for i1 in range(1):
                    for i2 in range(1):
                        r.append(1)
                        r.append(2)
                    pass
                r.append(3)
            r.append(4)
            return r

        # On 1st hit of line +4 (entry to inner for, before GET_ITER), stack
        # depth is 4 (< END_FOR depth 5), so upstream restarts `for i1`.
        status, out, _, after = _run_jump(tj, 4, 3, nth=1)
        self.assertEqual(status, "ok")
        self.assertEqual(after, 3)
        self.assertEqual(out, [1, 2, 3, 1, 2, 3, 4])

    def test_elided_leading_load_line_start_stack_preserved(self):
        def fn():
            r = []
            for i0 in range(2):
                for i1 in range(2):
                    r.append((i0, i1))
            return r

        # Line +4 starts with LOAD_FAST_BORROW r (elided in register IR).
        # Jumping from +4 to +3 on 1st hit sees depth 4 (entry to for i1),
        # restarting i1 once without dropping i0's iterator.
        status, out, _, _ = _run_jump(fn, 4, 3, nth=1)
        self.assertEqual(status, "ok")
        self.assertEqual(out, [(0, 0), (0, 1), (1, 0), (1, 1)])


class TestR5Opus9ContextManagerExitProtocol(unittest.TestCase):
    """R5-Opus-9 / DIV-JUMP-001: sibling `with` jump refuses safely with balanced __exit__."""

    def test_backward_jump_from_with_except_header_to_sibling_with_refuses_safely(self):
        log = []

        def f():
            r = []
            for _ in range(2):
                with _LogCM(log, 1):
                    r.append(1)
                with _LogCM(log, 2):
                    try:
                        raise ValueError()
                    except ValueError:
                        r.append(2)
            return r

        status, out, _, _ = _run_jump(f, 8, 3, nth=1)
        self.assertEqual(status, "ValueError")
        self.assertEqual(out, [1, 2, 1, 2])
        self.assertEqual(
            log,
            [
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
            ],
        )
        self.assertEqual(
            sum(1 for e in log if e[0] == "in"),
            sum(1 for e in log if e[0] == "out"),
        )
        self.assertIsNone(sys.exception())

    def test_backward_jump_from_with_except_body_to_sibling_with_refuses_safely(self):
        log = []

        def f():
            r = []
            for _ in range(2):
                with _LogCM(log, 1):
                    r.append(1)
                with _LogCM(log, 2):
                    try:
                        raise ValueError()
                    except ValueError:
                        r.append(2)
            return r

        status, out, _, _ = _run_jump(f, 9, 3, nth=1)
        self.assertEqual(status, "ValueError")
        self.assertEqual(out, [1, 2, 1, 2])
        self.assertEqual(
            log,
            [
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
            ],
        )
        self.assertIsNone(sys.exception())

    def test_backward_jump_from_with_body_to_sibling_with_refuses_safely(self):
        log = []

        def f():
            r = []
            for _ in range(2):
                with _LogCM(log, 1):
                    r.append(1)
                with _LogCM(log, 2):
                    r.append(2)
            return r

        status, out, _, _ = _run_jump(f, 6, 3, nth=1)
        self.assertEqual(status, "ValueError")
        self.assertEqual(out, [1, 2, 1, 2])
        self.assertEqual(
            log,
            [
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
            ],
        )

    def test_warmed_jit_functions_preserve_parity_under_trace_jumps(self):
        log = []

        def f():
            r = []
            for _ in range(2):
                with _LogCM(log, 1):
                    r.append(1)
                with _LogCM(log, 2):
                    try:
                        raise ValueError()
                    except ValueError:
                        r.append(2)
            return r

        # Warm up so Tier 1 / Tier 2 / Trace JIT compile f() before tracing.
        for _ in range(200):
            log.clear()
            self.assertEqual(f(), [1, 2, 1, 2])

        log.clear()
        status, out, _, _ = _run_jump(f, 8, 3, nth=1)
        self.assertEqual(status, "ValueError")
        self.assertEqual(out, [1, 2, 1, 2])
        self.assertEqual(
            log,
            [
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
                ("in", 1), ("out", 1, None),
                ("in", 2), ("out", 2, None),
            ],
        )


if __name__ == "__main__":
    unittest.main()
