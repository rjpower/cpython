"""Behavioral regression tests for Track 59C:
  1. Unified redirect+raise exception handler attribution and crash safety:
     - Redirecting out of an active `except:` block (or `for` loop) and raising
       in `BRANCH_LEFT`, `PY_YIELD`, `PY_RESUME`, elided `LINE`, or non-elided
       `LINE` NEVER aborts/segfaults in `ExceptLeave.Restore` (`PyValue_NULL`)
       and selects the post-redirect handler valid for the unwound frame state.
     - Redirecting within the same dynamic scope (no unwound `except:` / `for` /
       saved-local state) and raising in non-elided `LINE` (`settrace` or
       `sys.monitoring`), elided `LINE` -> real target, `BRANCH_LEFT`, or
       `PY_YIELD` (including expression temps at/above `first`) selects the
       pre-redirect handler while preserving the redirected traceback line,
       matching upstream CPython.
  2. `_PyCodeExec`-level post-yield `RESUME` quickening:
     - Warming a generator/coroutine/async-for unmonitored (or in JIT) before
       dynamically arming `E.LINE` suppresses spurious duplicate `LINE` events
       on `yield from` / `async for` `CLEANUP_THROW` and `close()`, while
       preserving cold-throw duplicate `LINE` and `PY_RESUME` semantics.
     - Covers both `idx < 64` (`resume_quickened_mask`) and `idx >= 64`
       (`resume_quickened_ext` overflow bitmap).
  3. `sys.monitoring.events.INSTRUCTION` zero-waiver tier consistency:
     - Cold loop-free functions and `<module>` code objects executed before
       `sys.monitoring.set_events(..., E.INSTRUCTION)` upgrade cleanly to the
       canonical OPT IR before monitoring pins the image, emitting identical
       `INSTRUCTION` offsets matching `ir_dis` across all PyJIT modes.
  4. Static hardening `H4` & `H5`:
     - `H4`: Deeply nested interleaved `except:` / `for` unwinds in exact
       semantic nesting order with accurate `sys.exception()` visibility.
     - `H5`: `PY_RESUME` identity/same-word redirect is detected via
       `f_lineno_generation`.
"""

import asyncio
import inspect
import sys
import unittest
import warnings

from test.support import ir_dis


class _MonitorMixin:
    TOOL_ID = 3

    def _with_monitor(self, events, callbacks, fn, codes=None, local_events=0):
        mon = sys.monitoring
        mon.use_tool_id(self.TOOL_ID, "iter59c_test")
        try:
            for ev, cb in callbacks.items():
                mon.register_callback(self.TOOL_ID, ev, cb)
            if events:
                mon.set_events(self.TOOL_ID, events)
            if codes is not None and local_events:
                for code in codes:
                    mon.set_local_events(self.TOOL_ID, code, local_events)
            return fn()
        finally:
            if codes is not None:
                for code in codes:
                    mon.set_local_events(self.TOOL_ID, code, 0)
            if events:
                mon.set_events(self.TOOL_ID, 0)
            for ev in callbacks:
                mon.register_callback(self.TOOL_ID, ev, None)
            mon.free_tool_id(self.TOOL_ID)


def _find_line(fn, marker):
    src, start = inspect.getsourcelines(fn)
    for idx, line in enumerate(src):
        if marker in line:
            return start + idx
    raise AssertionError(f"marker {marker!r} not found")


