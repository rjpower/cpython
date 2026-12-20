"""Regression tests for Architecture Wave 1 Track P1C:
  - R6-Astra-7: py.ForIter.Observed fires BRANCH_LEFT before retiring old loop var
  - R6-Astra-9: frame.f_lineno never accepts when bytecode stack analysis fails
  - R6-Opus-1:  frame.f_lineno self-jump on `for` header restarts the loop
  - R6-Opus-5:  nested `for` back-jump preserves bare `try:` line event past END_FOR
  - DIV-JUMP-001: safe atomic refusal with prefix on sibling with / except* / for-body / warning redirect
  - DIV-MON-001: word-granular exception offsets, 100% consistent across all PyJIT modes
"""

import dis
import sys
import unittest
import warnings


E = sys.monitoring.events


class TestForIterObservedOrdering(unittest.TestCase):
    """R6-Astra-7: BRANCH_LEFT precedes old loop-variable __del__."""

    TOOL = 4

    def setUp(self):
        sys.monitoring.use_tool_id(self.TOOL, "test_arch_p1c_foriter")

    def tearDown(self):
        sys.monitoring.set_events(self.TOOL, 0)
        for ev in (E.BRANCH_LEFT, E.BRANCH_RIGHT, E.LINE):
            sys.monitoring.register_callback(self.TOOL, ev, None)
        sys.monitoring.free_tool_id(self.TOOL)

    def test_r6_astra_07_branch_left_before_del(self):
        ev = []

        class V:
            def __del__(self):
                ev.append("del")

        def work():
            v = V()
            for v in range(1):
                pass

        sys.monitoring.register_callback(
            self.TOOL,
            E.BRANCH_LEFT,
            lambda c, p, d: ev.append("BL") if c is work.__code__ else None,
        )
        sys.monitoring.set_events(self.TOOL, E.BRANCH_LEFT)
        work()
        self.assertEqual(ev, ["BL", "del"])

    def test_branch_left_del_then_elided_try_line_sees_new_var(self):
        ev = []

        class V:
            def __del__(self):
                ev.append("del")

        def work():
            v = V()
            for v in range(1):
                try:
                    x = v
                except Exception:
                    pass
            return x

        base = work.__code__.co_firstlineno
        sys.monitoring.register_callback(
            self.TOOL,
            E.BRANCH_LEFT,
            lambda c, p, d: ev.append(
                ("BL", type(sys._getframe(1).f_locals.get("v")).__name__)
            )
            if c is work.__code__
            else None,
        )
        sys.monitoring.register_callback(
            self.TOOL,
            E.LINE,
            lambda c, ln: ev.append(
                ("LINE", ln - base, type(sys._getframe(1).f_locals.get("v")).__name__)
            )
            if c is work.__code__
            else None,
        )
        sys.monitoring.set_events(self.TOOL, E.BRANCH_LEFT | E.LINE)
        self.assertEqual(work(), 0)
        self.assertEqual(
            ev,
            [
                ("LINE", 1, "NoneType"),
                ("LINE", 2, "V"),
                ("BL", "V"),
                "del",
                ("LINE", 3, "int"),
                ("LINE", 4, "int"),
                ("LINE", 2, "int"),
                ("LINE", 7, "int"),
            ],
        )

    def test_branch_left_callback_exception_cleans_up_stepped_item(self):
        cleaned = []

        class Item:
            def __del__(self):
                cleaned.append("item_del")

        class Boom(Exception):
            pass

        def work():
            v = "old"
            for v in [Item()]:
                pass
            return v

        def on_bl(code, off, dst):
            if code is work.__code__:
                raise Boom("stop")

        sys.monitoring.register_callback(self.TOOL, E.BRANCH_LEFT, on_bl)
        sys.monitoring.set_events(self.TOOL, E.BRANCH_LEFT)
        with self.assertRaises(Boom):
            work()
        self.assertEqual(cleaned, ["item_del"])

    def test_branch_left_callback_redirect_refused_and_cleans_up_item(self):
        cleaned = []
        refused = []

        class Item:
            def __del__(self):
                cleaned.append("item_del")

        def work():
            v = "old"
            for v in [Item()]:
                v = "body"
            return v

        base = work.__code__.co_firstlineno
        jumped = [False]

        def on_bl(code, off, dst):
            if code is work.__code__ and not jumped[0]:
                jumped[0] = True
                try:
                    sys._getframe(1).f_lineno = base + 4
                except ValueError as exc:
                    refused.append(str(exc))

        sys.monitoring.register_callback(self.TOOL, E.BRANCH_LEFT, on_bl)
        sys.monitoring.set_events(self.TOOL, E.BRANCH_LEFT)
        res = work()
        self.assertEqual(res, "body")
        self.assertEqual(len(refused), 1)
        self.assertTrue(refused[0].startswith("PyJIT DIV-JUMP-001:"))
        self.assertEqual(cleaned, ["item_del"])


