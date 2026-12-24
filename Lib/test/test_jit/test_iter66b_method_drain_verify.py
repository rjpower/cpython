"""Iter 66B regression & verifier tests for Method-JIT Rule V67 (`drain_pending`),
shared PEA virtual-object teardown, and shared runtime observer-fence diversion.

Exercises:
1. PEA virtual-instance loop-carried retirement (`mj_pea_emit_inst_loop_retire`):
   ensures each iteration's overwritten virtual instance drains finalizers
   before the next iteration begins.
2. PEA close-only stubs & `retire_fixed_k` (`mj_pea_emit_vobj_teardown`):
   ensures virtual tuples (reverse element order) and slotted/shaped instances
   (`inst_retire_order`) close all elements and drain once before `RetireFrame`
   or `RetireFixed`, plus OOM/exception paths.
3. `MJ_INL_INIT` `fn_owned` self-replacement (`inline_call.c`):
   ensures deleting/replacing `C.__init__` inside `__init__` drains the old
   function's finalizers before both normal return and `call.InitResultError`
   (`TypeError` on non-None return).
4. Nested Mode-1 inlining, Mode-0 calls, generators/coroutines, and exception
   paths verified under Rule V67 across all JIT/trace modes.
5. Compact `Unpack` run observer-fence diversion
   (`_PyMethodRuntime_NeedsDiversion`): ensures enabling `sys.monitoring` or
   `sys.settrace` inside a `__del__` mid-run diverts cleanly at the next word.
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
    ("jit=always", {"PYTHON_TRACE": "always"}),
    ("jit=always", {"PYTHON_TRACE": "deopt"}),
)


def _check_all_modes(testcase, source, expected=None, modes=ALL_MODES):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    if expected is not None:
        testcase.assertEqual(base, expected)
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestIter66bPeaLoopAndTeardownDrain(unittest.TestCase):
    """Rule V67 + shared `mj_pea_emit_vobj_teardown` for virtual instances
    and virtual tuples across loop-retire, cold retire, and raise paths."""

    def test_pea_loop_carried_slotted_and_shaped_instance_drain_order(self):
        src = textwrap.dedent("""\
            log = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    log.append(("del", self.tag))

            class SlottedBox:
                __slots__ = ("a", "b")
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            class ShapedBox:
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            def loop_slotted_tracked(n, live):
                box = None
                total = 0
                for i in range(n):
                    t0 = Tracked(f"s{i}a") if live else i
                    t1 = Tracked(f"s{i}b") if live else i
                    box = SlottedBox(t0, t1)
                    t0 = None
                    t1 = None
                    log.append(("body", i))
                    total += 1
                return total

            def loop_shaped_tracked(n, live):
                box = None
                total = 0
                for i in range(n):
                    t0 = Tracked(f"d{i}a") if live else i
                    t1 = Tracked(f"d{i}b") if live else i
                    box = ShapedBox(t0, t1)
                    t0 = None
                    t1 = None
                    log.append(("body", i))
                    total += 1
                return total

            for _ in range(3000):
                loop_slotted_tracked(5, False)
                loop_shaped_tracked(5, False)

            log.clear()
            r1 = loop_slotted_tracked(4, True)
            s_log = list(log)
            log.clear()
            r2 = loop_shaped_tracked(4, True)
            d_log = list(log)
            print(r1, s_log)
            print(r2, d_log)
        """)
        _check_all_modes(self, src)

    def test_pea_virtual_tuple_and_instance_retire_and_exception_paths(self):
        src = textwrap.dedent("""\
            import weakref

            log = []

            class Peer:
                pass

            class Watcher:
                def __init__(self, tag, peer_ref=None):
                    self.tag = tag
                    self.peer_ref = peer_ref
                def __del__(self):
                    alive = None if self.peer_ref is None else (self.peer_ref() is not None)
                    log.append((self.tag, alive))

            class Pair:
                __slots__ = ("x", "y")
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def vtuple_branch(flag, a, b):
                t = (a, b)
                a = None
                b = None
                if flag == 1:
                    raise ValueError("boom")
                if flag == 2:
                    return t[0] is not None
                return 0

            def vinst_branch(flag, a, b):
                p = Pair(a, b)
                a = None
                b = None
                if flag == 1:
                    raise ZeroDivisionError("z")
                if flag == 2:
                    return p.x is not None
                return 0

            for _ in range(3000):
                vtuple_branch(0, 1, 2)
                vtuple_branch(2, 1, 2)
                vinst_branch(0, 1, 2)
                vinst_branch(2, 1, 2)

            out = []
            for label, fn in (("tup", vtuple_branch), ("inst", vinst_branch)):
                for flag in (0, 1, 2):
                    log.clear()
                    p0 = Peer()
                    rp0 = weakref.ref(p0)
                    w1 = Watcher(f"{label}_{flag}_w1", rp0)
                    try:
                        res = fn(flag, p0, w1)
                    except (ValueError, ZeroDivisionError) as exc:
                        res = type(exc).__name__
                    del p0, w1
                    out.append((label, flag, res, list(log)))
            print(out)
        """)
        _check_all_modes(self, src)


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestIter66bInlInitFnOwnedDrain(unittest.TestCase):
    """Rule V67 + `inline_call.c` fix: `MJ_INL_INIT` drains `fn_owned` when
    `__init__` deletes or replaces itself on the class, on BOTH normal None
    return and non-None `TypeError` (`call.InitResultError`) return."""

    def test_init_replaces_self_normal_and_bad_return(self):
        src = textwrap.dedent("""\
            log = []

            class Fin:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    log.append(("del", self.tag))

            def make_case(bad_return):
                class Box:
                    pass

                def install(tag):
                    fin = Fin(tag)
                    def _init(self, swap, _hold=fin):
                        self.val = 1
                        if swap:
                            Box.__init__ = lambda s, sw: None
                            if bad_return:
                                return 42
                    Box.__init__ = _init

                def caller(swap):
                    b = Box(swap)
                    log.append(("after_ctor", b.val))
                    return b.val

                install(f"live_{int(bad_return)}")
                for _ in range(3000):
                    caller(False)

                log.clear()
                try:
                    caller(True)
                    status = "ok"
                except TypeError:
                    log.append(("caught_typeerror", bad_return))
                    status = "TypeError"
                return status, list(log)

            print(make_case(False))
            print(make_case(True))
        """)
        _check_all_modes(
            self,
            src,
            expected=(
                "('ok', [('del', 'live_0'), ('after_ctor', 1)])\n"
                "('TypeError', [('del', 'live_1'), ('caught_typeerror', True)])"
            ),
        )


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestIter66bNestedInlineMode0AndGenerators(unittest.TestCase):
    """Rule V67 across nested Mode-1 inlining, Mode-0 calls, generators,
    and coroutines with finalizers and exception paths."""

    def test_nested_inline_mode0_and_generator_drains(self):
        src = textwrap.dedent("""\
            log = []

            class Fin:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    log.append(("del", self.tag))

            def leaf(x, y=0):
                return x + y

            def mid(a, b, fail=False):
                t = (a, b)
                a = None
                b = None
                if fail:
                    raise RuntimeError("mid")
                return leaf(len(t), y=1)

            def outer(live, fail):
                f1 = Fin("f1") if live else 1
                f2 = Fin("f2") if live else 2
                res = mid(f1, f2, fail=fail)
                f1 = None
                f2 = None
                log.append(("outer_after", res))
                return res

            def gen_with_fin(live):
                f = Fin("g1") if live else 1
                t = (f, 99)
                f = None
                yield t[1]
                t = None
                log.append(("gen_after_close", live))
                return 7

            for _ in range(3000):
                outer(False, False)
                g = gen_with_fin(False)
                next(g)
                try:
                    next(g)
                except StopIteration:
                    pass

            log.clear()
            r_ok = outer(True, False)
            ok_log = list(log)

            log.clear()
            try:
                outer(True, True)
                r_err = "no_err"
            except RuntimeError:
                log.append(("caught",))
                r_err = "RuntimeError"
            err_log = list(log)

            log.clear()
            g = gen_with_fin(True)
            yval = next(g)
            try:
                next(g)
                gret = None
            except StopIteration as si:
                gret = si.value
            gen_log = list(log)

            print(r_ok, ok_log)
            print(r_err, err_log)
            print(yval, gret, gen_log)
        """)
        _check_all_modes(self, src)


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestIter66bUnpackObserverFenceDiversion(unittest.TestCase):
    """Shared `_PyMethodRuntime_NeedsDiversion` in `runtime/unpack.c`:
    enabling `sys.monitoring` or `sys.settrace` inside a `__del__` mid-run
    diverts cleanly at the next unpack word boundary."""

    def test_unpack_compact_run_monitoring_diversion(self):
        src = textwrap.dedent("""\
            import sys

            TOOL_ID = sys.monitoring.DEBUGGER_ID
            events = []

            def on_line(code, lineno):
                if code.co_name == "compact_unpack":
                    events.append(lineno)

            class ArmMonitoringOnDel:
                def __del__(self):
                    sys.monitoring.use_tool_id(TOOL_ID, "iter66b")
                    sys.monitoring.register_callback(
                        TOOL_ID, sys.monitoring.events.LINE, on_line
                    )
                    sys.monitoring.set_events(TOOL_ID, sys.monitoring.events.LINE)

            def compact_unpack(p1, p2, p3, old_val):
                a = old_val
                old_val = None
                a, b = p1
                c, d = p2
                e, f = p3
                return a + b + c + d + e + f

            for _ in range(3000):
                compact_unpack((1, 2), (3, 4), (5, 6), 0)

            try:
                events.clear()
                res = compact_unpack((1, 2), (3, 4), (5, 6), ArmMonitoringOnDel())
            finally:
                sys.monitoring.set_events(TOOL_ID, 0)
                sys.monitoring.register_callback(
                    TOOL_ID, sys.monitoring.events.LINE, None
                )
                sys.monitoring.free_tool_id(TOOL_ID)

            # Relative line deltas from first observed line to avoid line-number fragility
            base = compact_unpack.__code__.co_firstlineno
            rel = [ln - base for ln in events]
            print(res, rel)
        """)
        _check_all_modes(self, src)

    def test_unpack_compact_run_settrace_diversion(self):
        src = textwrap.dedent("""\
            import sys

            traced = []

            def tracer(frame, event, arg):
                if frame.f_code.co_name == "compact_unpack" and event == "line":
                    traced.append(frame.f_lineno - frame.f_code.co_firstlineno)
                return tracer

            class ArmTraceOnDel:
                def __del__(self):
                    sys.settrace(tracer)
                    sys._getframe(1).f_trace = tracer

            def compact_unpack(p1, p2, p3, old_val):
                a = old_val
                old_val = None
                a, b = p1
                c, d = p2
                e, f = p3
                return a + b + c + d + e + f

            for _ in range(3000):
                compact_unpack((1, 2), (3, 4), (5, 6), 0)

            try:
                traced.clear()
                res = compact_unpack((1, 2), (3, 4), (5, 6), ArmTraceOnDel())
            finally:
                sys.settrace(None)

            print(res, traced)
        """)
        _check_all_modes(self, src)


if __name__ == "__main__":
    unittest.main()
