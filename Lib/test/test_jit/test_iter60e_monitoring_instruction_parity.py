"""Behavioral regression tests for Track 60E:
  1. Permanent structural elimination of INSTRUCTION FAST-vs-OPT tier mismatch
     via lazily cached `opt_instr_mask` on FAST_LOWERED `_PyCodeExec`:
     - `sys._getframe()` pinning FAST before `set_events(E.INSTRUCTION)`
     - `set_local_events(E.INSTRUCTION)` and `set_events(E.INSTRUCTION)` while a
       FAST frame is live on the stack (parity for BOTH the active live frame
       and all subsequent calls)
     - `_PyRop_CallEx` with empty/NULL kwargs, prior-exception frame pinning,
       `<frozen importlib.*>` (both function and module-level code), and
       `sys.settrace` with `f_trace_opcodes=True`
     - `DISABLE` return value and `restart_events()` on pinned FAST execs,
       including bytecode offsets where OPT compaction emits multiple words.
  2. Redirect-raise exception handler fixes and `unwind_aborted` hardening:
     - `post_redirect_handler()` resolves elided `pass` / `try:` lines via
       their true target bytecode unit (propagating when outside any `try:`,
       catching in an outer `try:` when nested, never wrongly caught by a
       following sibling `try:`).
     - `resolve_redirect_error_handler()` accumulates cumulative minimum
       unwound slot across >= 2 unwinding `f_lineno` redirects within a single
       observer callback (`sys.settrace` and `sys.monitoring`).
     - `unwind_aborted` records unwind generation + invalidates `min_unwound_slot`
       when a re-entrant `f_lineno` inside `__del__` aborts an in-flight unwind.
  3. `resume_quickened` completeness:
     - Toggling `E.PY_RESUME` (global, local, or `DISABLE`) clears
       `resume_quickened_mask` and `resume_quickened_ext` (including idx >= 64).
     - Method-JIT pinned-chain `gen_drain_resume()` quickens `root_frame`'s
       post-yield `Resume` as well as `*pinned_leaf`'s.
"""

import inspect
import sys
import unittest
import warnings


class _MonitorMixin:
    TOOL_ID = 4

    def _with_monitor(self, events, callbacks, fn, codes=None, local_events=0):
        mon = sys.monitoring
        mon.use_tool_id(self.TOOL_ID, "iter60e_test")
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


def _opt_instruction_offsets(src, func_name, call_args):
    """Run a freshly compiled function with local INSTRUCTION armed before its
    very first call (so it lowers/upgrades to OPT) and return the canonical
    OPT INSTRUCTION offset stream."""
    ns = {}
    exec(compile(src, "<opt_oracle>", "exec"), ns)
    fn = ns[func_name]
    code = fn.__code__
    # Force OPT lowering by running a hot loop or arming monitoring on a code
    # object containing a backward jump? Simpler: we compare against a fresh
    # copy where monitoring is armed BEFORE any cold call — wait: _PyCode_GetIR
    # inside set_local_events lowers fresh code, then _PyCode_TryUpgradeToOpt
    # upgrades it to OPT because it has no live frames and isn't pinned!
    mon = sys.monitoring
    E = mon.events
    tool = 5
    offs = []
    mon.use_tool_id(tool, "iter60e_opt_oracle")
    try:
        mon.register_callback(tool, E.INSTRUCTION, lambda c, o: offs.append(o))
        mon.set_local_events(tool, code, E.INSTRUCTION)
        fn(*call_args)
    finally:
        mon.set_local_events(tool, code, 0)
        mon.register_callback(tool, E.INSTRUCTION, None)
        mon.free_tool_id(tool)
    return offs


