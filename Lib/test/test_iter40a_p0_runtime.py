"""Behavioral regression tests for runtime, trace-exit, FAST-upgrade,
PEP 523, generator recursion-limit, and list GC-untracking fixes.
"""

import gc
import sys
import traceback
import unittest
import weakref

from test import support

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


class UnpackStarWideTests(unittest.TestCase):
    """Starred unpacking and sequence patterns with after >= 256."""

    def test_unpack_star_after_256(self):
        lhs = ", ".join(["*m"] + [f"x{i}" for i in range(256)])
        ns = {}
        exec(
            f"def f(seq):\n"
            f"    {lhs} = seq\n"
            f"    return len(m), x0, x127, x255\n",
            ns,
        )
        f = ns["f"]
        for _ in range(10):
            self.assertEqual(f(range(260)), (4, 4, 131, 259))
            self.assertEqual(f(i for i in range(256)), (0, 0, 127, 255))
            with self.assertRaisesRegex(ValueError, "at least 256"):
                f([])
            with self.assertRaisesRegex(ValueError, "at least 256"):
                f([1, 2])

    def test_unpack_star_before_255_after_260(self):
        lhs = ", ".join(
            [f"a{i}" for i in range(255)]
            + ["*mid"]
            + [f"b{i}" for i in range(260)]
        )
        ns = {}
        exec(
            f"def f(seq):\n"
            f"    {lhs} = seq\n"
            f"    return a0, a254, mid, b0, b259\n",
            ns,
        )
        f = ns["f"]
        for _ in range(5):
            self.assertEqual(f(range(518)), (0, 254, [255, 256, 257], 258, 517))
            with self.assertRaisesRegex(ValueError, "at least 515"):
                f(range(514))

    def test_match_star_sequence_after_256(self):
        pats = ", ".join(["*r"] + [f"y{i}" for i in range(256)])
        ns = {}
        exec(
            f"def m(seq):\n"
            f"    match seq:\n"
            f"        case [{pats}]:\n"
            f"            return len(r), y0, y255\n"
            f"        case _:\n"
            f"            return None\n",
            ns,
        )
        m = ns["m"]
        for _ in range(10):
            self.assertEqual(m(list(range(260))), (4, 4, 259))
            self.assertEqual(m(list(range(256))), (0, 0, 255))
            self.assertIsNone(m([1, 2]))
            self.assertIsNone(m([]))


class TracedAsyncForExhaustionTests(unittest.TestCase):
    """Traced async for loops exhausting an async generator."""

    def test_traced_async_for_fast_exhaustion(self):
        async def agen():
            for i in range(5):
                yield i

        async def consume():
            s = 0
            async for x in agen():
                s += x
            return s

        for _ in range(500):
            c = consume()
            try:
                while True:
                    c.send(None)
            except StopIteration as e:
                self.assertEqual(e.value, 10)

    def test_traced_async_for_exhaustion_with_finalizer_reentry(self):
        finalizer_runs = []

        async def inner_agen():
            yield 42

        class ReentrantFinalizer:
            def __del__(self):
                try:
                    raise KeyError("inner")
                except KeyError:
                    pass

                async def run_inner():
                    total = 0
                    async for v in inner_agen():
                        total += v
                    return total

                coro = run_inner()
                try:
                    while True:
                        coro.send(None)
                except StopIteration as e:
                    finalizer_runs.append(e.value)

        async def outer_agen():
            for i in range(4):
                yield (i, ReentrantFinalizer())

        async def consume():
            s = 0
            async for i, _obj in outer_agen():
                s += i
            return s

        for _ in range(200):
            c = consume()
            try:
                while True:
                    c.send(None)
            except StopIteration as e:
                self.assertEqual(e.value, 6)
        self.assertGreater(len(finalizer_runs), 0)
        self.assertTrue(all(v == 42 for v in finalizer_runs))


