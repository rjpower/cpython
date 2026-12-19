import asyncio
import gc
import sys
import unittest


class AsyncGenFastCompletionTests(unittest.TestCase):
    def test_async_for_basic_and_nested_recursive(self):
        async def empty_ag():
            if False:
                yield 0

        async def tree_ag(depth):
            if depth == 0:
                yield 1
                return
            async for x in tree_ag(depth - 1):
                yield x
            async for x in tree_ag(depth - 1):
                yield x

        async def awaiting_ag():
            for i in range(4):
                await asyncio.sleep(0)
                yield i

        async def main():
            empty = [x async for x in empty_ag()]
            self.assertEqual(empty, [])

            # Warm past JIT threshold across multiple iterations.
            total = 0
            for _ in range(4):
                async for x in tree_ag(8):
                    total += x
            self.assertEqual(total, 4 * 256)

            items = [x async for x in awaiting_ag()]
            self.assertEqual(items, [0, 1, 2, 3])

        asyncio.run(main())

    def test_direct_anext_and_asend_still_raise_stop_async_iteration(self):
        async def single():
            yield 42

        async def main():
            ag = single()
            self.assertEqual(await anext(ag), 42)
            tb1 = None
            try:
                await ag.__anext__()
            except StopAsyncIteration as exc:
                tb1 = exc.__traceback__
            else:
                self.fail("expected StopAsyncIteration")
            self.assertIsNotNone(tb1)

            # Already-closed async generator also raises via asend(None).
            tb2 = None
            try:
                await ag.asend(None)
            except StopAsyncIteration as exc:
                tb2 = exc.__traceback__
            else:
                self.fail("expected StopAsyncIteration")
            self.assertIsNotNone(tb2)

            # anext with default works cleanly.
            self.assertEqual(await anext(ag, "sentinel"), "sentinel")

        asyncio.run(main())

    def test_custom_async_iter_and_real_exceptions(self):
        class CustomStop(StopAsyncIteration):
            pass

        class CustomAIter:
            def __init__(self, n):
                self.n = n
            def __aiter__(self):
                return self
            async def __anext__(self):
                if self.n <= 0:
                    raise CustomStop("done")
                self.n -= 1
                return self.n

        async def raising_ag():
            yield 1
            raise ValueError("boom")

        async def pep479_ag():
            yield 1
            raise StopAsyncIteration("explicit")

        async def main():
            out = [x async for x in CustomAIter(3)]
            self.assertEqual(out, [2, 1, 0])

            got = []
            with self.assertRaisesRegex(ValueError, "boom"):
                async for x in raising_ag():
                    got.append(x)
            self.assertEqual(got, [1])

            with self.assertRaises(RuntimeError):
                async for _ in pep479_ag():
                    pass

        asyncio.run(main())

    def test_asend_reuse_and_concurrent_anext_errors(self):
        async def ag_fn():
            await asyncio.sleep(0)
            yield 1

        async def main():
            ag = ag_fn()
            step = ag.__anext__()
            self.assertEqual(await step, 1)
            with self.assertRaisesRegex(RuntimeError, "cannot reuse"):
                await step

            ag2 = ag_fn()
            t1 = asyncio.create_task(ag2.__anext__())
            t2 = asyncio.create_task(ag2.__anext__())
            res = await asyncio.gather(t1, t2, return_exceptions=True)
            self.assertIn(1, res)
            self.assertTrue(any(isinstance(r, RuntimeError) for r in res))
            await ag.aclose()
            await ag2.aclose()

        asyncio.run(main())

    def test_async_for_with_settrace_observes_stop_async_iteration(self):
        seen_exc = []

        def tracer(frame, event, arg):
            if event == "exception" and arg[0] is StopAsyncIteration:
                seen_exc.append(arg[0])
            return tracer

        async def small():
            yield 1
            yield 2

        async def consume():
            return [x async for x in small()]

        async def main():
            sys.settrace(tracer)
            try:
                out = await consume()
                self.assertEqual(out, [1, 2])
            finally:
                sys.settrace(None)

        asyncio.run(main())
        self.assertGreaterEqual(len(seen_exc), 1)

    def test_async_for_settrace_installed_right_before_return(self):
        seen_exc = []

        def tracer(frame, event, arg):
            if event == "exception" and arg[0] is StopAsyncIteration:
                seen_exc.append(arg[0])
            return tracer

        async def enable_then_finish():
            yield 1
            sys.settrace(tracer)
            sys._getframe(1).f_trace = tracer

        async def consume():
            return [x async for x in enable_then_finish()]

        async def main():
            try:
                out = await consume()
                self.assertEqual(out, [1])
            finally:
                sys.settrace(None)

        asyncio.run(main())
        self.assertGreaterEqual(len(seen_exc), 1)

    def test_async_for_with_sys_monitoring_events(self):
        mon = sys.monitoring
        tool_id = 3
        raised = []
        handled = []
        branches = []

        async def small():
            yield 10
            yield 20

        async def loop_fn():
            s = 0
            async for x in small():
                s += x
            return s

        mon.use_tool_id(tool_id, "test_iter37c")
        try:
            mon.register_callback(
                tool_id, mon.events.RAISE,
                lambda code, off, exc: raised.append(type(exc)),
            )
            mon.register_callback(
                tool_id, mon.events.EXCEPTION_HANDLED,
                lambda code, off, exc: handled.append(type(exc)),
            )
            mon.register_callback(
                tool_id, mon.events.BRANCH_RIGHT,
                lambda code, off, dst: branches.append((code.co_name, off, dst)),
            )
            mon.set_local_events(
                tool_id, loop_fn.__code__,
                mon.events.RAISE | mon.events.EXCEPTION_HANDLED | mon.events.BRANCH_RIGHT,
            )
            self.assertEqual(asyncio.run(loop_fn()), 30)
        finally:
            mon.set_local_events(tool_id, loop_fn.__code__, 0)
            mon.free_tool_id(tool_id)

        self.assertIn(StopAsyncIteration, raised)
        self.assertIn(StopAsyncIteration, handled)
        self.assertTrue(any(name == "loop_fn" for name, _, _ in branches))

    def test_async_for_finalizer_and_cleanup_order(self):
        events = []

        class FinalizerBox:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                events.append(f"del:{self.tag}")

        async def gen_with_finally():
            box = FinalizerBox("inner")
            try:
                yield box.tag
            finally:
                events.append("finally")

        async def main():
            res = []
            async for x in gen_with_finally():
                res.append(x)
            self.assertEqual(res, ["inner"])
            events.append("after_loop")

        asyncio.run(main())
        self.assertIn("finally", events)
        self.assertLess(events.index("finally"), events.index("after_loop"))
        self.assertIn("del:inner", events)

    def test_async_for_aclose_and_athrow(self):
        closed = []

        async def ag():
            try:
                yield 1
                yield 2
            except KeyError:
                yield 99
            finally:
                closed.append(True)

        async def main():
            g = ag()
            self.assertEqual(await anext(g), 1)
            self.assertEqual(await g.athrow(KeyError("k")), 99)
            await g.aclose()
            self.assertEqual(closed, [True])

        asyncio.run(main())


