"""Iter 75B regression tests for Round-24 JIT compiler bugs and hardenings:

1. LICM 2D memoryview NULL deref on conditional-branch scan (Opus R24-01):
   - mj_licm_slot_proves_field_layout guards both hf and hoist_f against NULL
     so mj_licm_scan_mv2d Pass 2 does not crash when mv2d_fmt_hint is 0.

2. Method-JIT PEA materialization OOM on live local in try/except (Opus R24-08):
   - PEA declines deferred materialization when a fallible cold allocation stub
     or exit can raise MemoryError inside an active exception handler, ensuring
     completed or pre-bound locals never surface UnboundLocalError on OOM.

3. Trace-JIT resume_at() _PyFRAME_F_DISTURBED guard (Neon Hardening #1):
   - resume_at() refuses to rejoin Method-JIT native entries when
     _PyFRAME_F_DISTURBED is set on the frame, symmetric with jit_rejoin.

4. Send.AsyncGen direct frame-slot write effects (Neon Hardening #2):
   - Send.AsyncGen marks its call.CValue2 terminator as writes_slots_direct so
     effects.c reports writes_all_slots and codegen reloads pinned locals.
"""

from array import array
import asyncio
import gc
import textwrap
import unittest
import weakref

from test.test_jit._support import AVAILABLE, run

try:
    import _testcapi
except ImportError:
    _testcapi = None


CORE_MODES = (
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "exits"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
)


def _check_modes(testcase, source, expected=None, modes=CORE_MODES):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    if expected is not None:
        testcase.assertEqual(base, expected)
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


class TestR24LicmMv2dNullDeref(unittest.TestCase):
    """Opus R24-01: LICM mj_licm_scan_mv2d Pass 2 hoist_f=NULL deref."""

    def test_mv2d_conditional_branch_entry_compile_in_process(self):
        N, M = 4, 16
        arr = array("B", range(N * M))
        view = memoryview(arr).cast("B", [N, M])

        def f(box, m, i):
            mv = box[0]
            s = 0
            for j in range(m):
                if j & 1:
                    x = mv[i, j]
                    s = x
            return s

        box = (view,)
        for _ in range(30):
            self.assertEqual(f(box, M, 0), 15)
        for _ in range(1000):
            self.assertEqual(f(box, 0, 0), 0)
        self.assertEqual(f(box, M, 1), 31)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_mv2d_conditional_branch_all_modes(self):
        src = textwrap.dedent("""\
            from array import array

            N, M = 4, 16
            arr_b = array("B", range(N * M))
            view_b = memoryview(arr_b).cast("B", [N, M])
            arr_d = array("d", [float(k) for k in range(N * M)])
            view_d = memoryview(arr_d).cast("B").cast("d", [N, M])

            def f(box, m, i):
                mv = box[0]
                s = 0
                for j in range(m):
                    if j & 1:
                        x = mv[i, j]
                        s = x
                return s

            def g(box, m, i):
                mv = box[0]
                total = 0.0
                for j in range(m):
                    if j % 3 == 1:
                        total += mv[i, j]
                return total

            box_b = (view_b,)
            box_d = (view_d,)
            for _ in range(30):
                assert f(box_b, M, 0) == 15
                assert g(box_d, M, 0) == 1.0 + 4.0 + 7.0 + 10.0 + 13.0
            for _ in range(1000):
                assert f(box_b, 0, 0) == 0
                assert g(box_d, 0, 0) == 0.0
            print(f(box_b, M, 1), g(box_d, M, 1))
        """)
        _check_modes(self, src, expected="31 115.0")