class FastUpgradeRecursionTests(unittest.TestCase):
    """FAST-to-OPT upgrade under mutual and direct recursion."""

    def test_mutual_recursion_visitor_upgrade(self):
        class Node:
            def __init__(self, kind, children=()):
                self.kind = kind
                self.children = children

        class Visitor:
            def __init__(self):
                self.count = 0

            def visit(self, node):
                self.count += 1
                method = getattr(self, "visit_" + node.kind, self.generic_visit)
                return method(node)

            def generic_visit(self, node):
                total = 1
                for child in node.children:
                    total += self.visit(child)
                return total

            def visit_leaf(self, node):
                return 1

        # Build a nested tree to stress mutual recursion across warmup/upgrade.
        leaf = Node("leaf")
        tree = leaf
        for _ in range(8):
            tree = Node("branch", (tree, leaf, leaf))

        for _ in range(80):
            v = Visitor()
            res = v.visit(tree)
            self.assertEqual(res, 1 + 8 * 3)
            self.assertEqual(v.count, res)

    def test_direct_recursion_limit_and_recovery(self):
        def rec(n):
            return rec(n - 1) if n else 0

        for _ in range(30):
            self.assertEqual(rec(40), 0)
        with self.assertRaises(RecursionError):
            rec(10 ** 6)
        for _ in range(30):
            self.assertEqual(rec(40), 0)


class MonitoringFastLoweringTests(unittest.TestCase):
    """Monitoring instruction events on loop-free functions."""

    def _collect_instructions(self, func, *, prewarm=False, local=False):
        mon = sys.monitoring
        tool = mon.DEBUGGER_ID
        if prewarm:
            func()
        events = []

        def on_instr(code, offset):
            if code is func.__code__:
                events.append(offset)

        mon.use_tool_id(tool, "test_iter40a_mon")
        try:
            mon.register_callback(tool, mon.events.INSTRUCTION, on_instr)
            if local:
                mon.set_local_events(tool, func.__code__, mon.events.INSTRUCTION)
            else:
                mon.set_events(tool, mon.events.INSTRUCTION)
            func()
        finally:
            if local:
                mon.set_local_events(tool, func.__code__, 0)
            else:
                mon.set_events(tool, 0)
            mon.register_callback(tool, mon.events.INSTRUCTION, None)
            mon.free_tool_id(tool)
        return events

    def test_global_and_local_instruction_events_match_opt_ir(self):
        def make_func():
            def sample():
                a = 1
                b = 2
                c = 3
                return a + b + c
            return sample

        # Fresh function with global monitoring active establishes the
        # canonical optimized-IR instruction event sequence.
        baseline = self._collect_instructions(make_func(), prewarm=False, local=False)
        self.assertEqual(
            self._collect_instructions(make_func(), prewarm=True, local=False),
            baseline,
        )
        self.assertEqual(
            self._collect_instructions(make_func(), prewarm=False, local=True),
            baseline,
        )
        self.assertEqual(
            self._collect_instructions(make_func(), prewarm=True, local=True),
            baseline,
        )


@unittest.skipIf(_testinternalcapi is None, "requires _testinternalcapi")
class Pep523EvalFrameHookTests(unittest.TestCase):
    """PEP 523 eval-frame hooks must not be bypassed by compiled JIT paths."""

    def test_eval_frame_hook_with_and_without_specialization(self):
        def target(a, b):
            return a + b

        def caller(fn):
            return fn(1, 2)

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 5):
            self.assertEqual(caller(target), 3)

        for allow in (False, True):
            with self.subTest(allow=allow):
                calls = []
                try:
                    if allow:
                        _testinternalcapi.set_eval_frame_interp(calls)
                    else:
                        _testinternalcapi.set_eval_frame_record(calls)
                    n = _testinternalcapi.SPECIALIZATION_THRESHOLD + 5
                    for _ in range(n):
                        self.assertEqual(caller(target), 3)
                finally:
                    _testinternalcapi.set_eval_frame_default()
                self.assertEqual(calls.count("caller"), n)
                self.assertEqual(calls.count("target"), n)

        # Normal execution resumes after removing the hook.
        for _ in range(10):
            self.assertEqual(caller(target), 3)