class TestInstructionFastOptParity(_MonitorMixin, unittest.TestCase):
    def test_getframe_pinned_fast_instruction_parity(self):
        E = sys.monitoring.events
        src = (
            "import sys\n"
            "def f_getframe(a, b):\n"
            "    sys._getframe()\n"
            "    c = a + b\n"
            "    d = c * 2\n"
            "    if d > 3:\n"
            "        e = d - 1\n"
            "    else:\n"
            "        e = d + 1\n"
            "    return (a, b, c, d, e)\n"
        )
        expected = _opt_instruction_offsets(src, "f_getframe", (1, 2))

        ns = {}
        exec(compile(src, "<getframe_pinned>", "exec"), ns)
        f_getframe = ns["f_getframe"]
        # Cold call materializes PyFrameObject -> pins FAST under JIT=on
        f_getframe(1, 2)

        offs = []
        self._with_monitor(
            E.INSTRUCTION,
            {E.INSTRUCTION: lambda c, o: offs.append(o) if c is f_getframe.__code__ else None},
            lambda: f_getframe(1, 2),
        )
        self.assertEqual(offs, expected)

    def test_local_live_fast_frame_instruction_parity(self):
        E = sys.monitoring.events
        mon = sys.monitoring

        def make_pair():
            offs = []

            def arm(code):
                mon.set_local_events(self.TOOL_ID, code, E.INSTRUCTION)

            def f(a, b, do_arm):
                if do_arm:
                    arm(f.__code__)
                c = a + b
                d = c * 2
                if d > 3:
                    e = d - 1
                else:
                    e = d + 1
                return (a, b, c, d, e)

            return f, offs

        # Oracle: arm BEFORE first call (upgrades to OPT cleanly), measure
        # offsets from after `if do_arm:` (second call with do_arm=False) and
        # mid-call arming on an already-OPT function.
        f_live, offs = make_pair()
        mon.use_tool_id(self.TOOL_ID, "iter60e_live_local")
        try:
            mon.register_callback(self.TOOL_ID, E.INSTRUCTION, lambda c, o: offs.append(o))
            f_live(1, 2, False)  # cold FAST lowering
            f_live(1, 2, True)   # arm local INSTRUCTION while FAST frame is live
            first_fast = list(offs)
            offs.clear()
            f_live(3, 4, False)  # subsequent call on same pinned FAST exec
            second_fast = list(offs)
        finally:
            mon.set_local_events(self.TOOL_ID, f_live.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.INSTRUCTION, None)
            mon.free_tool_id(self.TOOL_ID)

        # Build an OPT oracle for the exact same function body: warm it enough
        # or compare against a copy upgraded via global monitoring before call.
        f_opt, offs_opt = make_pair()
        mon.use_tool_id(self.TOOL_ID, "iter60e_live_opt")
        try:
            # Force OPT before calling by toggling a local event on a fresh code
            mon.set_local_events(self.TOOL_ID, f_opt.__code__, E.LINE)
            mon.set_local_events(self.TOOL_ID, f_opt.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.INSTRUCTION, lambda c, o: offs_opt.append(o))
            f_opt(1, 2, True)
            first_opt = list(offs_opt)
            offs_opt.clear()
            f_opt(3, 4, False)
            second_opt = list(offs_opt)
        finally:
            mon.set_local_events(self.TOOL_ID, f_opt.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.INSTRUCTION, None)
            mon.free_tool_id(self.TOOL_ID)

        self.assertEqual(first_fast, first_opt)
        self.assertEqual(second_fast, second_opt)

    def test_global_live_fast_frame_instruction_parity(self):
        E = sys.monitoring.events
        mon = sys.monitoring

        def run_case(force_opt_first):
            log_live = []

            def arm():
                mon.set_events(self.TOOL_ID, E.INSTRUCTION)

            def f(x, do_arm):
                if do_arm:
                    arm()
                y = x + 1
                return y * 2

            mon.use_tool_id(self.TOOL_ID, "iter60e_global_live")
            try:
                if force_opt_first:
                    mon.set_local_events(self.TOOL_ID, f.__code__, E.LINE)
                    mon.set_local_events(self.TOOL_ID, f.__code__, 0)
                mon.register_callback(
                    self.TOOL_ID, E.INSTRUCTION,
                    lambda c, o: log_live.append(o) if c is f.__code__ else None,
                )
                f(1, True)
                log_live.append("|")
                f(2, False)
            finally:
                mon.set_events(self.TOOL_ID, 0)
                mon.register_callback(self.TOOL_ID, E.INSTRUCTION, None)
                mon.free_tool_id(self.TOOL_ID)
            return log_live

        self.assertEqual(run_case(False), run_case(True))

    def test_callex_exc_pin_and_frozen_importlib_parity(self):
        E = sys.monitoring.events

        # 1. _PyRop_CallEx with empty/NULL kwargs
        src1 = (
            "def f_callex(x):\n"
            "    a = x + 1\n"
            "    b = a * 2\n"
            "    return b\n"
        )
        expected1 = _opt_instruction_offsets(src1, "f_callex", (2,))
        ns1 = {}
        exec(compile(src1, "<callex>", "exec"), ns1)
        f_callex = ns1["f_callex"]
        f_callex(1)
        log1 = []
        self._with_monitor(
            E.INSTRUCTION,
            {E.INSTRUCTION: lambda c, o: log1.append(o) if c is f_callex.__code__ else None},
            lambda: f_callex(*(2,)),
        )
        self.assertEqual(log1, expected1)

        # 2. Prior caught exception pins FAST image via _PyFrame_MakeAndSetFrameObject
        src2 = (
            "def f_exc(flag):\n"
            "    if flag:\n"
            "        1 / 0\n"
            "    a = 1 + 2\n"
            "    b = a * 3\n"
            "    return b\n"
        )
        expected2 = _opt_instruction_offsets(src2, "f_exc", (False,))
        ns2 = {}
        exec(compile(src2, "<exc_pin>", "exec"), ns2)
        f_exc = ns2["f_exc"]
        try:
            f_exc(True)
        except ZeroDivisionError:
            pass
        log2 = []
        self._with_monitor(
            E.INSTRUCTION,
            {E.INSTRUCTION: lambda c, o: log2.append(o) if c is f_exc.__code__ else None},
            lambda: f_exc(False),
        )
        self.assertEqual(log2, expected2)

        # 3. "<frozen importlib." filename pins FAST under JIT=on
        src3 = (
            "def f_imp(x):\n"
            "    a = x + 1\n"
            "    b = a * 2\n"
            "    return b\n"
        )
        expected3 = _opt_instruction_offsets(src3, "f_imp", (2,))
        ns3 = {}
        exec(compile(src3, "<frozen importlib.iter60e>", "exec"), ns3)
        f_imp = ns3["f_imp"]
        f_imp(1)
        log3 = []
        self._with_monitor(
            0,
            {E.INSTRUCTION: lambda c, o: log3.append(o) if c is f_imp.__code__ else None},
            lambda: f_imp(2),
            codes=[f_imp.__code__],
            local_events=E.INSTRUCTION,
        )
        self.assertEqual(log3, expected3)

        # 4. Non-CO_OPTIMIZED module code with "<frozen importlib." filename
        # lowers identically (FAST) across all modes when pre-executed.
        mod_src = "x = 1\ny = x + 2\nz = y * 3\n"
        mod_norm_code = compile(mod_src, "<mod_norm>", "exec")
        mod_imp_code = compile(mod_src, "<frozen importlib.iter60e_mod>", "exec")
        exec(mod_norm_code, {})  # cold FAST lower across all modes
        exec(mod_imp_code, {})   # cold FAST lower across all modes
        norm_mod_log = []
        imp_mod_log = []
        self._with_monitor(
            0,
            {E.INSTRUCTION: lambda c, o: norm_mod_log.append(o)},
            lambda: exec(mod_norm_code, {}),
            codes=[mod_norm_code],
            local_events=E.INSTRUCTION,
        )
        self._with_monitor(
            0,
            {E.INSTRUCTION: lambda c, o: imp_mod_log.append(o)},
            lambda: exec(mod_imp_code, {}),
            codes=[mod_imp_code],
            local_events=E.INSTRUCTION,
        )
        self.assertEqual(imp_mod_log, norm_mod_log)

    def test_settrace_f_trace_opcodes_parity(self):
        src = (
            "def h(x):\n"
            "    y = x + 1\n"
            "    return y * 2\n"
        )
        expected = _opt_instruction_offsets(src, "h", (2,))

        ns = {}
        exec(compile(src, "<settrace_op>", "exec"), ns)
        h = ns["h"]
        h(1)  # cold FAST call

        log_tr = []

        def tr(frame, event, arg):
            if frame.f_code is h.__code__:
                frame.f_trace_opcodes = True
                if event == "opcode":
                    log_tr.append(frame.f_lasti)
            return tr

        sys.settrace(tr)
        try:
            h(2)
        finally:
            sys.settrace(None)
        self.assertEqual(log_tr, expected)

    def test_instruction_disable_and_restart_on_pinned_fast(self):
        E = sys.monitoring.events
        mon = sys.monitoring
        src = (
            "import sys\n"
            "def pack(a, b, c):\n"
            "    sys._getframe()\n"
            "    x = a + 1\n"
            "    y = b + 2\n"
            "    z = c + 3\n"
            "    return (a, b, c, x, y, z)\n"
        )
        expected = _opt_instruction_offsets(src, "pack", (1, 2, 3))

        ns = {}
        exec(compile(src, "<disable_pinned>", "exec"), ns)
        pack = ns["pack"]
        pack(1, 2, 3)  # pin FAST

        seen = []

        def cb(code, off):
            if code is pack.__code__:
                seen.append(off)
                return mon.DISABLE

        def run():
            pack(1, 2, 3)
            first = list(seen)
            seen.clear()
            pack(1, 2, 3)
            second = list(seen)
            mon.restart_events()
            pack(1, 2, 3)
            third = list(seen)
            return first, second, third

        first, second, third = self._with_monitor(
            0,
            {E.INSTRUCTION: cb},
            run,
            codes=[pack.__code__],
            local_events=E.INSTRUCTION,
        )
        # Returning DISABLE on an E.INSTRUCTION event disables every sibling
        # register-IR word lowered from the same bytecode offset immediately
        # (R18-Opus #2), so each distinct bytecode offset fires at most once.
        expected_unique = list(dict.fromkeys(expected))
        self.assertEqual(first, expected_unique)
        self.assertEqual(second, [])
        self.assertEqual(third, expected_unique)