class TestTierAFrameJumpFixes(unittest.TestCase):
    """Tier-A frame.f_lineno parity fixes: R6-Astra-9, R6-Opus-1, R6-Opus-5."""

    def test_deep_stack_overflow_jump_rejected_ceiling(self):
        """Removing the !bc_analyzed fallback enforces upstream's stack-depth ceiling."""
        def deep_stack():
            log = []
            for a in (1,):
                for b in (1,):
                    for c in (1,):
                        for d in (1,):
                            for e in (1,):
                                for f in (1,):
                                    for g in (1,):
                                        for h in (1,):
                                            for i in (1,):
                                                for j in (1,):
                                                    for k in (1,):
                                                        log.append("L1")
                                                        log.append("L2")
            return log

        base = deep_stack.__code__.co_firstlineno
        done = False
        status = None

        def tr(frame, ev, arg):
            nonlocal done, status
            if ev == "line" and frame.f_code is deep_stack.__code__ and not done and frame.f_lineno - base == 13:
                done = True
                try:
                    frame.f_lineno = base + 14
                    status = "ok"
                except ValueError:
                    status = "ValueError"
            return tr

        sys.settrace(tr)
        try:
            res = deep_stack()
        finally:
            sys.settrace(None)
        self.assertEqual(status, "ValueError")
        self.assertEqual(res, ["L1", "L2"])

    def test_r6_astra_09_comp_in_except_finally_consistent(self):
        """R6-Astra-9: straight-line jump over comprehension inside except+finally.

        Note: upstream CPython 3.16 `main-src/Objects/frameobject.c:1316` has a
        32-bit return-type bug (`static Kind stack_swap` instead of `int64_t`)
        that corrupts stacks >= 11 entries on `SWAP 2`, spuriously rejecting
        this valid same-block jump when nested under `for` + `with`. PyJIT uses
        64-bit `frame_bc_swap` and executes the same-block jump cleanly across
        all tiers with balanced `finally` and `CM.__exit__`.
        """
        log = []

        class CM:
            def __enter__(self):
                log.append("enter")

            def __exit__(self, *a):
                log.append("exit")

        def target():
            x = 10
            for i in range(1):
                with CM():
                    try:
                        raise KeyError(1)
                    except KeyError:
                        log.append(sorted({x + 1 for x in range(3) if x}))
                        log.append(x)
                        raise
                    finally:
                        log.append("fin")

        done, base = False, target.__code__.co_firstlineno

        def trace(f, ev, arg):
            nonlocal done
            if f.f_code is target.__code__ and ev == "line" and not done and f.f_lineno - base == 7:
                done = True
                f.f_lineno = base + 8
                log.append("ok")
            return trace

        sys.settrace(trace)
        try:
            target()
        except KeyError:
            pass
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["enter", "ok", 10, "fin", "exit"])

    def test_r6_opus_1_for_header_self_jump_restarts_loop(self):
        def f():
            out = []
            for i in range(3):
                out.append(i)
            return out

        base = f.__code__.co_firstlineno
        hits = 0

        def tr(frame, ev, arg):
            nonlocal hits
            if ev == "line" and frame.f_code is f.__code__ and frame.f_lineno == base + 2:
                hits += 1
                if hits == 3:
                    frame.f_lineno = base + 2
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(res, [0, 1, 0, 1, 2])

    def test_r6_opus_5_nested_for_back_jump_preserves_try_line_event(self):
        log = []

        def f():
            out = []
            for i in range(2):
                for j in range(2):
                    out.append((i, j))
            try:
                out.append("try")
            finally:
                out.append("fin")
            return out

        base, done = f.__code__.co_firstlineno, False

        def tr(frame, ev, arg):
            nonlocal done
            if ev == "line" and frame.f_code is f.__code__:
                rel = frame.f_lineno - base
                log.append(rel)
                if rel == 4 and not done:
                    done = True
                    frame.f_lineno = base + 2
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(log, [1, 2, 3, 4, 5, 6, 8, 9])
        self.assertEqual(res, ["try", "fin"])