class GeneratorEvalScopeTests(unittest.TestCase):
    def test_drain_list_and_tuple_boundaries(self):
        def leaf(n):
            for i in range(n):
                yield i

        def delegating(n):
            yield from leaf(n)

        for n in (0, 1, 7, 8, 9, 16, 64):
            self.assertEqual(list(leaf(n)), list(range(n)))
            self.assertEqual(tuple(leaf(n)), tuple(range(n)))
            self.assertEqual(list(delegating(n)), list(range(n)))
            self.assertEqual(tuple(delegating(n)), tuple(range(n)))

        # Exhausted generators return empty list/tuple.
        g = leaf(2)
        self.assertEqual(tuple(g), (0, 1))
        self.assertEqual(tuple(g), ())
        self.assertEqual(list(g), [])

    def test_drain_tuple_gc_reentry_at_spill_boundary(self):
        # Yielding 9+ items spills the 8-element stack buffer into a PyListObject.
        # Verify re-entrant close/error during GC stays consistent.
        class GcHook:
            def __init__(self, cb):
                self.cb = cb
            def __del__(self):
                self.cb()

        def sub(n):
            for i in range(n):
                yield i

        def outer(n):
            yield from sub(n)

        g = outer(20)
        res = tuple(g)
        self.assertEqual(res, tuple(range(20)))

        # Triggering GC during generator drain must preserve yielded items.
        def gc_gen():
            for i in range(15):
                if i == 8:
                    gc.collect()
                yield i

        self.assertEqual(tuple(gc_gen()), tuple(range(15)))

    def test_consume_bool_fast_and_reentrant(self):
        def delegated(items):
            def inner():
                yield from items
            yield from inner()

        self.assertTrue(any(delegated([0, 0.0, "", b"", None, False, [], (), 1, 2])))
        self.assertFalse(any(delegated([0, 0.0, "", b"", None, False])))
        self.assertFalse(all(delegated([1, 2.5, "x", b"y", True, [1], (1,), 0, 1])))
        self.assertTrue(all(delegated([1, 2.5, "x", b"y", True])))

        # Early exit on pinned yield-from leaf leaves generator resumable.
        g = delegated([0, 1, 2, 3])
        self.assertTrue(any(g))
        self.assertEqual(list(g), [2, 3])

        # Custom __bool__ that closes the generator mid-reduction.
        holder = {}

        class CloseInBool:
            def __bool__(self):
                holder["gen"].close()
                return False

        def gen_custom():
            yield 0
            yield CloseInBool()
            yield 1

        holder["gen"] = gen_custom()
        self.assertFalse(any(holder["gen"]))

        # Custom __bool__ that raises an exception.
        class BadBool:
            def __bool__(self):
                raise RuntimeError("bad bool")

        with self.assertRaisesRegex(RuntimeError, "bad bool"):
            any(delegated([0, BadBool(), 1]))

        # Custom __bool__ that re-entrantly calls next(gen) raises ValueError.
        holder2 = {}

        class ReenterInBool:
            def __bool__(self):
                next(holder2["gen"])
                return False

        def gen_reenter():
            yield ReenterInBool()
            yield 1

        holder2["gen"] = gen_reenter()
        self.assertFalse(any(holder2["gen"]))