class TestRedirectRaiseFixes(_MonitorMixin, unittest.TestCase):
    def test_post_redirect_elided_pass_and_try2_propagates(self):
        def f():
            try:
                raise ValueError("v")
            except ValueError:
                try:
                    x = 1  # L_IN
                except RuntimeError:
                    return "inner"
            pass           # L_PASS
            try:           # L_TRY2
                y = 2
            except RuntimeError:
                return "WRONG_CAUGHT_BY_TRY2"
            return "ok"

        in_line = _find_line(f, "L_IN")
        for tag in ("L_PASS", "L_TRY2"):
            target_line = _find_line(f, tag)
            with self.subTest(target=tag):
                done = [False]

                def tr(fr, ev, arg):
                    if fr.f_code is f.__code__ and ev == "line" and fr.f_lineno == in_line and not done[0]:
                        done[0] = True
                        fr.f_lineno = target_line
                        raise RuntimeError("boom")
                    return tr

                with warnings.catch_warnings():
                    warnings.simplefilter("ignore", RuntimeWarning)
                    sys.settrace(tr)
                    try:
                        with self.assertRaisesRegex(RuntimeError, "boom"):
                            f()
                    finally:
                        sys.settrace(None)

    def test_post_redirect_elided_pass_nested_in_outer_try(self):
        def f():
            try:
                try:
                    raise ValueError("v")
                except ValueError:
                    try:
                        x = 1  # L_IN
                    except RuntimeError:
                        return "inner"
                pass           # L_PASS
                try:           # L_TRY2
                    y = 2
                except RuntimeError:
                    return "WRONG_CAUGHT_BY_TRY2"
            except RuntimeError:
                return "OUTER_CAUGHT"
            return "ok"

        in_line = _find_line(f, "L_IN")
        # L_PASS is covered by the outer try's exception table entry, whereas
        # CPython's bytecode compiler leaves the bare `try:` NOP (L_TRY2)
        # outside both the outer and inner try ranges.
        for tag, expected_caught in (("L_PASS", True), ("L_TRY2", False)):
            target_line = _find_line(f, tag)
            with self.subTest(target=tag):
                done = [False]

                def tr(fr, ev, arg):
                    if fr.f_code is f.__code__ and ev == "line" and fr.f_lineno == in_line and not done[0]:
                        done[0] = True
                        fr.f_lineno = target_line
                        raise RuntimeError("boom")
                    return tr

                with warnings.catch_warnings():
                    warnings.simplefilter("ignore", RuntimeWarning)
                    sys.settrace(tr)
                    try:
                        if expected_caught:
                            self.assertEqual(f(), "OUTER_CAUGHT")
                        else:
                            with self.assertRaisesRegex(RuntimeError, "boom"):
                                f()
                    finally:
                        sys.settrace(None)

    def test_double_unwinding_redirect_raise_settrace_and_monitoring(self):
        E = sys.monitoring.events

        def f():
            try:
                for a in [1]:
                    for b in [2]:
                        x = 1           # SITE
                    y = 2               # MID
                q = 0
                try:
                    z = 3               # LAND
                except KeyError:
                    return "inner"
            except KeyError:
                return "outer"
            return "done"

        site = _find_line(f, "SITE")
        mid = _find_line(f, "MID")
        land = _find_line(f, "LAND")

        # 1. sys.settrace
        armed = [True]

        def tracer(fr, ev, arg):
            if fr.f_code is not f.__code__:
                return None
            if ev == "line" and fr.f_lineno == site and armed[0]:
                armed[0] = False
                fr.f_lineno = mid
                fr.f_lineno = land
                raise KeyError("k")
            return tracer

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(tracer)
            try:
                self.assertEqual(f(), "outer")
            finally:
                sys.settrace(None)

        # 2. sys.monitoring
        armed[0] = True

        def on_line(c, ln):
            if c is f.__code__ and ln == site and armed[0]:
                armed[0] = False
                fr = sys._getframe(1)
                fr.f_lineno = mid
                fr.f_lineno = land
                raise KeyError("k")

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            res = self._with_monitor(
                0,
                {E.LINE: on_line},
                f,
                codes=[f.__code__],
                local_events=E.LINE,
            )
        self.assertEqual(res, "outer")

    def test_double_redirect_first_unwinds_except_second_unwinds_for(self):
        """If the first redirect unwinds an enclosing `except:` and the second
        unwinds only a `for` loop, cumulative min_unwound_slot must stay -1 so
        the stale inner handler is NOT entered."""
        def f():
            for a in [1]:
                try:
                    raise ValueError("v")
                except ValueError:
                    try:
                        x = 1  # SITE
                    except KeyError:
                        return "stale_inner"
                y = 2  # MID (exits except ValueError, stays inside for a)
            try:
                z = 3  # LAND (exits for a, lands inside unrelated try)
            except KeyError:
                return "landing_try"
            return "done"

        site = _find_line(f, "SITE")
        mid = _find_line(f, "MID")
        land = _find_line(f, "LAND")
        armed = [True]

        def tr(fr, ev, arg):
            if fr.f_code is f.__code__ and ev == "line" and fr.f_lineno == site and armed[0]:
                armed[0] = False
                fr.f_lineno = mid
                fr.f_lineno = land
                raise KeyError("k")
            return tr

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(tr)
            try:
                self.assertEqual(f(), "landing_try")
            finally:
                sys.settrace(None)

    def test_reentrant_del_unwind_aborted_tracking(self):
        """Re-entrant f_lineno inside __del__ during unwind must preserve unwind
        tracking even when the outer unwind exits via `unwind_aborted`."""
        holder = []

        class ReentrantIter:
            def __init__(self, target_line):
                self.target_line = target_line
                self.done = False

            def __iter__(self):
                return self

            def __next__(self):
                if self.done:
                    raise StopIteration
                self.done = True
                return 1

            def __del__(self):
                if holder:
                    fr = holder.pop()
                    fr.f_lineno = self.target_line

        def f():
            try:
                raise ValueError("v")
            except ValueError:
                try:
                    for x in ReentrantIter(land_line):
                        a = x  # SITE
                except RuntimeError:
                    return "stale_inner"
            b = 1  # MID
            c = 2  # LAND
            return "done"

        site_line = _find_line(f, "SITE")
        mid_line = _find_line(f, "MID")
        land_line = _find_line(f, "LAND")
        armed = [True]

        def tr(fr, ev, arg):
            if fr.f_code is f.__code__ and ev == "line" and fr.f_lineno == site_line and armed[0]:
                armed[0] = False
                holder.append(fr)
                fr.f_lineno = mid_line
                raise RuntimeError("reentrant_boom")
            return tr

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(tr)
            try:
                with self.assertRaisesRegex(RuntimeError, "reentrant_boom"):
                    f()
            finally:
                sys.settrace(None)
                holder.clear()