class GeneratorRecursionLimitTests(unittest.TestCase):
    """Generator recursion limits under compiled Send.Gen chains."""

    def test_recursive_yield_from_hits_recursion_limit(self):
        def rec(n):
            if n:
                yield from rec(n - 1)
            yield n

        self.assertEqual(sum(rec(40)), sum(range(41)))
        old = sys.getrecursionlimit()
        sys.setrecursionlimit(max(old // 5, 120))
        self.addCleanup(sys.setrecursionlimit, old)
        with self.assertRaises(RecursionError):
            sum(rec(1000))

    def test_suspended_yield_from_chain_exceeding_lowered_limit(self):
        def leaf():
            for i in range(4):
                yield i

        def level(inner):
            r = yield from inner
            return r

        def run_chain(limit, observed):
            mon = sys.monitoring
            tool = mon.PROFILER_ID
            old = sys.getrecursionlimit()
            g = leaf()
            for _ in range(limit + 40):
                g = level(g)
            self.assertEqual(next(g), 0)
            sys.setrecursionlimit(limit)
            if observed:
                mon.use_tool_id(tool, "test_iter40a_gen_chain")
                mon.register_callback(tool, mon.events.PY_RESUME, lambda *a: None)
                mon.set_local_events(tool, level.__code__, mon.events.PY_RESUME)
            try:
                with support.catch_unraisable_exception():
                    try:
                        next(g)
                    except RecursionError as e:
                        tb = traceback.extract_tb(e.__traceback__)
                        return len(tb), tb[-1].name
                    finally:
                        del g
                return None
            finally:
                sys.setrecursionlimit(old)
                if observed:
                    mon.set_local_events(tool, level.__code__, 0)
                    mon.register_callback(tool, mon.events.PY_RESUME, None)
                    mon.free_tool_id(tool)

        walked = run_chain(180, observed=False)
        self.assertIsNotNone(walked)
        self.assertEqual(walked, run_chain(180, observed=True))
        self.assertEqual(walked[1], "level")


class ListGcUntrackingTests(unittest.TestCase):
    """Inline small-list construction preserves GC untracking semantics."""

    def test_primitive_small_lists_and_concat_stay_untracked(self):
        class Box:
            pass

        def make_prim_list():
            return [99]

        def make_prim4_list():
            return [1, "hi", None, 3.14]

        def make_gc_list(obj):
            return [1, obj]

        def concat_prim(base):
            return base + [99]

        l_prim = [1, 2, "hi", None, 3.14, True, (1, 2)]
        gc.collect()
        gc.collect()
        self.assertFalse(gc.is_tracked(l_prim))

        for _ in range(20):
            self.assertFalse(gc.is_tracked(make_prim_list()))
            self.assertFalse(gc.is_tracked(make_prim4_list()))
            self.assertFalse(gc.is_tracked(concat_prim(l_prim)))
            self.assertTrue(gc.is_tracked(make_gc_list(Box())))
            self.assertTrue(gc.is_tracked(make_gc_list([])))

        # Verify cycles containing inline-allocated lists are still collected.
        def make_cycle():
            b = Box()
            lst = [b]
            b.ref = lst
            return weakref.ref(b)

        ref = make_cycle()
        gc.collect()
        self.assertIsNone(ref())

    def test_multithreaded_monitoring_no_head_lock_deadlock(self):
        """Enabling global monitoring while another thread holds a live
        FAST-lowered frame must not self-deadlock on HEAD_LOCK."""
        import threading

        started = threading.Event()
        release = threading.Event()

        def worker():
            started.set()
            release.wait(timeout=5.0)

        t = threading.Thread(target=worker)
        t.start()
        try:
            self.assertTrue(started.wait(timeout=5.0))
            tool_id = 4
            sys.monitoring.use_tool_id(tool_id, "iter40_mt_mon")
            try:
                sys.monitoring.set_events(tool_id, sys.monitoring.events.LINE)
                sys.monitoring.set_events(tool_id, 0)
            finally:
                sys.monitoring.free_tool_id(tool_id)
        finally:
            release.set()
            t.join(timeout=5.0)
            self.assertFalse(t.is_alive())


if __name__ == "__main__":
    unittest.main()