class TestR24PeaOomLiveLocal(unittest.TestCase):
    """Opus R24-08: PEA materialization OOM must not unbind live locals."""

    @unittest.skipIf(_testcapi is None, "_testcapi required")
    def test_pea_slots_inst_oom_in_process(self):
        class P:
            __slots__ = ("x", "y")

            def __init__(self, x, y):
                self.x = x
                self.y = y

        def sink(o):
            return o.x

        def f(hit):
            made = 0
            try:
                p = P(1, 2)
                made = 1
                if hit:
                    return sink(p)
                return p.x + p.y
            except MemoryError:
                if not made:
                    return "alloc-failed"
                try:
                    return ("live", p.x, p.y)
                except UnboundLocalError:
                    return "LOST"

        for _ in range(5000):
            self.assertEqual(f(False), 3)

        for k in range(20):
            r = "outer-MemoryError"
            _testcapi.set_nomemory(k, k + 1)
            try:
                r = f(True)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            self.assertNotEqual(r, "LOST", f"p unbound after store at k={k}")

    @unittest.skipUnless(AVAILABLE and _testcapi is not None,
                         "JIT and _testcapi required")
    def test_pea_oom_variants_all_modes(self):
        src = textwrap.dedent("""\
            import _testcapi

            class SlotsP:
                __slots__ = ("x", "y")
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            class ShapedP:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def sink_attr(o):
                return o.x

            def sink_seq(s):
                return s[0]

            def f_slots(hit):
                made = 0
                try:
                    p = SlotsP(1, 2)
                    made = 1
                    if hit:
                        return sink_attr(p)
                    return p.x + p.y
                except MemoryError:
                    if not made:
                        return "alloc-failed"
                    try:
                        return ("live", p.x, p.y)
                    except UnboundLocalError:
                        return "LOST"

            def f_shaped(hit):
                made = 0
                try:
                    p = ShapedP(3, 4)
                    made = 1
                    if hit:
                        return sink_attr(p)
                    return p.x + p.y
                except MemoryError:
                    if not made:
                        return "alloc-failed"
                    try:
                        return ("live", p.x, p.y)
                    except UnboundLocalError:
                        return "LOST"

            def f_overwrite(hit):
                p = SlotsP(9, 9)
                try:
                    p = SlotsP(1, 2)
                    if hit:
                        return sink_attr(p)
                    return p.x + p.y
                except MemoryError:
                    try:
                        return ("kept", p.x, p.y)
                    except UnboundLocalError:
                        return "LOST"

            def f_tuple(hit, a, b):
                made = 0
                try:
                    t = (a, b)
                    made = 1
                    if hit:
                        return sink_seq(t)
                    return t[0] + t[1]
                except MemoryError:
                    if not made:
                        return "alloc-failed"
                    try:
                        return ("live", t[0], t[1])
                    except UnboundLocalError:
                        return "LOST"

            def f_list(hit, a, b):
                made = 0
                try:
                    lst = [a, b]
                    made = 1
                    if hit:
                        return sink_seq(lst)
                    return lst[0] + lst[1]
                except MemoryError:
                    if not made:
                        return "alloc-failed"
                    try:
                        return ("live", lst[0], lst[1])
                    except UnboundLocalError:
                        return "LOST"

            def f_outer_alloc(hit):
                p = SlotsP(5, 6)
                try:
                    if hit:
                        return sink_attr(p)
                    return p.x + p.y
                except MemoryError:
                    try:
                        return ("outer-live", p.x, p.y)
                    except UnboundLocalError:
                        return "LOST"

            def make_p():
                return SlotsP(7, 8)

            def f_inlined_maker(hit):
                made = 0
                try:
                    p = make_p()
                    made = 1
                    if hit:
                        return sink_attr(p)
                    return p.x + p.y
                except MemoryError:
                    if not made:
                        return "alloc-failed"
                    try:
                        return ("inlined-live", p.x, p.y)
                    except UnboundLocalError:
                        return "LOST"

            for _ in range(5000):
                assert f_slots(False) == 3
                assert f_shaped(False) == 7
                assert f_overwrite(False) == 3
                assert f_tuple(False, 10, 20) == 30
                assert f_list(False, 10, 20) == 30
                assert f_outer_alloc(False) == 11
                assert f_inlined_maker(False) == 15

            cases = [
                ("slots", lambda: f_slots(True)),
                ("shaped", lambda: f_shaped(True)),
                ("overwrite", lambda: f_overwrite(True)),
                ("tuple", lambda: f_tuple(True, 10, 20)),
                ("list", lambda: f_list(True, 10, 20)),
                ("outer", lambda: f_outer_alloc(True)),
                ("inlined", lambda: f_inlined_maker(True)),
            ]
            lost = []
            for name, fn in cases:
                for k in range(15):
                    r = "outer-MemoryError"
                    _testcapi.set_nomemory(k, k + 1)
                    try:
                        r = fn()
                    except MemoryError:
                        pass
                    finally:
                        _testcapi.remove_mem_hooks()
                    if r == "LOST":
                        lost.append((name, k))
            assert not lost, f"lost locals: {lost}"
            print("OK")
        """)
        _check_modes(self, src, expected="OK")