class TestDivJump001Contract(unittest.TestCase):
    """DIV-JUMP-001: exotic cross-scope jumps refuse safely with prefix."""

    def test_r6_astra_08_sibling_with_body_refuses_atomically(self):
        log = []

        class CM:
            def __init__(self, tag):
                self.tag = tag

            def __enter__(self):
                log.append(("enter", self.tag))

            def __exit__(self, *a):
                log.append(("exit", self.tag))

        def target():
            with CM(1):
                log.append(1)
            with CM(2):
                log.append(2)

        done, base = False, target.__code__.co_firstlineno
        err_msg = []

        def trace(f, ev, arg):
            nonlocal done
            if f.f_code is target.__code__ and ev == "line" and not done and f.f_lineno - base == 2:
                done = True
                try:
                    f.f_lineno = base + 4
                    log.append("ok")
                except ValueError as e:
                    err_msg.append(str(e))
                    log.append("ValueError")
            return trace

        sys.settrace(trace)
        try:
            target()
        finally:
            sys.settrace(None)
        self.assertEqual(
            log,
            [("enter", 1), "ValueError", 1, ("exit", 1), ("enter", 2), 2, ("exit", 2)],
        )
        self.assertEqual(len(err_msg), 1)
        self.assertTrue(err_msg[0].startswith("PyJIT DIV-JUMP-001:"))

    def test_r6_opus_2_for_header_to_body_refuses_atomically(self):
        log = []
        err_msg = []

        def f():
            out = []
            for i in range(2):
                out.append(i)
            return out

        base = f.__code__.co_firstlineno
        hits = 0

        def tr(frame, ev, arg):
            nonlocal hits
            if ev == "line" and frame.f_code is f.__code__ and frame.f_lineno == base + 2:
                hits += 1
                if hits == 2:
                    try:
                        frame.f_lineno = base + 3
                        log.append("ok")
                    except ValueError as e:
                        err_msg.append(str(e))
                        log.append("ValueError")
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["ValueError"])
        self.assertEqual(res, [0, 1])
        self.assertEqual(len(err_msg), 1)
        self.assertTrue(err_msg[0].startswith("PyJIT DIV-JUMP-001:"))

    def test_r6_opus_4_sibling_except_star_refuses_atomically(self):
        log = []
        err_msg = []

        def f():
            out = []
            try:
                raise ExceptionGroup("g", [ValueError(1), TypeError(2)])
            except* ValueError as e:
                out.append("v")
            except* TypeError:
                out.append("t")
            return out

        base, done = f.__code__.co_firstlineno, False

        def tr(frame, ev, arg):
            nonlocal done
            if ev == "line" and frame.f_code is f.__code__ and frame.f_lineno == base + 5 and not done:
                done = True
                try:
                    frame.f_lineno = base + 7
                    log.append("ok")
                except ValueError as e:
                    err_msg.append(str(e))
                    log.append("ValueError")
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(log, ["ValueError"])
        self.assertEqual(res, ["v", "t"])
        self.assertEqual(len(err_msg), 1)
        self.assertTrue(err_msg[0].startswith("PyJIT DIV-JUMP-001:"))