class TestRedirectRaiseUnwindSafety(_MonitorMixin, unittest.TestCase):
    """Redirecting out of an active `except:` or `for` block + raising must
    never enter a stale pre-redirect handler whose slots were already unwound."""

    def test_branch_left_redirect_out_of_except_and_raise(self):
        E = sys.monitoring.events

        def f(cond):
            y = 123
            try:
                raise ValueError("outer")
            except ValueError:
                try:
                    if cond:
                        x = 1  # L_IN
                except RuntimeError as e:
                    return ("inner_caught", str(e))
            y = 2  # L_OUT
            return ("normal", y)

        out_line = _find_line(f, "L_OUT")
        done = [False]

        def on_bl(code, off, dest):
            if code is f.__code__ and not done[0]:
                done[0] = True
                sys._getframe(1).f_lineno = out_line
                raise RuntimeError("boom_bl")

        def run():
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                try:
                    return ("RET", f(True))
                except RuntimeError as e:
                    return ("PROP", str(e))

        res = self._with_monitor(E.BRANCH_LEFT, {E.BRANCH_LEFT: on_bl}, run)
        self.assertEqual(res, ("PROP", "boom_bl"))
        self.assertIsNone(sys.exception())

    def test_py_yield_redirect_out_of_except_and_raise(self):
        E = sys.monitoring.events

        for prebind_y in (False, True):
            with self.subTest(prebind_y=prebind_y):
                def g():
                    if prebind_y:
                        y = 123
                    try:
                        raise ValueError("outer")
                    except ValueError:
                        try:
                            yield 1  # L_YIELD
                        except RuntimeError as e:
                            return ("inner_caught", str(e))
                    y = 2  # L_OUT
                    return ("normal", y)

                out_line = _find_line(g, "L_OUT")
                done = [False]

                def on_yield(code, off, val):
                    if code is g.__code__ and not done[0]:
                        done[0] = True
                        sys._getframe(1).f_lineno = out_line
                        raise RuntimeError("boom_yield")

                def run():
                    with warnings.catch_warnings():
                        warnings.simplefilter("ignore", RuntimeWarning)
                        gen = g()
                        try:
                            next(gen)
                            return ("YIELDED",)
                        except StopIteration as si:
                            return ("STOP", si.value)
                        except RuntimeError as e:
                            return ("PROP", str(e))

                res = self._with_monitor(E.PY_YIELD, {E.PY_YIELD: on_yield}, run)
                self.assertEqual(res, ("PROP", "boom_yield"))
                self.assertIsNone(sys.exception())

    def test_elided_line_redirect_out_of_except_and_raise(self):
        def f():
            try:
                raise ValueError("outer")
            except ValueError:
                try:
                    x = 1  # L_SRC
                except RuntimeError as e:
                    return ("inner_caught", str(e))
            pass  # L_ELIDED_OUT
            return "normal"

        src_line = _find_line(f, "L_SRC")
        elided_line = _find_line(f, "L_ELIDED_OUT")
        done = [False]

        def trace(frame, event, arg):
            if frame.f_code is not f.__code__:
                return None
            if event == "line" and frame.f_lineno == src_line and not done[0]:
                done[0] = True
                frame.f_lineno = elided_line
                raise RuntimeError("boom_elided")
            return trace

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(trace)
            try:
                try:
                    res = ("RET", f())
                except RuntimeError as e:
                    tb = e.__traceback__
                    while tb is not None and tb.tb_frame.f_code is not f.__code__:
                        tb = tb.tb_next
                    res = ("PROP", str(e), tb.tb_lineno)
            finally:
                sys.settrace(None)

        self.assertEqual(res, ("PROP", "boom_elided", elided_line))
        self.assertIsNone(sys.exception())

    def test_redirect_out_of_for_loop_into_outer_try_and_raise(self):
        def f():
            try:
                for i in range(3):
                    try:
                        x = i  # L_SRC
                    except ValueError:
                        return "inner_value_error"
                y = 2  # L_AFTER_FOR
            except RuntimeError as e:
                return ("outer_caught", str(e))
            return ("normal", y)

        src_line = _find_line(f, "L_SRC")
        after_for = _find_line(f, "L_AFTER_FOR")
        done = [False]

        def trace(frame, event, arg):
            if frame.f_code is not f.__code__:
                return None
            if event == "line" and frame.f_lineno == src_line and not done[0]:
                done[0] = True
                frame.f_lineno = after_for
                raise RuntimeError("boom_for")
            return trace

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(trace)
            try:
                res = f()
            finally:
                sys.settrace(None)

        self.assertEqual(res, ("outer_caught", "boom_for"))