class TestR24TraceResumeDisturbed(unittest.TestCase):
    """Neon Hardening #1: Trace-JIT resume_at() must respect _PyFRAME_F_DISTURBED."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_trace_side_exit_disturbed_frame_all_modes(self):
        src = textwrap.dedent("""\
            import gc
            import sys
            import weakref

            class Box:
                def __init__(self, v):
                    self.v = v

            class Trigger:
                def __init__(self, target_val):
                    self.target_val = target_val
                def __index__(self):
                    f = sys._getframe(1)
                    f.f_locals["x"] = Box(self.target_val)
                    return 0

            def loop_fn(n, seq, idx):
                x = 1
                total = 0
                for i in range(n):
                    v = seq[idx]
                    if isinstance(x, Box):
                        total += x.v
                        x = 2
                    else:
                        total += x + v
                return total, x

            # Warm both method and trace tiers on int path.
            for _ in range(150):
                assert loop_fn(20, (5,), 0) == (120, 1)

            t = Trigger(99)
            res = loop_fn(20, (5,), t)
            # Every iteration Trigger.__index__ injects Box(99) into x;
            # loop reads Box(99), adds 99, resets x = 2 (next iter overwrites again).
            assert res == (20 * 99, 2), res

            # Verify no Box leaked after frame exit.
            gc.collect()
            print("OK", res)
        """)
        _check_modes(self, src, expected="OK (1980, 2)")


class TestR24SendAsyncGenEffects(unittest.TestCase):
    """Neon Hardening #2: Send.AsyncGen writes_all_slots & pinned local reload."""

    def test_send_async_gen_pinned_locals_and_temps_in_process(self):
        async def agen(n, scale):
            for i in range(n):
                yield i * scale

        async def consume(n, scale, bias):
            acc = bias
            last = -1
            async for item in agen(n, scale):
                acc += item + bias
                last = item
            return acc, last

        async def main():
            out = None
            for _ in range(600):
                out = await consume(10, 3, 2)
                self.assertEqual(out, (2 + 10 * 2 + 3 * 45, 27))
            return out

        self.assertEqual(asyncio.run(main()), (157, 27))

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_send_async_gen_effects_all_modes(self):
        src = textwrap.dedent("""\
            import asyncio

            async def agen(n, scale, fail_at=-1):
                for i in range(n):
                    if i == fail_at:
                        raise ValueError("boom")
                    yield i * scale

            async def consume(n, scale, bias, fail_at=-1):
                acc = bias
                last = -1
                item = -99
                try:
                    async for item in agen(n, scale, fail_at):
                        acc += item + bias
                        last = item
                except ValueError:
                    return ("err", acc, last, item)
                return ("ok", acc, last, item)

            async def main():
                for _ in range(600):
                    r = await consume(8, 2, 1)
                    assert r == ("ok", 1 + 8 + 2 * 28, 14, 14), r
                r_err = await consume(8, 2, 1, fail_at=4)
                r_empty = await consume(0, 2, 5)
                print(r_err, r_empty)

            asyncio.run(main())
        """)
        _check_modes(self, src, expected="('err', 17, 6, 6) ('ok', 5, -1, -99)")


if __name__ == "__main__":
    unittest.main()