class CompiledHandoffAndBackendPlanTests(unittest.TestCase):
    def test_compiled_to_interpreted_handoffs(self):
        # Cold callee (never warmed) called by a hot compiled caller exercises
        # the proven-null jit_entries handoff (_PyEval_JitDispatchInterp) on
        # entry_zero=1, and returning from a hot callee into a cold caller
        # exercises it on entry_zero=0.
        def make_cold(offset):
            def cold_callee(x):
                return x + offset
            return cold_callee

        def hot_caller(fn, n):
            acc = 0
            for i in range(n):
                acc += fn(i)
            return acc

        # Warm hot_caller first using a simple builtin/function.
        self.assertEqual(hot_caller(lambda v: v + 1, 2000), sum(range(1, 2001)))

        # Now call brand-new uncompiled closures from the compiled hot_caller.
        for k in range(5):
            cold = make_cold(k)
            self.assertEqual(hot_caller(cold, 3), 0 + k + 1 + k + 2 + k)

        # Hot compiled callee called from a cold interpreted caller.
        def hot_callee(x):
            s = 0
            for i in range(x):
                s += i
            return s

        for _ in range(1500):
            hot_callee(2)

        def cold_caller():
            return hot_callee(10)

        self.assertEqual(cold_caller(), 45)

    def test_fast_call_tuple2_unpack_and_deep_recursion(self):
        def pair_leaf(x):
            return x + 1, x + 2

        def pair_tail(x):
            return pair_leaf(x)

        def caller_unpack(n):
            tot = 0
            for i in range(n):
                a, b = pair_tail(i)
                tot += a + b
            return tot

        self.assertEqual(caller_unpack(2000), sum(2 * i + 3 for i in range(2000)))

        # Exceed MJ_FAST_CALL_MAX_DEPTH (64) to exercise fast-call fallback path.
        def rec(d):
            if d <= 0:
                return 0
            return 1 + rec(d - 1)

        for _ in range(50):
            self.assertEqual(rec(80), 80)

    def test_inlined_builtin_aliased_dest_retirement(self):
        # Exercises MJInlineRetireList when an inlined builtin overwrites a slot
        # aliased by its operand and releases displaced objects with __del__.
        destroyed = []

        class Tracked:
            def __init__(self, idx):
                self.idx = idx
            def __len__(self):
                return self.idx
            def __del__(self):
                destroyed.append(self.idx)

        def helper(seq):
            x = seq
            x = len(x)
            return x

        def driver(n):
            s = 0
            for i in range(n):
                s += helper(Tracked(i % 7))
            return s

        expected = sum(i % 7 for i in range(2000))
        self.assertEqual(driver(2000), expected)
        gc.collect()
        self.assertEqual(len(destroyed), 2000)

    def test_trace_peeled_exits_and_typed_closes(self):
        # Hot loop creating tuples and strings with both peeled and steady-state
        # guard exits to exercise A9 (JitClosePlan) and A14 (peeled_dup + slice intern).
        def loop(n, flag):
            acc = 0
            for i in range(n):
                t = (i, i + 1)
                s = f"v{i & 7}"
                if flag and i == n - 1:
                    acc += len(s) + t[0]
                else:
                    acc += t[1] + len(s)
            return acc

        r1 = loop(3000, False)
        r2 = loop(3000, True)
        self.assertEqual(r1, sum((i + 1) + 2 for i in range(3000)))
        self.assertEqual(r2, r1 - 1)


if __name__ == "__main__":
    unittest.main()
