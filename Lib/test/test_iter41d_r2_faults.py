"""Behavioral regression tests for Round 2 fault-hunt fixes (Track 41D).

Covers:
  1. Wide UNPACK_SEQUENCE and UNPACK_EX (including match sequence patterns,
     reused targets, >4095 and >65530 counts, infinite-iterator rejection,
     mid-unpack / mid-store exceptions, and nested wide unpacks).
  2. sys.monitoring BRANCH vs BRANCH_LEFT/BRANCH_RIGHT DISABLE semantics.
  3. sys.monitoring LINE DISABLE persistence across unrelated set_events().
  4. sys.monitoring CALL DISABLE preserving in-flight C_RETURN / C_RAISE.
  5. frame.f_lineno jumps inside for / with / except / nested blocks, plus
     rejection of invalid jumps into for / with / sibling blocks.
"""

import gc
import itertools
import sys
import unittest
import warnings
import weakref


class WideUnpackTests(unittest.TestCase):
    def test_unpack_sequence_thresholds_and_wide(self):
        for n in (254, 255, 256, 257, 1024, 4096, 32768, 65534):
            with self.subTest(n=n):
                tgts = ", ".join(["z"] * n)
                ns = {}
                exec(f"def u(it):\n    {tgts} = it\n    return z\n", ns)
                u = ns["u"]
                self.assertEqual(u(range(n)), n - 1)
                self.assertEqual(u(tuple(range(n))), n - 1)
                self.assertEqual(u(list(range(n))), n - 1)

    def test_unpack_star_wide_reused_targets(self):
        for after in (255, 256, 4096, 32768, 65530, 65534):
            with self.subTest(after=after):
                tgts = ", ".join(f"z{j % 4}" for j in range(after))
                ns = {}
                exec(f"def u(it):\n    *s, {tgts} = it\n    return len(s), z0, z1, z2, z3\n", ns)
                u = ns["u"]
                # Exact minimum length -> empty star list
                res = u(range(after))
                self.assertEqual(res[0], 0)
                # Last 4 indices in 0..after-1 land on z{(after-1)%4} etc.
                last = after - 1
                self.assertEqual(res[1 + (last % 4)], last)
                # Extra elements go into *s
                res2 = u(range(after + 5))
                self.assertEqual(res2[0], 5)
                self.assertEqual(res2[1 + ((after - 1) % 4)], after + 4)

    def test_unpack_star_before_and_after_plus_match(self):
        k = 4096
        ns = {}
        exec(
            f"def f(seq):\n"
            f"    a, b, *mid, {', '.join(['_'] * k)} = seq\n"
            f"    return a, b, len(mid), _\n",
            ns,
        )
        self.assertEqual(ns["f"](range(k + 5)), (0, 1, 3, k + 4))

        ns2 = {}
        exec(
            f"def g(seq):\n"
            f"    match seq:\n"
            f"        case [*m, {', '.join(['_'] * k)}]:\n"
            f"            return len(m)\n"
            f"        case _:\n"
            f"            return -1\n",
            ns2,
        )
        self.assertEqual(ns2["g"](list(range(k + 3))), 3)
        self.assertEqual(ns2["g"](list(range(k - 1))), -1)

    def test_wide_unpack_hot_loop_jit_and_trace(self):
        k = 300
        tgts = ", ".join(f"z{j % 3}" for j in range(k))
        ns = {}
        exec(
            f"def f(seq):\n"
            f"    acc = 0\n"
            f"    for _ in range(40):\n"
            f"        a, *mid, {tgts} = seq\n"
            f"        acc += a + len(mid) + z0 + z1 + z2\n"
            f"    return acc\n",
            ns,
        )
        seq = list(range(k + 4))
        expected = 40 * (0 + 3 + (k + 1) + (k + 2) + (k + 3))
        self.assertEqual(ns["f"](seq), expected)

    def test_wide_unpack_errors_and_infinite_iterator(self):
        n = 512
        ns = {}
        exec(
            f"def u_seq(it):\n"
            f"    x = 'sentinel'\n"
            f"    {', '.join(['x'] * n)} = it\n"
            f"    return x\n"
            f"def u_star(it):\n"
            f"    a = 'sentinel'\n"
            f"    a, *m, {', '.join(['_'] * n)} = it\n"
            f"    return a, m\n",
            ns,
        )
        u_seq = ns["u_seq"]
        u_star = ns["u_star"]

        with self.assertRaisesRegex(TypeError, "cannot unpack non-iterable int object"):
            u_seq(42)
        with self.assertRaisesRegex(TypeError, "cannot unpack non-iterable int object"):
            u_star(42)

        with self.assertRaisesRegex(ValueError, f"not enough values to unpack \\(expected {n}, got 10\\)"):
            u_seq(range(10))
        with self.assertRaisesRegex(ValueError, f"too many values to unpack \\(expected {n}, got {n + 3}\\)"):
            u_seq(list(range(n + 3)))
        with self.assertRaisesRegex(ValueError, f"too many values to unpack \\(expected {n}\\)"):
            # Must stop after n + 1 items rather than exhausting infinite iterator.
            u_seq(itertools.count())

        with self.assertRaisesRegex(ValueError, f"not enough values to unpack \\(expected at least {n + 1}, got 10\\)"):
            u_star(range(10))

        # Mid-iteration custom error must leave existing bindings untouched.
        def failing_gen():
            for i in range(100):
                yield i
            raise ZeroDivisionError("boom")

        with self.assertRaises(ZeroDivisionError):
            u_seq(failing_gen())

    def test_wide_unpack_target_store_exception_cleans_up(self):
        class Tracked:
            pass

        class BadTarget:
            def __setattr__(self, name, value):
                raise RuntimeError("store failed")

        n = 400
        tgts = ["first", "bad.attr"] + ["_"] * (n - 2)
        ns = {}
        exec(
            f"def f(seq, bad):\n"
            f"    first = None\n"
            f"    try:\n"
            f"        {', '.join(tgts)} = seq\n"
            f"    except RuntimeError:\n"
            f"        return first\n"
            f"    return 'unexpected'\n",
            ns,
        )
        items = [Tracked() for _ in range(n)]
        refs = [weakref.ref(obj) for obj in items]
        first = ns["f"](items, BadTarget())
        self.assertIs(first, items[0])
        del items, first
        gc.collect()
        self.assertTrue(all(r() is None for r in refs))

    def test_nested_wide_unpack(self):
        outer = 300
        inner = 300
        inner_tgts = ", ".join(["b"] * inner)
        outer_tgts = f"a, ({inner_tgts}), " + ", ".join(["c"] * (outer - 2))
        ns = {}
        exec(
            f"def f(seq):\n"
            f"    {outer_tgts} = seq\n"
            f"    return a, b, c\n",
            ns,
        )
        seq = [10, list(range(inner))] + list(range(outer - 2))
        self.assertEqual(ns["f"](seq), (10, inner - 1, outer - 3))