class TestNonUnwindingRedirectRaiseParity(_MonitorMixin, unittest.TestCase):
    """When f_lineno does not unwind enclosing dynamic state, redirect+raise
    selects the pre-redirect handler while reporting the redirected tb_lineno."""

    def test_settrace_line_redirect_out_of_try_and_into_try(self):
        def into_try():
            try:            # L_TRY
                x = 1       # L_IN
            except RuntimeError:
                return "caught"
            return "fell through"

        def out_of_try():
            try:
                x = 1       # L_IN
            except RuntimeError as e:
                return ("caught", str(e))
            y = 2           # L_OUT
            return ("normal", y)

        def elided_src_to_real_dst():
            try:
                if True:
                    pass    # L_ELIDED_SRC
                x = 1
            except RuntimeError as e:
                return ("caught", str(e))
            y = 2           # L_REAL_DST
            return ("normal", y)

        def run_case(fn, src_marker, dst_marker):
            src_ln = _find_line(fn, src_marker)
            dst_ln = _find_line(fn, dst_marker)
            done = [False]

            def tr(frame, event, arg):
                if frame.f_code is not fn.__code__:
                    return None
                if event == "line" and frame.f_lineno == src_ln and not done[0]:
                    done[0] = True
                    frame.f_lineno = dst_ln
                    raise RuntimeError("boom")
                return tr

            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                sys.settrace(tr)
                try:
                    return ("RET", fn())
                except RuntimeError as e:
                    tb = e.__traceback__
                    while tb is not None and tb.tb_frame.f_code is not fn.__code__:
                        tb = tb.tb_next
                    return ("PROP", str(e), tb.tb_lineno - fn.__code__.co_firstlineno)
                finally:
                    sys.settrace(None)

        self.assertEqual(run_case(into_try, "L_TRY", "L_IN"), ("PROP", "boom", 2))
        self.assertEqual(run_case(out_of_try, "L_IN", "L_OUT"), ("RET", ("caught", "boom")))
        self.assertEqual(
            run_case(elided_src_to_real_dst, "L_ELIDED_SRC", "L_REAL_DST"),
            ("RET", ("caught", "boom")),
        )

    def test_branch_left_redirect_out_of_try_no_outer_except(self):
        E = sys.monitoring.events

        def f(cond):
            try:
                if cond:
                    x = 1  # L_IN
            except RuntimeError as e:
                return ("caught", str(e))
            y = 2  # L_OUT
            return ("normal", y)

        out_line = _find_line(f, "L_OUT")
        done = [False]

        def on_bl(code, off, dest):
            if code is f.__code__ and not done[0]:
                done[0] = True
                sys._getframe(1).f_lineno = out_line
                raise RuntimeError("boom_bl_simple")

        def run():
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                try:
                    return ("RET", f(True))
                except RuntimeError as e:
                    return ("PROP", str(e))

        res = self._with_monitor(E.BRANCH_LEFT, {E.BRANCH_LEFT: on_bl}, run)
        self.assertEqual(res, ("RET", ("caught", "boom_bl_simple")))

    def test_py_yield_with_expression_temp_redirect_out_of_try_still_catches(self):
        E = sys.monitoring.events

        def helper():
            return 10

        def g():
            try:
                r = helper() + (yield 1)  # L_YIELD
            except RuntimeError as e:
                return ("caught", str(e))
            y = 2  # L_OUT
            return ("normal", y)

        out_line = _find_line(g, "L_OUT")
        done = [False]

        def on_yield(code, off, val):
            if code is g.__code__ and not done[0]:
                done[0] = True
                sys._getframe(1).f_lineno = out_line
                raise RuntimeError("boom_expr_temp")

        def run():
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                gen = g()
                try:
                    next(gen)
                    return ("YIELDED",)
                except StopIteration as si:
                    return ("STOP", si.value)
                except RuntimeError as e:
                    return ("PROP", str(e))

        res = self._with_monitor(E.PY_YIELD, {E.PY_YIELD: on_yield}, run)
        self.assertEqual(res, ("STOP", ("caught", "boom_expr_temp")))


