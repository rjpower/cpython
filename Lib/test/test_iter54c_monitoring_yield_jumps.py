"""Behavioral regression tests for Track 54C (monitoring, PY_YIELD, async for,
dead-handler metadata, and frame.f_lineno jump fixes).

Covers:
  1. frame.f_lineno jumps into dead except/except*/finally handlers are
     rejected with ValueError against immutable bytecode (co_linetable) rather
     than rounded up to a later live line.
  2. code.co_branches() derives static branch metadata from immutable bytecode,
     preserving branches inside dead except / except* handlers.
  3. FOR_ITER BRANCH_LEFT callback raise before nested try: unwinds using
     FOR_ITER's enclosing outer try: handler (matching upstream STORE_FAST i),
     not an elided inner try: NOP or inner except handler.
  4. PY_YIELD callback mutating or deleting frame.f_locals cannot corrupt the
     yielded value across yield, yield from, and async generators, with zero
     refcount leaks on normal yield, raise, or f_lineno redirect.
  5. PY_YIELD frame.f_lineno jump to a for-loop header anchors at YIELD_VALUE
     (stack includes yielded operand) and exits the loop via END_FOR.
  6. async_for_branch_offsets() handles CLEANUP_THROW before END_SEND across
     multi, set, dict, nested, and filtered async comprehensions with exact
     co_branches() and zero spurious BRANCH_LEFT events.
  7. Late BRANCH_RIGHT / STOP_ITERATION activation inside __next__,
     __getitem__, or a generator body fires callbacks before retiring/destroying
     the iterator pair.
  8. Committed BRANCH_LEFT / BRANCH_RIGHT / JUMP frame.f_lineno redirects inside
     (and exiting) active except: blocks succeed while preserving/restoring
     sys.exception().
  9. frame.f_lineno closes and drains discarded iterators before publishing the
     destination PC so __del__ observes the source line; committed branch/jump
     callback raises report RAISE/PY_UNWIND at the destination line while
     keeping traceback tb_lineno at the source line.
"""

import dis
import sys
import unittest
import warnings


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
        mon.use_tool_id(self.TOOL_ID, "iter54c_test")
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


class TestDeadHandlerJumpAndBranches(unittest.TestCase):
    def test_jump_into_dead_except_rejected_without_rounding(self):
        def f():
            out = [1]
            try:
                pass
            except ValueError:
                out.append(2)  # base + 5 (dead handler)
            out.append(3)      # base + 6 (live line after handler)
            return out

        base = f.__code__.co_firstlineno
        events = []

        def tr(frame, ev, arg):
            if frame.f_code is f.__code__:
                if ev == "line" and not events and frame.f_lineno == base + 1:
                    try:
                        frame.f_lineno = base + 5
                        events.append("jumped")
                    except ValueError:
                        events.append("ValueError")
                return tr
            return None

        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always")
            sys.settrace(tr)
            try:
                res = f()
            finally:
                sys.settrace(None)

        self.assertEqual(events, ["ValueError"])
        self.assertEqual(res, [1, 3])
        self.assertEqual(caught, [])

    def test_jump_into_dead_except_star_rejected(self):
        def f():
            out = [1]
            try:
                pass
            except* KeyError:
                out.append(2)  # base + 5 (dead handler)
            out.append(3)      # base + 6
            return out

        base = f.__code__.co_firstlineno
        events = []

        def tr(frame, ev, arg):
            if frame.f_code is f.__code__:
                if ev == "line" and not events and frame.f_lineno == base + 1:
                    try:
                        frame.f_lineno = base + 5
                        events.append("jumped")
                    except ValueError:
                        events.append("ValueError")
                return tr
            return None

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)

        self.assertEqual(events, ["ValueError"])
        self.assertEqual(res, [1, 3])

    def test_jump_over_dead_except_to_live_line_succeeds(self):
        def f():
            out = [1]
            try:
                pass
            except ValueError:
                out.append(2)  # base + 5 (dead)
            out.append(3)      # base + 6 (live)
            return out

        base = f.__code__.co_firstlineno
        done = []

        def tr(frame, ev, arg):
            if frame.f_code is f.__code__:
                if ev == "line" and not done and frame.f_lineno == base + 2:
                    done.append(1)
                    frame.f_lineno = base + 6
                return tr
            return None

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)

        self.assertEqual(done, [1])
        self.assertEqual(res, [1, 3])

    def test_co_branches_includes_dead_except_and_except_star(self):
        def f(xs):
            for x in xs:
                try:
                    pass
                except ValueError:
                    if x:
                        x = 2
                try:
                    pass
                except* KeyError:
                    x = 3
            return x

        branches = list(f.__code__.co_branches())
        # Verify against bytecode disassembly: every FOR_ITER and POP_JUMP_IF_*
        # instruction (including dead except / except* checks and nested if).
        expected = []
        insns = list(dis.get_instructions(f.__code__))
        for idx, ins in enumerate(insns):
            if ins.opname == "FOR_ITER":
                next_off = insns[idx + 1].offset
                # FOR_ITER target skips END_FOR and POP_ITER (2 code units = 4 bytes)
                expected.append((ins.offset, next_off, ins.argval + 4))
            elif ins.opname in (
                "POP_JUMP_IF_FALSE",
                "POP_JUMP_IF_TRUE",
                "POP_JUMP_IF_NONE",
                "POP_JUMP_IF_NOT_NONE",
            ):
                # Skip NOT_TAKEN
                not_taken = insns[idx + 2].offset
                expected.append((ins.offset, not_taken, ins.argval))

        self.assertEqual(branches, expected)
        self.assertGreaterEqual(len(branches), 5)


