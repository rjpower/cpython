"""Behavioral regression tests for Track 55B:
  - Pure immutable bytecode source API (_PyBcFacts / Python/monitoring_bytecode.c)
  - Unified 4-coordinate _PyIRObserverSite, _PY_IR_OBSERVER_YIELD_READY, and
    _PyEval_RecordObserverError
  - Shared Method/ROP ForIter late exhaustion completion (and deletion of the
    stale foriter_late_observed_{frame,site} activation stamp)
  - Airtight committed f_lineno jump proof inside except: blocks
  - Canonical val.IsUncounted lowering for dict.items() unpacking
"""

import asyncio
import gc
import sys
import traceback
import unittest


def _line_rel(code, offset):
    for start, end, lineno in code.co_lines():
        if start <= offset < end:
            return None if lineno is None else lineno - code.co_firstlineno
    return None


class _MonitorMixin:
    TOOL_ID = 3

    def _with_monitor(self, codes, local_events, callbacks, fn, global_events=0):
        mon = sys.monitoring
        if not isinstance(codes, (list, tuple)):
            codes = (codes,)
        mon.use_tool_id(self.TOOL_ID, "iter55b_test")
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


class TestForIterLateExitAndNoStaleStamp(_MonitorMixin, unittest.TestCase):
    def test_reused_frame_address_late_branch_right_order(self):
        """Calling the same function repeatedly reuses the same data-stack frame
        address; late BRANCH_RIGHT must fire before iterator __del__ on EVERY
        call with zero stale-stamp suppression, both cold and JIT-warmed."""
        E = sys.monitoring.events
        tid = self.TOOL_ID
        log = []

        def loop_fn(it):
            total = 0
            for x in it:
                total += x
            return total

        class ArmingIter:
            def __init__(self, arm):
                self._n = 0
                self._arm = arm

            def __iter__(self):
                return self

            def __next__(self):
                if self._n < 1:
                    self._n += 1
                    return 7
                if self._arm:
                    log.append("exhaust")
                    sys.monitoring.set_local_events(
                        tid, loop_fn.__code__, E.BRANCH_RIGHT
                    )
                raise StopIteration

            def __del__(self):
                if self._arm:
                    log.append("del")

        def on_right(code, off, dst):
            if code is loop_fn.__code__:
                log.append("right")

        # Warm up loop_fn so Method JIT compiles ForIter.Generic when JIT=on/always.
        for _ in range(300):
            self.assertEqual(loop_fn(ArmingIter(False)), 7)

        mon = sys.monitoring
        mon.use_tool_id(self.TOOL_ID, "iter55b_reuse")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, on_right)
            for call_idx in range(4):
                log.clear()
                # Ensure code starts unmonitored on each call so the late-exit
                # path inside ForIter.Generic (both interpreter and Method JIT)
                # is exercised repeatedly at the exact same data-stack frame addr.
                mon.set_local_events(self.TOOL_ID, loop_fn.__code__, 0)
                res = loop_fn(ArmingIter(True))
                gc.collect()
                self.assertEqual(res, 7)
                self.assertEqual(
                    log,
                    ["exhaust", "right", "del"],
                    f"call {call_idx} had wrong order: {log}",
                )
        finally:
            mon.set_local_events(self.TOOL_ID, loop_fn.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_reused_frame_address_late_generator_stop_and_branch_right(self):
        """Repeated calls to a generator-consuming loop arming STOP_ITERATION
        and BRANCH_RIGHT inside the generator body must fire both events in
        order on every invocation (no stale frame/site stamp)."""
        E = sys.monitoring.events
        log = []

        def consumer(gen_factory):
            acc = 0
            for v in gen_factory():
                acc += v
            return acc

        def make_gen(arm):
            def g():
                yield 10
                if arm:
                    log.append("exhaust")
                    sys.monitoring.set_local_events(
                        self.TOOL_ID,
                        consumer.__code__,
                        E.STOP_ITERATION | E.BRANCH_RIGHT,
                    )
                return 42

            return g

        for _ in range(250):
            self.assertEqual(consumer(make_gen(False)), 10)

        def on_stop(code, off, exc):
            if code is consumer.__code__:
                log.append(("stop", exc.value))

        def on_right(code, off, dst):
            if code is consumer.__code__:
                log.append("right")

        mon = sys.monitoring
        mon.use_tool_id(self.TOOL_ID, "iter55b_gen_reuse")
        try:
            mon.register_callback(self.TOOL_ID, E.STOP_ITERATION, on_stop)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, on_right)
            for call_idx in range(4):
                log.clear()
                mon.set_local_events(self.TOOL_ID, consumer.__code__, 0)
                res = consumer(make_gen(True))
                self.assertEqual(res, 10)
                self.assertEqual(
                    log,
                    ["exhaust", ("stop", 42), "right"],
                    f"call {call_idx} mismatch: {log}",
                )
        finally:
            mon.set_local_events(self.TOOL_ID, consumer.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.STOP_ITERATION, None)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)

    def test_method_jit_late_exit_callback_raise_and_redirect(self):
        """Method JIT ForIter.Generic late exit must handle callback raise and
        f_lineno redirect identically to the interpreter."""
        E = sys.monitoring.events
        tid = self.TOOL_ID
        log = []

        def loop_raise(it):
            out = []
            try:
                for x in it:
                    out.append(x)
                out.append("after")
            except RuntimeError:
                out.append("caught")
            return out

        class ArmingRaiseIter:
            def __init__(self, arm):
                self._done = False
                self._arm = arm

            def __iter__(self):
                return self

            def __next__(self):
                if not self._done:
                    self._done = True
                    return 1
                if self._arm:
                    log.append("exhaust")
                    sys.monitoring.set_local_events(
                        tid, loop_raise.__code__, E.BRANCH_RIGHT
                    )
                raise StopIteration

            def __del__(self):
                if self._arm:
                    log.append("del")

        for _ in range(300):
            self.assertEqual(loop_raise(ArmingRaiseIter(False)), [1, "after"])

        def on_right_raise(code, off, dst):
            if code is loop_raise.__code__:
                log.append("right_raise")
                raise RuntimeError("boom")

        mon = sys.monitoring
        mon.use_tool_id(self.TOOL_ID, "iter55b_late_raise")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, on_right_raise)
            res = loop_raise(ArmingRaiseIter(True))
            gc.collect()
            self.assertEqual(res, [1, "caught"])
            self.assertEqual(log, ["exhaust", "right_raise", "del"])
        finally:
            mon.set_local_events(self.TOOL_ID, loop_raise.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)

        # Also test late BRANCH_RIGHT f_lineno redirect under Method JIT
        log.clear()

        def loop_redirect(it):
            out = []
            for x in it:           # base + 2
                out.append(x)      # base + 3
            out.append("skipped")  # base + 4
            out.append("landed")   # base + 5
            return out

        base_redir = loop_redirect.__code__.co_firstlineno

        class ArmingRedirectIter:
            def __init__(self, arm):
                self._done = False
                self._arm = arm

            def __iter__(self):
                return self

            def __next__(self):
                if not self._done:
                    self._done = True
                    return 5
                if self._arm:
                    log.append("exhaust")
                    sys.monitoring.set_local_events(
                        tid, loop_redirect.__code__, E.BRANCH_RIGHT
                    )
                raise StopIteration

            def __del__(self):
                if self._arm:
                    log.append("del")

        for _ in range(300):
            self.assertEqual(
                loop_redirect(ArmingRedirectIter(False)),
                [5, "skipped", "landed"],
            )

        did_redirect = [False]

        def on_right_redirect(code, off, dst):
            if code is loop_redirect.__code__ and not did_redirect[0]:
                did_redirect[0] = True
                log.append("redirect")
                sys._getframe(1).f_lineno = base_redir + 5

        mon.use_tool_id(self.TOOL_ID, "iter55b_late_redirect")
        try:
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, on_right_redirect)
            res_redir = loop_redirect(ArmingRedirectIter(True))
            gc.collect()
            self.assertEqual(res_redir, [5, "landed"])
            self.assertEqual(log, ["exhaust", "redirect", "del"])
        finally:
            mon.set_local_events(self.TOOL_ID, loop_redirect.__code__, 0)
            mon.register_callback(self.TOOL_ID, E.BRANCH_RIGHT, None)
            mon.free_tool_id(self.TOOL_ID)