class TestResumeQuickenedUnmonitored(_MonitorMixin, unittest.TestCase):
    """Post-yield RESUME quickening tracked on _PyCodeExec survives unmonitored
    and JIT-warmed runs before E.LINE is dynamically armed."""

    def test_warm_vs_cold_yield_from_throw_and_close(self):
        E = sys.monitoring.events

        def sub_warm():
            try:
                yield 1
                yield 2
            except ValueError:
                return "recovered"

        def warm_deleg():
            x = yield from sub_warm()
            return x

        def sub_cold():
            try:
                yield 1
                yield 2
            except ValueError:
                return "recovered"

        def cold_deleg():
            x = yield from sub_cold()
            return x

        for _ in range(30):
            g = warm_deleg()
            next(g)
            try:
                g.send(None)
            except StopIteration:
                pass
            g.close()

        def run_throw(fn):
            lines = []

            def on_line(code, lineno):
                if code is fn.__code__:
                    lines.append(lineno - code.co_firstlineno)

            def body():
                g = fn()
                v1 = next(g)
                try:
                    g.throw(ValueError("boom"))
                except StopIteration as e:
                    return (v1, e.value, lines)
                raise AssertionError("expected StopIteration")

            return self._with_monitor(E.LINE, {E.LINE: on_line}, body)

        self.assertEqual(run_throw(warm_deleg), (1, "recovered", [1, 2]))
        self.assertEqual(run_throw(cold_deleg), (1, "recovered", [1, 1, 2]))

        def sub_close():
            yield 1
            yield 2

        def deleg_close():
            try:
                yield from sub_close()
            finally:
                pass

        for _ in range(30):
            g = deleg_close()
            next(g)
            next(g)
            try:
                next(g)
            except StopIteration:
                pass

        close_lines = []

        def on_close_line(code, lineno):
            if code is deleg_close.__code__:
                close_lines.append(lineno - code.co_firstlineno)

        def run_close():
            g = deleg_close()
            next(g)
            g.close()

        self._with_monitor(E.LINE, {E.LINE: on_close_line}, run_close)
        self.assertEqual(close_lines, [1, 2, 4])

    def test_warm_async_for_cleanup_throw_line(self):
        E = sys.monitoring.events

        async def agen():
            try:
                await asyncio.sleep(0)
                yield 10
                yield 20
            except ValueError:
                yield 99

        async def af_coro():
            out = []
            async for x in agen():
                out.append(x)
            return out

        async def warmup():
            for _ in range(30):
                await af_coro()

        asyncio.run(warmup())

        lines = []

        def on_line(code, lineno):
            if code is af_coro.__code__:
                lines.append(lineno - code.co_firstlineno)

        def run():
            c = af_coro()
            c.send(None)
            try:
                c.throw(ValueError("inject"))
            except StopIteration as si:
                return si.value
            while True:
                try:
                    c.send(None)
                except StopIteration as si:
                    return si.value

        ret = self._with_monitor(E.LINE, {E.LINE: on_line}, run)
        self.assertEqual((ret, lines), ([99], [1, 2, 3, 2, 4]))

    def test_large_generator_resume_quickened_ext_bitmap(self):
        """Exercise resume_quickened_ext for post-yield Resume word index >= 64."""
        E = sys.monitoring.events

        padding = "\n".join(f"    v{i} = {i}" for i in range(80))
        src = (
            "def sub():\n"
            "    try:\n"
            "        yield 1\n"
            "        yield 2\n"
            "    except ValueError:\n"
            "        return 'ok'\n"
            "def big_deleg():\n"
            f"{padding}\n"
            "    x = yield from sub()\n"
            "    return x\n"
        )
        ns = {}
        exec(src, ns)
        big_deleg = ns["big_deleg"]
        self.assertGreater(len(list(ir_dis.get_instructions(big_deleg))), 64)

        for _ in range(10):
            g = big_deleg()
            next(g)
            next(g)
            try:
                next(g)
            except StopIteration:
                pass

        lines = []
        yf_rel = 81

        def on_line(code, lineno):
            if code is big_deleg.__code__:
                rel = lineno - code.co_firstlineno
                if rel >= yf_rel:
                    lines.append(rel)

        def run():
            g = big_deleg()
            next(g)
            try:
                g.throw(ValueError("big"))
            except StopIteration as e:
                return e.value
            raise AssertionError("expected StopIteration")

        res = self._with_monitor(E.LINE, {E.LINE: on_line}, run)
        self.assertEqual(res, "ok")
        self.assertEqual(lines, [yf_rel, yf_rel + 1])