class TestDivMon001Contract(unittest.TestCase):
    """DIV-MON-001: word-granular exception offsets, mode-consistent across tiers."""

    TOOL = 4

    def setUp(self):
        sys.monitoring.use_tool_id(self.TOOL, "test_arch_p1c_mon")

    def tearDown(self):
        sys.monitoring.set_events(self.TOOL, 0)
        for ev in (E.RAISE, E.PY_UNWIND, E.EXCEPTION_HANDLED, E.STOP_ITERATION):
            sys.monitoring.register_callback(self.TOOL, ev, None)
        sys.monitoring.free_tool_id(self.TOOL)

    def test_r6_astra_03_pushgetitem_raise_offset_word_granular(self):
        ev = []
        tool = self.TOOL

        class Grid:
            def __getitem__(self, key):
                i, j = key
                if i == 50:
                    sys.monitoring.set_events(tool, E.RAISE | E.EXCEPTION_HANDLED)
                    raise KeyError(key)
                return i + j

        def hot():
            g, t = Grid(), 0
            for i in range(80):
                try:
                    t += g[i, i % 17]
                except KeyError:
                    t ^= 1
            return t

        sys.monitoring.register_callback(
            tool,
            E.RAISE,
            lambda c, p, e: ev.append(("RAISE", p)) if c is hot.__code__ else None,
        )
        sys.monitoring.register_callback(
            tool,
            E.EXCEPTION_HANDLED,
            lambda c, p, e: ev.append(("HANDLED", p)) if c is hot.__code__ else None,
        )
        hot()
        subscr_off = next(
            i.offset for i in dis.get_instructions(hot)
            if i.opname == "BINARY_OP" and i.argrepr == "[]"
        )
        handler_off = next(
            i.offset for i in dis.get_instructions(hot)
            if i.opname == "PUSH_EXC_INFO"
        )
        self.assertEqual(ev, [("RAISE", subscr_off), ("HANDLED", handler_off)])

    def test_r6_astra_05_raise_and_py_unwind_share_call_word_offset(self):
        ev = []

        def fail():
            raise KeyError(1)

        def caller():
            fail()

        for name in ("RAISE", "PY_UNWIND"):
            sys.monitoring.register_callback(
                self.TOOL,
                getattr(E, name),
                lambda c, p, e, n=name: ev.append((n, c.co_name, p))
                if c is caller.__code__
                else None,
            )
        sys.monitoring.set_events(self.TOOL, E.RAISE | E.PY_UNWIND)
        try:
            caller()
        except KeyError:
            pass
        call_off = next(
            i.offset for i in dis.get_instructions(caller) if i.opname == "CALL"
        )
        self.assertEqual(
            ev,
            [("RAISE", "caller", call_off), ("PY_UNWIND", "caller", call_off)],
        )

    def test_r6_astra_06_yield_from_stop_iteration_valid_word_offset(self):
        ev = []

        def child():
            yield 1
            return 2

        def chain():
            r = yield from child()
            yield r

        sys.monitoring.register_callback(
            self.TOOL,
            E.STOP_ITERATION,
            lambda c, p, e: ev.append((c.co_name, p)) if c is chain.__code__ else None,
        )
        sys.monitoring.set_events(self.TOOL, E.STOP_ITERATION)
        self.assertEqual(list(chain()), [1, 2])
        self.assertEqual(len(ev), 1)
        name, off = ev[0]
        self.assertEqual(name, "chain")
        self.assertEqual(off % 2, 0)
        self.assertGreaterEqual(off, 0)
        self.assertLess(off, len(chain.__code__.co_code))
        # Must map to the `r = yield from child()` line.
        yf_line = chain.__code__.co_firstlineno + 1
        line_at_off = next(
            line for start, end, line in chain.__code__.co_lines()
            if start <= off < end
        )
        self.assertEqual(line_at_off, yf_line)


if __name__ == "__main__":
    unittest.main()