class MonitoringR2Tests(unittest.TestCase):
    TOOL = 2
    TOOL2 = 3

    def setUp(self):
        sys.monitoring.use_tool_id(self.TOOL, "test_iter41d_1")
        sys.monitoring.use_tool_id(self.TOOL2, "test_iter41d_2")

    def tearDown(self):
        for tool in (self.TOOL, self.TOOL2):
            sys.monitoring.set_events(tool, 0)
            for ev_id in (
                sys.monitoring.events.LINE,
                sys.monitoring.events.CALL,
                sys.monitoring.events.C_RETURN,
                sys.monitoring.events.C_RAISE,
                sys.monitoring.events.BRANCH,
                sys.monitoring.events.BRANCH_LEFT,
                sys.monitoring.events.BRANCH_RIGHT,
                sys.monitoring.events.PY_START,
            ):
                sys.monitoring.register_callback(tool, ev_id, None)
            sys.monitoring.free_tool_id(tool)
        sys.monitoring.restart_events()

    def test_branch_left_right_disable_independently_and_legacy_branch_symmetric(self):
        ev = sys.monitoring.events

        def f(vals):
            acc = 0
            for x in vals:
                if x:
                    acc += 1
            return acc

        # Separate BRANCH_LEFT and BRANCH_RIGHT disable independently.
        for vals in ([False, True], [True, False]):
            with self.subTest(mode="split", vals=vals):
                seen = []
                def on_left(code, off, dest):
                    seen.append(("L", off, dest))
                    return sys.monitoring.DISABLE
                def on_right(code, off, dest):
                    seen.append(("R", off, dest))
                    return sys.monitoring.DISABLE
                sys.monitoring.register_callback(self.TOOL, ev.BRANCH_LEFT, on_left)
                sys.monitoring.register_callback(self.TOOL, ev.BRANCH_RIGHT, on_right)
                sys.monitoring.set_local_events(self.TOOL, f.__code__, ev.BRANCH_LEFT | ev.BRANCH_RIGHT)
                try:
                    f(vals)
                finally:
                    sys.monitoring.set_local_events(self.TOOL, f.__code__, 0)
                    sys.monitoring.restart_events()
                # FOR_ITER fires L (yield) and R (exhaust); `if x:` fires both L and R.
                kinds = [k for k, _, _ in seen]
                self.assertEqual(kinds.count("L"), 2)
                self.assertEqual(kinds.count("R"), 2)

        # Legacy BRANCH disables both directions symmetrically per PEP 669.
        for vals in ([False, True], [True, False]):
            with self.subTest(mode="legacy", vals=vals):
                seen = []
                def on_branch(code, off, dest):
                    seen.append((off, dest))
                    return sys.monitoring.DISABLE
                sys.monitoring.register_callback(self.TOOL, ev.BRANCH, on_branch)
                sys.monitoring.set_local_events(self.TOOL, f.__code__, ev.BRANCH)
                try:
                    f(vals)
                finally:
                    sys.monitoring.set_local_events(self.TOOL, f.__code__, 0)
                    sys.monitoring.restart_events()
                self.assertEqual(len(seen), 2)

    def test_line_disable_not_rearmed_by_unrelated_set_events(self):
        ev = sys.monitoring.events
        seen = []

        def on_line(code, line):
            seen.append(line)
            return sys.monitoring.DISABLE

        def f(n):
            for i in range(n):
                if i == 0:
                    try:
                        1 // 0
                    except ZeroDivisionError:
                        pass

        sys.monitoring.register_callback(self.TOOL, ev.LINE, on_line)
        sys.monitoring.set_local_events(self.TOOL, f.__code__, ev.LINE)
        try:
            f(3)
            before_count = len(seen)
            self.assertGreater(before_count, 0)
            seen.append("|")
            # Unrelated global event must NOT re-arm disabled LINE sites.
            sys.monitoring.set_events(self.TOOL, ev.PY_START)
            f(3)
            self.assertEqual(seen[before_count:], ["|"])
            # Explicit restart_events() MUST re-arm all LINE sites.
            sys.monitoring.restart_events()
            f(3)
            self.assertGreater(len(seen), before_count + 1)
        finally:
            sys.monitoring.set_local_events(self.TOOL, f.__code__, 0)
            sys.monitoring.set_events(self.TOOL, 0)

    def test_line_disable_multi_tool_with_set_events(self):
        ev = sys.monitoring.events
        seen1, seen2 = [], []

        def on_line1(code, line):
            seen1.append(line)
            return sys.monitoring.DISABLE

        def on_line2(code, line):
            seen2.append(line)

        def f():
            try:
                1 // 0
            except ZeroDivisionError:
                pass

        sys.monitoring.register_callback(self.TOOL, ev.LINE, on_line1)
        sys.monitoring.register_callback(self.TOOL2, ev.LINE, on_line2)
        sys.monitoring.set_local_events(self.TOOL, f.__code__, ev.LINE)
        sys.monitoring.set_local_events(self.TOOL2, f.__code__, ev.LINE)
        try:
            f()
            c1 = len(seen1)
            c2 = len(seen2)
            sys.monitoring.set_events(self.TOOL, ev.PY_START)
            f()
            self.assertEqual(len(seen1), c1)
            self.assertEqual(len(seen2), c2 * 2)
        finally:
            sys.monitoring.set_local_events(self.TOOL, f.__code__, 0)
            sys.monitoring.set_local_events(self.TOOL2, f.__code__, 0)
            sys.monitoring.set_events(self.TOOL, 0)

    def test_call_disable_preserves_inflight_c_return_and_c_raise(self):
        ev = sys.monitoring.events
        counts = {}

        def mk(name, disable=False):
            def cb(*args):
                counts[name] = counts.get(name, 0) + 1
                if disable:
                    return sys.monitoring.DISABLE
            return cb

        def f():
            x = len((1, 2))
            try:
                int("bad")
            except ValueError:
                pass
            return x

        sys.monitoring.register_callback(self.TOOL, ev.CALL, mk("call", True))
        sys.monitoring.register_callback(self.TOOL, ev.C_RETURN, mk("c_return"))
        sys.monitoring.register_callback(self.TOOL, ev.C_RAISE, mk("c_raise"))
        sys.monitoring.set_local_events(
            self.TOOL, f.__code__, ev.CALL | ev.C_RETURN | ev.C_RAISE
        )
        try:
            self.assertEqual(f(), 2)
            self.assertEqual(f(), 2)
        finally:
            sys.monitoring.set_local_events(self.TOOL, f.__code__, 0)
        self.assertEqual(
            sorted(counts.items()),
            [("c_raise", 1), ("c_return", 1), ("call", 2)],
        )

    def test_call_disable_polymorphic_and_recursive_c_calls(self):
        ev = sys.monitoring.events
        events = []

        def on_call(code, off, callable_obj, arg0):
            events.append(("call", getattr(callable_obj, "__name__", str(callable_obj))))
            return sys.monitoring.DISABLE

        def on_cret(code, off, callable_obj, arg0):
            events.append(("c_return", getattr(callable_obj, "__name__", str(callable_obj))))

        def py_fn(x):
            return len(x)

        def poly(funcs):
            total = 0
            for fn in funcs:
                total += fn((1, 2))
            return total

        sys.monitoring.register_callback(self.TOOL, ev.CALL, on_call)
        sys.monitoring.register_callback(self.TOOL, ev.C_RETURN, on_cret)
        sys.monitoring.set_local_events(
            self.TOOL, poly.__code__, ev.CALL | ev.C_RETURN | ev.C_RAISE
        )
        try:
            self.assertEqual(poly([py_fn, len]), 4)
        finally:
            sys.monitoring.set_local_events(self.TOOL, poly.__code__, 0)
        # First call is py_fn -> CALL fires & disables site; second call is len ->
        # site already disabled so neither CALL nor C_RETURN fires.
        self.assertEqual(events, [("call", "py_fn")])

        # Recursive C call: map(inner, [1, 2]) where both outer and inner disable CALL.
        events.clear()
        def inner(x):
            return abs(-x)
        def outer():
            return list(map(inner, [1, 2]))

        sys.monitoring.set_local_events(
            self.TOOL, outer.__code__, ev.CALL | ev.C_RETURN | ev.C_RAISE
        )
        sys.monitoring.set_local_events(
            self.TOOL, inner.__code__, ev.CALL | ev.C_RETURN | ev.C_RAISE
        )
        try:
            self.assertEqual(outer(), [1, 2])
            self.assertEqual(outer(), [1, 2])
        finally:
            sys.monitoring.set_local_events(self.TOOL, outer.__code__, 0)
            sys.monitoring.set_local_events(self.TOOL, inner.__code__, 0)
        self.assertEqual(events.count(("call", "list")), 1)
        self.assertEqual(events.count(("c_return", "list")), 1)
        self.assertEqual(events.count(("call", "map")), 1)
        self.assertEqual(events.count(("c_return", "map")), 1)
        self.assertEqual(events.count(("call", "abs")), 1)
        self.assertEqual(events.count(("c_return", "abs")), 1)