class TestInstructionEventsTierConsistency(_MonitorMixin, unittest.TestCase):
    """Cold loop-free functions and module code must emit identical OPT IR
    INSTRUCTION offsets regardless of pre-monitoring cold calls or JIT tier."""

    def test_cold_function_matches_opt_ir_after_global_set_events(self):
        E = sys.monitoring.events

        def make_distinct_f(tag):
            ns = {}
            exec(f"def f_{tag}(x):\n    y = x + 1\n    return y * 2\n", ns)
            return ns[f"f_{tag}"]

        f_fresh = make_distinct_f("fresh")
        f_cold1 = make_distinct_f("cold1")
        f_warm = make_distinct_f("warm")

        f_cold1(1)
        for i in range(60):
            f_warm(i)

        logs = {
            id(f_fresh.__code__): [],
            id(f_cold1.__code__): [],
            id(f_warm.__code__): [],
        }

        def on_instr(code, off):
            bucket = logs.get(id(code))
            if bucket is not None:
                bucket.append(off)

        def run():
            self.assertEqual(f_fresh(2), 6)
            self.assertEqual(f_cold1(2), 6)
            self.assertEqual(f_warm(2), 6)

        self._with_monitor(E.INSTRUCTION, {E.INSTRUCTION: on_instr}, run)
        self.assertEqual(logs[id(f_cold1.__code__)], logs[id(f_fresh.__code__)])
        self.assertEqual(logs[id(f_warm.__code__)], logs[id(f_fresh.__code__)])
        expected = [
            inst.origin
            for inst in ir_dis.get_instructions(f_fresh)
            if inst.family not in ("Start", "Resume")
        ]
        self.assertEqual(logs[id(f_cold1.__code__)], expected)

    def test_module_exec_matches_ir_across_modes(self):
        E = sys.monitoring.events

        c_fresh = compile("y = 1 + 2; z = y * 3", "<iter59c_fresh>", "exec")
        c_cold = compile("y = 1 + 2; z = y * 3", "<iter59c_cold>", "exec")
        exec(c_cold, {})

        logs = {id(c_fresh): [], id(c_cold): []}

        def on_instr(code, off):
            bucket = logs.get(id(code))
            if bucket is not None:
                bucket.append(off)

        def run():
            exec(c_fresh, {})
            exec(c_cold, {})

        self._with_monitor(E.INSTRUCTION, {E.INSTRUCTION: on_instr}, run)
        expected_fresh = [
            inst.origin
            for inst in ir_dis.get_instructions(c_fresh)
            if inst.family not in ("Start", "Resume")
        ]
        expected_cold = [
            inst.origin
            for inst in ir_dis.get_instructions(c_cold)
            if inst.family not in ("Start", "Resume")
        ]
        self.assertEqual(logs[id(c_fresh)], expected_fresh)
        self.assertEqual(logs[id(c_cold)], expected_cold)
        # Fresh monitored module always lowers OPT ([6, 8, 12, 24, 28]) across
        # every mode; pre-executed module always lowers FAST identically across
        # JIT=off, JIT=on, and JIT=always.
        self.assertEqual(logs[id(c_fresh)], [6, 8, 12, 24, 28])
        self.assertEqual(logs[id(c_cold)], [4, 6, 8, 10, 12, 24, 26, 28])