class TestForIterBranchLeftHandler(_MonitorMixin, unittest.TestCase):
    def test_foriter_branch_left_raise_before_inner_try_valueerror(self):
        def f(n):
            r = []
            try:
                for i in range(n):
                    try:
                        r.append(i)
                    except ValueError:
                        pass
            except KeyError:
                r.append("outer")
            return r

        fired = []

        def cb(code, off, dst):
            if not fired:
                fired.append((off, dst))
                raise KeyError("left")

        E = sys.monitoring.events
        res = self._with_monitor(
            f.__code__, E.BRANCH_LEFT, {E.BRANCH_LEFT: cb}, lambda: f(2)
        )
        self.assertEqual(res, ["outer"])
        self.assertEqual(len(fired), 1)

    def test_foriter_branch_left_raise_before_inner_try_same_exc_hits_outer(self):
        def f(n):
            r = []
            try:
                for i in range(n):
                    try:
                        r.append(i)
                    except KeyError:
                        r.append("inner")
            except KeyError:
                r.append("outer")
            return r

        fired = []

        def cb(code, off, dst):
            if not fired:
                fired.append((off, dst))
                raise KeyError("left")

        E = sys.monitoring.events
        res = self._with_monitor(
            f.__code__, E.BRANCH_LEFT, {E.BRANCH_LEFT: cb}, lambda: f(2)
        )
        self.assertEqual(res, ["outer"])

    def test_foriter_branch_right_raise_into_try_nop_escapes(self):
        def f():
            r = []
            try:
                for i in range(0):
                    r.append(i)
                try:
                    r.append("after")
                except KeyError:
                    r.append("inner")
            except KeyError:
                r.append("outer")
            return r

        def cb(code, off, dst):
            raise KeyError("right")

        E = sys.monitoring.events
        with self.assertRaises(KeyError):
            self._with_monitor(
                f.__code__, E.BRANCH_RIGHT, {E.BRANCH_RIGHT: cb}, f
            )