class FrameLinenoJumpTests(unittest.TestCase):
    def _run_jump(self, fn, from_rel, to_rel, once=True):
        base = fn.__code__.co_firstlineno
        jumped = [False]

        def tracer(frame, event, arg):
            if (
                frame.f_code is fn.__code__
                and event == "line"
                and frame.f_lineno == base + from_rel
                and (not once or not jumped[0])
            ):
                jumped[0] = True
                frame.f_lineno = base + to_rel
            return tracer

        sys.settrace(tracer)
        try:
            return ("OK", fn())
        except Exception as e:
            return (type(e).__name__, str(e))
        finally:
            sys.settrace(None)

    def test_jump_forward_and_backward_in_for_loops(self):
        def in_for_range():
            acc = 0
            for i in range(3):
                acc += 1000
                acc += 1
            return acc

        # Every iteration skips `acc += 1000`
        self.assertEqual(self._run_jump(in_for_range, 3, 4, once=False), ("OK", 3))
        # Single backward replay of `acc += 1000`
        self.assertEqual(self._run_jump(in_for_range, 4, 3, once=True), ("OK", 4003))

        # Generic (non-indexed) generator iterator
        def gen():
            yield 10
            yield 20

        def in_for_gen():
            acc = 0
            for x in gen():
                acc += 1000
                acc += x
            return acc

        self.assertEqual(self._run_jump(in_for_gen, 3, 4, once=False), ("OK", 30))
        self.assertEqual(self._run_jump(in_for_gen, 4, 3, once=True), ("OK", 3030))

    def test_jump_forward_and_backward_in_with_block(self):
        log = []

        class CM:
            def __enter__(self):
                log.append("enter")
                return 1
            def __exit__(self, *args):
                log.append("exit")
                return False

        def in_with():
            acc = 0
            with CM():
                acc += 1000
                acc += 1
            return acc

        self.assertEqual(self._run_jump(in_with, 3, 4, once=True), ("OK", 1))
        self.assertEqual(log, ["enter", "exit"])

        log.clear()
        self.assertEqual(self._run_jump(in_with, 4, 3, once=True), ("OK", 2001))
        self.assertEqual(log, ["enter", "exit"])

    def test_jump_in_nested_for_with_and_except(self):
        log = []

        class CM:
            def __enter__(self):
                log.append("enter")
                return 1
            def __exit__(self, *args):
                log.append("exit")
                return False

        def nested_for_with():
            acc = 0
            for _ in range(2):
                with CM():
                    acc += 1000
                    acc += 1
            return acc

        self.assertEqual(self._run_jump(nested_for_with, 4, 5, once=False), ("OK", 2))
        self.assertEqual(log, ["enter", "exit", "enter", "exit"])

        def for_in_except():
            acc = 0
            try:
                1 // 0
            except ZeroDivisionError:
                for _ in range(3):
                    acc += 1000
                    acc += 1
            return acc

        self.assertEqual(self._run_jump(for_in_except, 6, 7, once=True), ("OK", 2003))

        log.clear()
        def with_in_except():
            acc = 0
            try:
                1 // 0
            except ZeroDivisionError:
                with CM():
                    acc += 1000
                    acc += 1
            return acc

        self.assertEqual(self._run_jump(with_in_except, 6, 7, once=True), ("OK", 1))
        self.assertEqual(log, ["enter", "exit"])

    def test_jump_out_of_for_and_with_retires_resources(self):
        class TrackedCM:
            def __enter__(self):
                return self
            def __exit__(self, *args):
                return False

        refs = []
        def out_of_with():
            acc = 0
            cm = TrackedCM()
            refs.append(weakref.ref(cm))
            with cm:
                del cm
                acc += 1000
            acc += 1
            return acc

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            self.assertEqual(self._run_jump(out_of_with, 6, 7, once=True), ("OK", 1))
        gc.collect()
        self.assertIsNone(refs[0]())

    def test_invalid_jumps_into_for_with_and_siblings_rejected(self):
        class CM:
            def __enter__(self):
                return 1
            def __exit__(self, *args):
                return False

        def into_for():
            acc = 0
            acc += 10
            for _ in range(3):
                acc += 1000
            return acc

        kind, _ = self._run_jump(into_for, 2, 4, once=True)
        self.assertEqual(kind, "ValueError")

        def into_with():
            acc = 0
            acc += 10
            with CM():
                acc += 1000
            return acc

        kind, _ = self._run_jump(into_with, 2, 4, once=True)
        self.assertEqual(kind, "ValueError")

        def sibling_fors():
            acc = 0
            for _ in range(2):
                acc += 10
            for _ in range(2):
                acc += 100
            return acc

        kind, _ = self._run_jump(sibling_fors, 3, 5, once=True)
        self.assertEqual(kind, "ValueError")

        def sibling_withs():
            acc = 0
            with CM():
                acc += 10
            with CM():
                acc += 100
            return acc

        kind, _ = self._run_jump(sibling_withs, 3, 5, once=True)
        self.assertEqual(kind, "ValueError")


if __name__ == "__main__":
    unittest.main()