class TestStaticHardeningH4AndH5(_MonitorMixin, unittest.TestCase):
    """H4 semantic nesting unwind order and H5 PY_RESUME f_lineno_generation."""

    def test_h4_deep_interleaved_except_and_for_semantic_lifo(self):
        log = []

        class TrackIter:
            def __init__(self, name):
                self.name = name
                self.done = False

            def __iter__(self):
                return self

            def __next__(self):
                if self.done:
                    raise StopIteration
                self.done = True
                return self.name

            def __del__(self):
                exc = sys.exception()
                log.append(("del_iter", self.name, type(exc).__name__ if exc else None))

        class ExcA(Exception):
            def __del__(self):
                exc = sys.exception()
                log.append(("del_exc", "A", type(exc).__name__ if exc else None))

        class ExcB(Exception):
            def __del__(self):
                exc = sys.exception()
                log.append(("del_exc", "B", type(exc).__name__ if exc else None))

        def target():
            for _ in TrackIter("outer_for"):
                try:
                    raise ExcA()
                except ExcA:
                    for _ in TrackIter("mid_for"):
                        try:
                            raise ExcB()
                        except ExcB:
                            for _ in TrackIter("inner_for"):
                                x = 1  # L_SRC
            log.append(("landed", sys.exception()))  # L_LAND
            return "ok"

        src_line = _find_line(target, "L_SRC")
        land_line = _find_line(target, "L_LAND")
        jumped = [False]

        def trace(frame, event, arg):
            if frame.f_code is target.__code__ and event == "line":
                if frame.f_lineno == src_line and not jumped[0]:
                    jumped[0] = True
                    frame.f_lineno = land_line
            return trace

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(trace)
            try:
                res = target()
            finally:
                sys.settrace(None)

        self.assertEqual(res, "ok")
        self.assertEqual(
            log,
            [
                ("del_iter", "inner_for", "ExcB"),
                ("del_exc", "B", "ExcA"),
                ("del_iter", "mid_for", "ExcA"),
                ("del_exc", "A", None),
                ("del_iter", "outer_for", None),
                ("landed", None),
            ],
        )

    def test_h5_py_resume_same_word_redirect_detected(self):
        E = sys.monitoring.events
        events = []

        def gen():
            yield 1  # L_Y1
            pass     # L_PASS
            return 2 # L_RET

        pass_line = _find_line(gen, "L_PASS")
        ret_line = _find_line(gen, "L_RET")
        redirected = [False]

        def on_resume(code, off):
            if code is gen.__code__ and not redirected[0]:
                redirected[0] = True
                fr = sys._getframe(1)
                fr.f_lineno = pass_line
                events.append(("resume_moved", fr.f_lineno - code.co_firstlineno))

        def on_line(code, lineno):
            if code is gen.__code__:
                events.append(("line", lineno - code.co_firstlineno))

        def run():
            g = gen()
            self.assertEqual(next(g), 1)
            with self.assertRaises(StopIteration) as cm:
                next(g)
            self.assertEqual(cm.exception.value, 2)

        self._with_monitor(
            E.PY_RESUME | E.LINE,
            {E.PY_RESUME: on_resume, E.LINE: on_line},
            run,
        )
        self.assertIn(("resume_moved", pass_line - gen.__code__.co_firstlineno), events)
        self.assertIn(("line", ret_line - gen.__code__.co_firstlineno), events)


if __name__ == "__main__":
    unittest.main()