class TestResumeQuickenedCompleteness(_MonitorMixin, unittest.TestCase):
    def test_resume_quickened_cleared_on_py_resume_toggle(self):
        mon = sys.monitoring
        E = mon.events

        class CM:
            def __enter__(self):
                return self

            def __exit__(self, tp, val, tb):
                return tp is ValueError

        def g():
            while True:
                with CM(): yield 1

        code = g.__code__
        log = []
        mon.use_tool_id(self.TOOL_ID, "iter60e_resume_toggle")
        try:
            mon.register_callback(
                self.TOOL_ID, E.LINE,
                lambda c, ln: log.append(ln - c.co_firstlineno) if c is code else None,
            )
            mon.register_callback(self.TOOL_ID, E.PY_RESUME, lambda c, off: None)
            for mode in ("global_PY_RESUME", "local_PY_RESUME"):
                with self.subTest(mode=mode):
                    mon.set_events(self.TOOL_ID, E.LINE)
                    it = g()
                    next(it)
                    next(it)
                    next(it)  # quickens post-yield RESUME
                    if mode == "global_PY_RESUME":
                        mon.set_events(self.TOOL_ID, E.LINE | E.PY_RESUME)
                        next(it)
                        mon.set_events(self.TOOL_ID, E.LINE)
                    else:
                        mon.set_local_events(self.TOOL_ID, code, E.PY_RESUME)
                        next(it)
                        mon.set_local_events(self.TOOL_ID, code, 0)
                    log.clear()
                    it.throw(ValueError)
                    self.assertEqual(log, [2, 1, 2])
                    it.close()
        finally:
            mon.set_local_events(self.TOOL_ID, code, 0)
            mon.set_events(self.TOOL_ID, 0)
            mon.register_callback(self.TOOL_ID, E.LINE, None)
            mon.register_callback(self.TOOL_ID, E.PY_RESUME, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_resume_quickened_ext_cleared_on_toggle(self):
        """Also verify clearing `resume_quickened_ext` when post-yield Resume
        word index >= 64."""
        mon = sys.monitoring
        E = mon.events

        class CM:
            def __enter__(self):
                return self

            def __exit__(self, tp, val, tb):
                return tp is ValueError

        padding = "\n".join(f"    v = v + {i}" for i in range(1, 50))
        src = (
            "def g_big(CM):\n"
            "    v = 0\n"
            f"{padding}\n"
            "    while True:\n"
            "        with CM(): yield v\n"
        )
        ns = {}
        exec(compile(src, "<resume_ext>", "exec"), ns)
        g_big = ns["g_big"]
        code = g_big.__code__
        log = []
        mon.use_tool_id(self.TOOL_ID, "iter60e_resume_ext")
        try:
            mon.register_callback(
                self.TOOL_ID, E.LINE,
                lambda c, ln: log.append(ln - c.co_firstlineno) if c is code else None,
            )
            mon.register_callback(self.TOOL_ID, E.PY_RESUME, lambda c, off: None)
            mon.set_events(self.TOOL_ID, E.LINE)
            it = g_big(CM)
            next(it)
            next(it)
            mon.set_local_events(self.TOOL_ID, code, E.PY_RESUME)
            next(it)
            mon.set_local_events(self.TOOL_ID, code, 0)
            log.clear()
            it.throw(ValueError)
            # Yield line is line 52 (offset 52 from co_firstlineno), loop header 51
            self.assertEqual(log, [52, 51, 52])
            it.close()
        finally:
            mon.set_local_events(self.TOOL_ID, code, 0)
            mon.set_events(self.TOOL_ID, 0)
            mon.register_callback(self.TOOL_ID, E.LINE, None)
            mon.register_callback(self.TOOL_ID, E.PY_RESUME, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_mj_pinned_chain_drain_quickens_root_frame_resume(self):
        E = sys.monitoring.events

        def other():
            yield 1

        def drain_loop(mk, n):
            out = None
            for _ in range(n):
                out = list(mk())
            return out

        drain_loop(other, 4000)

        def sub():
            try:
                yield 1
            except ValueError:
                yield 2

        def deleg():
            yield from sub()

        drain_loop(deleg, 1)

        lines = []

        def run():
            d = deleg()
            next(d)
            d.throw(ValueError("x"))
            d.close()

        self._with_monitor(
            E.LINE,
            {E.LINE: lambda c, ln: lines.append(ln - deleg.__code__.co_firstlineno) if c is deleg.__code__ else None},
            run,
        )
        self.assertEqual(lines, [1])


if __name__ == "__main__":
    unittest.main()