class TestBcFactsBranchesAndAsyncFor(_MonitorMixin, unittest.TestCase):
    def test_co_branches_agrees_before_and_after_monitoring_and_mid_iteration(self):
        """co_branches() uses _PyBc_NextBranch unmonitored and _PyBcFacts when
        monitored; both must return identical triples, including across dead
        except/except* blocks and mid-iteration monitoring activation."""
        E = sys.monitoring.events

        def sample(xs):
            res = 0
            try:
                for x in xs:
                    if x > 0:
                        res += x
            except ValueError:
                if xs:
                    res -= 1
            return res

        code = sample.__code__
        before = list(code.co_branches())
        self.assertGreaterEqual(len(before), 3)

        # Open an iterator before monitoring, enable monitoring mid-iteration,
        # and verify it finishes without duplicating or skipping any branch.
        it = iter(code.co_branches())
        first = next(it)
        after_list = []

        def run():
            after_list.extend(code.co_branches())
            rest = list(it)
            return [first] + rest

        mid = self._with_monitor(code, E.BRANCH_LEFT | E.BRANCH_RIGHT, {}, run)
        self.assertEqual(before, after_list)
        self.assertEqual(before, mid)

    def test_async_for_comprehensions_co_branches_match_runtime(self):
        """co_branches() and runtime BRANCH_LEFT/BRANCH_RIGHT must agree exactly
        across single, double, set, dict, nested, and filtered async for
        comprehensions, with zero spurious BRANCH_LEFT on comprehensions."""
        E = sys.monitoring.events

        async def agen(n):
            for i in range(n):
                yield i

        async def f_single():
            return [x async for x in agen(2)]

        async def f_double():
            return [(x, y) async for x in agen(2) async for y in agen(2)]

        async def f_set():
            return {x + y async for x in agen(2) async for y in agen(2)}

        async def f_dict():
            return {x: y async for x in agen(2) async for y in agen(2)}

        async def f_nested():
            return [[y async for y in agen(2)] async for x in agen(2)]

        async def f_stmt():
            out = []
            async for x in agen(2):
                out.append(x)
            return out

        for fn, expect_left in (
            (f_single, False),
            (f_double, False),
            (f_set, False),
            (f_dict, False),
            (f_nested, False),
            (f_stmt, True),
        ):
            with self.subTest(fn=fn.__name__):
                code = fn.__code__
                static_branches = list(code.co_branches())
                seen_left = []
                seen_right = []

                def on_left(c, off, dst):
                    if c is code:
                        seen_left.append((off, dst))

                def on_right(c, off, dst):
                    if c is code:
                        seen_right.append((off, dst))

                self._with_monitor(
                    code,
                    E.BRANCH_LEFT | E.BRANCH_RIGHT,
                    {E.BRANCH_LEFT: on_left, E.BRANCH_RIGHT: on_right},
                    lambda: asyncio.run(fn()),
                )
                monitored_branches = list(code.co_branches())
                self.assertEqual(static_branches, monitored_branches)

                static_right = {(s, r) for s, _l, r in static_branches}
                static_left = {(s, l) for s, l, _r in static_branches}
                self.assertTrue(seen_right, f"expected BRANCH_RIGHT in {fn.__name__}")
                for pair in seen_right:
                    self.assertIn(pair, static_right)
                if expect_left:
                    self.assertTrue(seen_left)
                    for pair in seen_left:
                        self.assertIn(pair, static_left)
                else:
                    self.assertEqual(seen_left, [])