class TestPyYieldMonitoringAndJumps(_MonitorMixin, unittest.TestCase):
    def test_py_yield_flocals_mutation_preserves_yielded_value(self):
        seen = []
        after = []

        def g():
            x = 1
            yield x
            after.append(x)

        def cb(code, off, val):
            seen.append(val)
            sys._getframe(1).f_locals["x"] = "patched"

        E = sys.monitoring.events
        res = self._with_monitor(
            g.__code__, E.PY_YIELD, {E.PY_YIELD: cb}, lambda: list(g())
        )
        self.assertEqual(res, [1])
        self.assertEqual(seen, [1])
        self.assertEqual(after, ["patched"])

    def test_py_yield_flocals_overwrite_with_finalizer(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(("del", self.tag))

        def g():
            x = Tracked("orig")
            yield x
            events.append(("after", x.tag))

        def cb(code, off, val):
            events.append(("cb", val.tag))
            sys._getframe(1).f_locals["x"] = Tracked("patched")

        E = sys.monitoring.events

        def run():
            gen = g()
            yielded = next(gen)
            events.append(("yielded", yielded.tag))
            del yielded
            with self.assertRaises(StopIteration):
                next(gen)

        self._with_monitor(g.__code__, E.PY_YIELD, {E.PY_YIELD: cb}, run)
        self.assertEqual(
            events[:3],
            [("cb", "orig"), ("yielded", "orig"), ("after", "patched")],
        )
        self.assertCountEqual(events[3:], [("del", "orig"), ("del", "patched")])

    def test_py_yield_from_and_async_gen_flocals_mutation(self):
        seen = []

        def sub():
            x = 1
            yield x

        def g():
            yield from sub()

        async def ag():
            x = 1
            yield x

        def cb(code, off, val):
            seen.append(val)
            sys._getframe(1).f_locals["x"] = "patched"

        E = sys.monitoring.events

        def run():
            out_g = list(g())
            try:
                ag().asend(None).send(None)
                out_ag = None
            except StopIteration as e:
                out_ag = e.value
            return out_g, out_ag

        out_g, out_ag = self._with_monitor(
            (sub.__code__, g.__code__, ag.__code__),
            E.PY_YIELD,
            {E.PY_YIELD: cb},
            run,
        )
        self.assertEqual(out_g, [1])
        self.assertEqual(seen[:2], [1, 1])
        self.assertEqual(len(seen), 3)
        self.assertEqual(out_ag, 1)

    def test_py_yield_temp_and_callback_raise_no_leak(self):
        destroyed = []

        class Box:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                destroyed.append(self.tag)

        def g_raise():
            x = Box("local_raise")
            yield x

        def g_temp():
            yield Box("temp_ok")

        def cb_raise(code, off, val):
            sys._getframe(1).f_locals["x"] = None
            raise RuntimeError("stop")

        def cb_ok(code, off, val):
            pass

        E = sys.monitoring.events
        with self.assertRaises(RuntimeError):
            self._with_monitor(
                g_raise.__code__,
                E.PY_YIELD,
                {E.PY_YIELD: cb_raise},
                lambda: next(g_raise()),
            )
        self.assertIn("local_raise", destroyed)

        def run_temp():
            items = list(g_temp())
            self.assertEqual(len(items), 1)
            self.assertEqual(items[0].tag, "temp_ok")
            items.clear()

        self._with_monitor(
            g_temp.__code__, E.PY_YIELD, {E.PY_YIELD: cb_ok}, run_temp
        )
        self.assertIn("temp_ok", destroyed)

    def test_py_yield_jump_to_for_header_exits_loop(self):
        out = []
        done = [False]

        def gen():
            for i in range(3):   # base + 1
                yield i          # base + 2
            out.append("end")    # base + 3

        base = gen.__code__.co_firstlineno

        def cb(code, off, val):
            out.append(("Y", val))
            if not done[0]:
                done[0] = True
                sys._getframe(1).f_lineno = base + 1

        E = sys.monitoring.events
        res = self._with_monitor(
            gen.__code__, E.PY_YIELD, {E.PY_YIELD: cb}, lambda: list(gen())
        )
        self.assertEqual(res, [])
        self.assertEqual(out, [("Y", 0), "end"])


class TestAsyncForCleanupThrowBranches(_MonitorMixin, unittest.TestCase):
    def _make_ait(self, n):
        class AIt:
            def __init__(self, limit):
                self.n = limit

            def __aiter__(self):
                return self

            async def __anext__(self):
                if self.n <= 0:
                    raise StopAsyncIteration
                self.n -= 1
                return self.n

        return AIt(n)

    def test_two_async_list_comps_branches_and_events(self):
        make_ait = self._make_ait

        async def f():
            a = [x async for x in make_ait(2)]
            b = [x async for x in make_ait(2)]
            return a, b

        branches = list(f.__code__.co_branches())
        self.assertEqual(len(branches), 2)
        log = []
        E = sys.monitoring.events

        def run():
            try:
                f().send(None)
            except StopIteration as e:
                return e.value
            return None

        res = self._with_monitor(
            f.__code__,
            E.BRANCH_LEFT | E.BRANCH_RIGHT,
            {
                E.BRANCH_LEFT: lambda c, s, d: log.append(("L", s, d)),
                E.BRANCH_RIGHT: lambda c, s, d: log.append(("R", s, d)),
            },
            run,
        )
        self.assertEqual(res, ([1, 0], [1, 0]))
        # Exact upstream behavior: no BRANCH_LEFT for async comprehensions,
        # and each BRANCH_RIGHT matches co_branches()'s (src, right) pair.
        expected_events = [("R", s, r) for s, _l, r in branches]
        self.assertEqual(log, expected_events)

    def test_set_dict_nested_and_mixed_async_comps(self):
        make_ait = self._make_ait

        async def f():
            s = {x async for x in make_ait(2)}
            d = {x: x async for x in make_ait(2)}
            nested = [[y async for y in make_ait(1)] async for x in make_ait(2)]
            total = 0
            async for z in make_ait(2):
                total += z
            return s, d, nested, total

        branches = list(f.__code__.co_branches())
        self.assertEqual(len(branches), 5)
        log = []
        E = sys.monitoring.events

        def run():
            try:
                f().send(None)
            except StopIteration as e:
                return e.value
            return None

        res = self._with_monitor(
            f.__code__,
            E.BRANCH_LEFT | E.BRANCH_RIGHT,
            {
                E.BRANCH_LEFT: lambda c, s, d: log.append(("L", s, d)),
                E.BRANCH_RIGHT: lambda c, s, d: log.append(("R", s, d)),
            },
            run,
        )
        self.assertEqual(res, ({0, 1}, {0: 0, 1: 1}, [[0], [0]], 1))
        # Only the regular `async for` loop (last branch) emits BRANCH_LEFT (2 items);
        # none of the 4 async comprehensions emit BRANCH_LEFT.
        left_events = [ev for ev in log if ev[0] == "L"]
        right_events = [ev for ev in log if ev[0] == "R"]
        self.assertEqual(len(left_events), 2)
        self.assertEqual(left_events[0], left_events[1])
        insns = list(dis.get_instructions(f.__code__))
        not_taken_pairs = [
            (insns[idx - 1].offset, insns[idx + 1].offset)
            for idx, ins in enumerate(insns)
            if ins.opname == "NOT_TAKEN"
        ]
        self.assertEqual(len(not_taken_pairs), 1)
        self.assertEqual(left_events, [("L", *not_taken_pairs[0])] * 2)
        # Every right event (s, r) must match a branch entry in co_branches().
        branch_rights = {(s, r) for s, _l, r in branches}
        for _tag, s, d in right_events:
            self.assertIn((s, d), branch_rights)


class TestLateForIterBranchRightOrder(_MonitorMixin, unittest.TestCase):
    def test_late_branch_right_in_next_runs_before_del(self):
        mon, E = sys.monitoring, sys.monitoring.events
        log = []

        class It:
            def __init__(self):
                self.i = 0

            def __iter__(self):
                return self

            def __next__(self):
                if self.i == 0:
                    self.i = 1
                    return 7
                log.append("exhaust")
                mon.set_local_events(self_tid, f.__code__, E.BRANCH_RIGHT)
                raise StopIteration

            def __del__(self):
                log.append("del")

        def f():
            for x in It():
                log.append(("item", x))
            log.append("after")

        self_tid = self.TOOL_ID
        self._with_monitor(
            f.__code__,
            0,
            {E.BRANCH_RIGHT: lambda c, s, d: log.append("right")},
            f,
        )
        self.assertEqual(log, [("item", 7), "exhaust", "right", "del", "after"])

    def test_late_branch_right_in_slot_iterator_runs_before_del(self):
        mon, E = sys.monitoring, sys.monitoring.events
        log = []

        class It:
            def __init__(self):
                self.i = 0

            def __iter__(self):
                return self

            def __next__(self):
                if self.i == 0:
                    self.i = 1
                    return 9
                log.append("exhaust")
                mon.set_local_events(self_tid, f.__code__, E.BRANCH_RIGHT)
                raise StopIteration

            def __del__(self):
                log.append("del")

        def f():
            for x in map(lambda v: v + 1, It()):
                log.append(("item", x))
            log.append("after")

        self_tid = self.TOOL_ID
        self._with_monitor(
            f.__code__,
            0,
            {E.BRANCH_RIGHT: lambda c, s, d: log.append("right")},
            f,
        )
        self.assertEqual(log, [("item", 10), "exhaust", "right", "del", "after"])

    def test_late_branch_right_in_generator_runs_before_exit(self):
        mon, E = sys.monitoring, sys.monitoring.events
        log = []

        def g():
            yield 1
            log.append("gen_arm")
            mon.set_local_events(
                self_tid, f.__code__, E.STOP_ITERATION | E.BRANCH_RIGHT
            )
            return "done"

        def f():
            for x in g():
                log.append(("item", x))
            log.append("after")

        self_tid = self.TOOL_ID
        self._with_monitor(
            f.__code__,
            0,
            {
                E.STOP_ITERATION: lambda c, o, e: log.append(("stop", e.value)),
                E.BRANCH_RIGHT: lambda c, s, d: log.append("right"),
            },
            f,
        )
        self.assertEqual(
            log, [("item", 1), "gen_arm", ("stop", "done"), "right", "after"]
        )

    def test_late_branch_right_callback_raise(self):
        mon, E = sys.monitoring, sys.monitoring.events
        log = []

        class It:
            def __init__(self):
                self.i = 0

            def __iter__(self):
                return self

            def __next__(self):
                if self.i == 0:
                    self.i = 1
                    return 1
                mon.set_local_events(self_tid, f.__code__, E.BRANCH_RIGHT)
                raise StopIteration

            def __del__(self):
                log.append("del")

        def f():
            try:
                for x in It():
                    log.append(("item", x))
                log.append("after")
            except KeyError:
                log.append("caught")

        def cb(c, s, d):
            log.append("right")
            raise KeyError("late")

        self_tid = self.TOOL_ID
        self._with_monitor(f.__code__, 0, {E.BRANCH_RIGHT: cb}, f)
        self.assertEqual(log, [("item", 1), "right", "del", "caught"])


class TestCommittedBranchJumpInExcept(_MonitorMixin, unittest.TestCase):
    def test_branch_left_redirect_within_except(self):
        log = []

        def f(flag):
            try:
                raise ValueError("v")
            except ValueError:
                if flag:                    # base + 4
                    log.append("in_except") # base + 5
                log.append(("end", str(sys.exception())))  # base + 6
            return log

        base = f.__code__.co_firstlineno
        done = [False]

        def cb(c, s, d):
            fr = sys._getframe(1)
            if not done[0] and fr.f_lineno == base + 4:
                done[0] = True
                fr.f_lineno = base + 6
                log.append("moved")

        E = sys.monitoring.events
        res = self._with_monitor(
            f.__code__, E.BRANCH_LEFT, {E.BRANCH_LEFT: cb}, lambda: f(True)
        )
        self.assertEqual(res, ["moved", ("end", "v")])

    def test_jump_redirect_within_except(self):
        log = []

        def f(flag):
            try:
                raise ValueError("v")
            except ValueError:
                if flag:                     # base + 4
                    log.append("branch_t")   # base + 5
                else:
                    log.append("branch_f")   # base + 7
                log.append("skipped")        # base + 8
                log.append(("end", str(sys.exception())))  # base + 9
            return log

        base = f.__code__.co_firstlineno
        done = [False]

        def cb_jump(c, s, d):
            if not done[0]:
                done[0] = True
                sys._getframe(1).f_lineno = base + 9
                log.append("moved_jump")

        E = sys.monitoring.events
        res = self._with_monitor(
            f.__code__, E.JUMP, {E.JUMP: cb_jump}, lambda: f(True)
        )
        self.assertEqual(res, ["branch_t", "moved_jump", ("end", "v")])
        self.assertIsNone(sys.exception())


class TestDestructorAndRaiseLineAttribution(_MonitorMixin, unittest.TestCase):
    def test_jump_del_observes_source_line(self):
        log = []
        target = []

        class It:
            def __init__(self, name):
                self.name = name

            def __iter__(self):
                return self

            def __next__(self):
                return 1

            def __del__(self):
                fr = target[0]
                log.append((self.name, fr.f_lineno - fr.f_code.co_firstlineno))

        def f():
            for _ in It("outer"):
                for _ in It("inner"):
                    return 0   # base + 3
            return 1           # base + 4

        base = f.__code__.co_firstlineno

        def tr(fr, ev, arg):
            if fr.f_code is f.__code__ and ev == "line" and fr.f_lineno == base + 3:
                target.append(fr)
                fr.f_lineno = base + 4
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
            target.clear()

        self.assertEqual(res, 1)
        self.assertEqual(log, [("inner", 3), ("outer", 3)])

    def test_committed_branch_raise_reports_dest_line_and_source_tb_lineno(self):
        def f(x):
            if x:          # base + 1
                return 1   # base + 2
            return 2       # base + 3

        code = f.__code__
        log = []
        E = sys.monitoring.events

        def cb_branch(c, s, d):
            raise KeyError("branch")

        def run():
            try:
                f(0)
            except KeyError as ex:
                return ex.__traceback__.tb_next.tb_lineno - code.co_firstlineno
            return None

        tb_rel = self._with_monitor(
            code,
            E.BRANCH_RIGHT,
            {
                E.BRANCH_RIGHT: cb_branch,
                E.RAISE: lambda c, o, e: log.append(("RAISE", _line_rel(c, o)))
                if c is code
                else None,
                E.PY_UNWIND: lambda c, o, e: log.append(("UNWIND", _line_rel(c, o)))
                if c is code
                else None,
            },
            run,
            global_events=E.RAISE | E.PY_UNWIND,
        )
        self.assertEqual(log, [("RAISE", 3), ("UNWIND", 3)])
        self.assertEqual(tb_rel, 1)

    def test_committed_jump_to_pass_raise_reports_pass_line_and_source_tb(self):
        def f(x):
            if x:          # base + 1
                x += 1     # base + 2
            else:
                x += 2     # base + 4
            pass           # base + 5
            return x + 1   # base + 6

        code = f.__code__
        log = []
        E = sys.monitoring.events

        def cb_jump(c, s, d):
            raise KeyError("jump")

        def run():
            try:
                f(1)
            except KeyError as ex:
                return ex.__traceback__.tb_next.tb_lineno - code.co_firstlineno
            return None

        tb_rel = self._with_monitor(
            code,
            E.JUMP,
            {
                E.JUMP: cb_jump,
                E.RAISE: lambda c, o, e: log.append(("RAISE", _line_rel(c, o)))
                if c is code
                else None,
                E.PY_UNWIND: lambda c, o, e: log.append(("UNWIND", _line_rel(c, o)))
                if c is code
                else None,
            },
            run,
            global_events=E.RAISE | E.PY_UNWIND,
        )
        self.assertEqual(log, [("RAISE", 5), ("UNWIND", 5)])
        self.assertEqual(tb_rel, 2)

    def test_committed_branch_redirect_and_raise_reports_orig_dest_line(self):
        def f(x):
            try:
                if x:             # base + 2
                    return 1      # base + 3
                x = 2             # base + 4
            except KeyError:
                return "caught"
            return 3              # base + 7

        code = f.__code__
        log = []
        E = sys.monitoring.events

        def cb_branch(c, s, d):
            sys._getframe(1).f_lineno = c.co_firstlineno + 7
            raise KeyError("redir")

        res = self._with_monitor(
            code,
            E.BRANCH_RIGHT,
            {
                E.BRANCH_RIGHT: cb_branch,
                E.RAISE: lambda c, o, e: log.append(("RAISE", _line_rel(c, o)))
                if c is code
                else None,
                E.PY_UNWIND: lambda c, o, e: log.append(("UNWIND", _line_rel(c, o)))
                if c is code
                else None,
            },
            lambda: f(False),
            global_events=E.RAISE | E.PY_UNWIND,
        )
        self.assertEqual(res, "caught")
        self.assertEqual(log, [("RAISE", 4)])


if __name__ == "__main__":
    unittest.main()