class TestObserverSiteYieldAndExceptJumps(_MonitorMixin, unittest.TestCase):
    def test_py_yield_mutation_jump_double_redirect_and_raise(self):
        """PY_YIELD uses _PY_IR_OBSERVER_YIELD_READY with an explicit _PyBcFacts
        YIELD_VALUE anchor: local mutation does not corrupt yielded value,
        f_lineno jump to a for header works (including double redirect), and
        raising inside PY_YIELD unwinds cleanly."""
        E = sys.monitoring.events

        # 1. Local mutation during yield and yield from
        def inner():
            v = "inner_val"
            yield v

        def outer():
            x = "outer_val"
            yield x
            yield from inner()

        def mutate_cb(code, off, val):
            f = sys._getframe(1)
            for k in ("x", "v"):
                if k in f.f_locals:
                    f.f_locals[k] = "mutated"

        out = self._with_monitor(
            (outer.__code__, inner.__code__),
            E.PY_YIELD,
            {E.PY_YIELD: mutate_cb},
            lambda: list(outer()),
        )
        self.assertEqual(out, ["outer_val", "inner_val"])

        # 2. PY_YIELD jump to for-header + double redirect in same callback
        def loop_gen():
            out = []
            for i in [1, 2, 3]:
                out.append(i)
                yield i       # base + 4
            out.append(99)    # base + 5
            yield out         # base + 6

        base = loop_gen.__code__.co_firstlineno
        jumped = [False]

        def jump_twice_cb(code, off, val):
            if code is loop_gen.__code__ and not jumped[0]:
                jumped[0] = True
                f = sys._getframe(1)
                # First redirect from YIELD_VALUE to `for` header (exits loop)
                f.f_lineno = base + 2
                # Second redirect in the same callback (committed_pre resets anchor)
                f.f_lineno = base + 5

        res = self._with_monitor(
            loop_gen.__code__,
            E.PY_YIELD,
            {E.PY_YIELD: jump_twice_cb},
            lambda: list(loop_gen()),
        )
        self.assertEqual(res, [[1, 99]])

        # 3. PY_YIELD raise caught by enclosing try/except
        def gen_raise():
            try:
                x = 123
                yield x
            except KeyError:
                yield "caught"

        raised = [False]

        def raise_cb(code, off, val):
            if code is gen_raise.__code__ and not raised[0]:
                raised[0] = True
                raise KeyError("from_yield")

        res2 = self._with_monitor(
            gen_raise.__code__,
            E.PY_YIELD,
            {E.PY_YIELD: raise_cb},
            lambda: list(gen_raise()),
        )
        self.assertEqual(res2, ["caught"])

    def test_committed_except_jump_positive_and_unsafe_negative(self):
        """Committed BRANCH_RIGHT inside except: may jump to safe statements
        inside/outside except: (preserving/restoring sys.exception()), but MUST
        reject jumping into an uninitialized for-loop body inside except:."""
        E = sys.monitoring.events

        # Positive: jump over a line inside except: while keeping sys.exception()
        def ok_fn(flag):
            out = []
            try:
                raise ValueError("orig")
            except ValueError:
                if flag:               # base + 5
                    out.append("bad")  # base + 6
                out.append("skip")     # base + 7
                out.append(str(sys.exception()))  # base + 8
            return out

        base_ok = ok_fn.__code__.co_firstlineno
        did_jump = [False]

        def ok_cb(code, off, dst):
            if code is ok_fn.__code__ and not did_jump[0]:
                did_jump[0] = True
                sys._getframe(1).f_lineno = base_ok + 8

        res = self._with_monitor(
            ok_fn.__code__,
            E.BRANCH_RIGHT,
            {E.BRANCH_RIGHT: ok_cb},
            lambda: ok_fn(False),
        )
        self.assertEqual(res, ["orig"])

        # Negative (Round-14 Risk #3): committed BRANCH_RIGHT inside except:
        # trying to jump into the body of a `for` loop inside except: (which
        # needs a live iterator temp in addition to the exception context).
        def unsafe_fn(flag):
            out = []
            try:
                raise ValueError("orig")
            except ValueError:
                if flag:               # base + 5
                    out.append("a")    # base + 6
                for x in [10, 20]:     # base + 7
                    out.append(x)      # base + 8 (requires live iterator temp!)
            return out

        base_bad = unsafe_fn.__code__.co_firstlineno
        errors = []

        def bad_cb(code, off, dst):
            if code is unsafe_fn.__code__ and not errors:
                try:
                    sys._getframe(1).f_lineno = base_bad + 8
                    errors.append("ALLOWED")
                except ValueError:
                    errors.append("ValueError")

        res_bad = self._with_monitor(
            unsafe_fn.__code__,
            E.BRANCH_RIGHT,
            {E.BRANCH_RIGHT: bad_cb},
            lambda: unsafe_fn(False),
        )
        self.assertEqual(errors, ["ValueError"])
        self.assertEqual(res_bad, [10, 20])

    def test_committed_branch_raise_and_unwind_line_parity(self):
        """A committed branch callback that raises reports RAISE and PY_UNWIND
        at the destination line while traceback tb_lineno reports the source."""
        E = sys.monitoring.events

        def target(flag):
            if flag:           # base + 1
                return 1       # base + 2
            return 2           # base + 3

        code = target.__code__
        seen = []

        def on_right(c, off, dst):
            if c is code:
                seen.append(("right", _line_rel(c, off), _line_rel(c, dst)))
                raise RuntimeError("branch_err")

        def on_raise(c, off, exc):
            if c is code:
                seen.append(("raise", _line_rel(c, off)))

        def on_unwind(c, off, exc):
            if c is code:
                seen.append(("unwind", _line_rel(c, off)))

        tb_rel = None
        try:
            self._with_monitor(
                code,
                E.BRANCH_RIGHT,
                {
                    E.BRANCH_RIGHT: on_right,
                    E.RAISE: on_raise,
                    E.PY_UNWIND: on_unwind,
                },
                lambda: target(False),
                global_events=E.RAISE | E.PY_UNWIND,
            )
        except RuntimeError as exc:
            frames = traceback.extract_tb(exc.__traceback__)
            for fr in frames:
                if fr.name == "target":
                    tb_rel = fr.lineno - code.co_firstlineno

        self.assertEqual(tb_rel, 1)
        self.assertEqual(
            seen,
            [("right", 1, 3), ("raise", 3), ("unwind", 3)],
        )


class TestDictItemsValIsUncounted(unittest.TestCase):
    def test_dict_items_unpack_uncounted_and_counted_values(self):
        """Method JIT dict.items() unpacking via val.IsUncounted handles inline
        ints, floats, immortals, and refcounted values with __del__ accurately."""
        def sum_items(d):
            acc = 0
            for k, v in d.items():
                if isinstance(v, int):
                    acc += k + v
                else:
                    acc += k
            return acc

        d_uncounted = {i: i * 10 for i in range(16)}
        for _ in range(300):
            self.assertEqual(sum_items(d_uncounted), sum(i * 11 for i in range(16)))

        events = []

        class Tracked:
            def __init__(self, n):
                self.n = n

            def __del__(self):
                events.append(self.n)

        d_counted = {1: Tracked(1), 2: Tracked(2)}
        self.assertEqual(sum_items(d_counted), 3)
        d_counted.clear()
        gc.collect()
        self.assertEqual(sorted(events), [1, 2])


if __name__ == "__main__":
    unittest.main()
