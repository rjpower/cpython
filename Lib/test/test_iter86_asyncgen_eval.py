import asyncio
import gc
import inspect
import sys
import types
import unittest


def run_coro(coro):
    """Drive a coroutine to completion without an event loop (for pure sync awaits)."""
    try:
        coro.send(None)
    except StopIteration as e:
        return e.value
    raise AssertionError("coroutine suspended unexpectedly")


class YieldOnce:
    """Minimal awaitable that suspends once with a token and returns a sent value."""

    def __init__(self, token, resume_value=None):
        self.token = token
        self.resume_value = resume_value

    def __await__(self):
        val = yield self.token
        return self.resume_value if val is None else val


@types.coroutine
def multi_yield(tokens):
    last = None
    for tok in tokens:
        last = yield tok
    return last


class TestIter86AsyncGenEval(unittest.TestCase):
    def test_hot_async_for_values_and_state(self):
        async def agen(n):
            for i in range(n):
                if i % 3 == 0:
                    yield i
                elif i % 3 == 1:
                    yield f"s{i}"
                else:
                    yield (i, i + 1)

        async def consume(n):
            g = agen(n)
            self.assertEqual(inspect.getasyncgenstate(g), inspect.AGEN_CREATED)
            self.assertFalse(g.ag_running)
            out = []
            async for item in g:
                self.assertFalse(g.ag_running)
                self.assertEqual(inspect.getasyncgenstate(g), inspect.AGEN_SUSPENDED)
                out.append(item)
            self.assertFalse(g.ag_running)
            self.assertEqual(inspect.getasyncgenstate(g), inspect.AGEN_CLOSED)
            self.assertIsNone(g.ag_frame)
            # Re-iterating exhausted async generator yields nothing.
            extra = [x async for x in g]
            self.assertEqual(extra, [])
            return out

        for _ in range(40):
            res = run_coro(consume(30))
            self.assertEqual(len(res), 30)
            self.assertEqual(res[0], 0)
            self.assertEqual(res[1], "s1")
            self.assertEqual(res[2], (2, 3))

    def test_asend_across_yield_and_await(self):
        async def agen():
            got1 = yield "first"
            # Suspend inside an internal await; resumption must deliver the
            # awaited value, NOT replay ags_sendval (got1).
            awaited = await YieldOnce("wait_token")
            got2 = yield (got1, awaited)
            yield got2

        async def driver():
            g = agen()
            v1 = await g.asend(None)
            self.assertEqual(v1, "first")
            asend_aw = g.asend("sent_1")
            # Drive asend_aw manually across the internal await.
            tok = asend_aw.send(None)
            self.assertEqual(tok, "wait_token")
            self.assertTrue(g.ag_running)
            with self.assertRaises(StopIteration) as cm:
                asend_aw.send("from_wait")
            self.assertEqual(cm.exception.value, ("sent_1", "from_wait"))
            self.assertFalse(g.ag_running)
            v3 = await g.asend("sent_2")
            self.assertEqual(v3, "sent_2")
            with self.assertRaises(StopAsyncIteration):
                await g.asend("ignored")

        for _ in range(30):
            run_coro(driver())

    def test_asend_via_in_evaluator_send_across_await(self):
        async def inner_coro(x):
            r = await multi_yield(["t1", "t2"])
            return (x, r)

        async def agen(n):
            for i in range(n):
                res = await inner_coro(i)
                sent = yield res
                if sent is not None:
                    yield ("got", sent)

        async def consumer(n):
            g = agen(n)
            out = []
            async for item in g:
                out.append(item)
            return out

        async def run_with_loop():
            out = []
            for _ in range(20):
                coro = consumer(5)
                step_val = None
                while True:
                    try:
                        tok = coro.send(step_val)
                    except StopIteration as e:
                        out = e.value
                        break
                    self.assertIn(tok, ("t1", "t2"))
                    step_val = f"res_{tok}"
            return out

        res = run_coro(run_with_loop())
        self.assertEqual(res, [(i, "res_t2") for i in range(5)])

    def test_nested_async_generators_and_asyncio(self):
        async def leaf(n):
            for i in range(n):
                if i % 5 == 0:
                    await asyncio.sleep(0)
                yield i * 2

        async def middle(n):
            async for x in leaf(n):
                yield x + 1

        async def main():
            total = 0
            for _ in range(25):
                async for y in middle(20):
                    total += y
            return total

        expected = 25 * sum(i * 2 + 1 for i in range(20))
        self.assertEqual(asyncio.run(main()), expected)

    def test_try_finally_break_aclose_and_ignored_genexit(self):
        events = []

        async def normal_cleanup():
            try:
                yield 1
                yield 2
            finally:
                await asyncio.sleep(0)
                events.append("closed")

        async def ignoring_exit():
            try:
                yield 1
            except GeneratorExit:
                yield 2

        async def main():
            for _ in range(15):
                g = normal_cleanup()
                async for x in g:
                    self.assertEqual(x, 1)
                    break
                await g.aclose()
                self.assertEqual(inspect.getasyncgenstate(g), inspect.AGEN_CLOSED)
                self.assertFalse(g.ag_running)

            g2 = ignoring_exit()
            self.assertEqual(await anext(g2), 1)
            with self.assertRaisesRegex(RuntimeError, "ignored GeneratorExit"):
                await g2.aclose()
            self.assertFalse(g2.ag_running)

        asyncio.run(main())
        self.assertEqual(len(events), 15)

    def test_athrow_caught_and_uncaught(self):
        async def catcher():
            try:
                yield 1
            except ValueError as e:
                await asyncio.sleep(0)
                yield f"caught:{e}"
            yield 3

        async def uncaught():
            yield 1
            yield 2

        async def main():
            for _ in range(15):
                g = catcher()
                self.assertEqual(await anext(g), 1)
                self.assertEqual(await g.athrow(ValueError("boom")), "caught:boom")
                self.assertEqual(await anext(g), 3)
                self.assertEqual(await anext(g, "done"), "done")

                g2 = uncaught()
                self.assertEqual(await anext(g2), 1)
                with self.assertRaises(KeyError):
                    await g2.athrow(KeyError("bad"))
                self.assertFalse(g2.ag_running)
                self.assertEqual(inspect.getasyncgenstate(g2), inspect.AGEN_CLOSED)

        asyncio.run(main())

    def test_exception_unwinding_cleans_asend_and_ag_running(self):
        seen_running_in_del = []

        class Probe:
            def __init__(self, agen_ref):
                self.agen_ref = agen_ref

            def __del__(self):
                seen_running_in_del.append(self.agen_ref.ag_running)

        async def returning_agen(holder):
            p = Probe(holder[0])
            yield 1
            return
            yield p  # pragma: no cover

        async def failing_agen():
            yield 1
            raise RuntimeError("explode")

        async def driver():
            for _ in range(25):
                holder = []
                g = returning_agen(holder)
                holder.append(g)
                vals = [x async for x in g]
                self.assertEqual(vals, [1])
                self.assertFalse(g.ag_running)
                self.assertEqual(inspect.getasyncgenstate(g), inspect.AGEN_CLOSED)
                self.assertIsNone(g.ag_frame)

                g2 = failing_agen()
                vals2 = []
                with self.assertRaisesRegex(RuntimeError, "explode"):
                    async for x in g2:
                        vals2.append(x)
                self.assertEqual(vals2, [1])
                self.assertFalse(g2.ag_running)
                self.assertEqual(inspect.getasyncgenstate(g2), inspect.AGEN_CLOSED)
                self.assertIsNone(g2.ag_frame)

        run_coro(driver())
        self.assertTrue(len(seen_running_in_del) >= 25)
        self.assertTrue(all(seen_running_in_del))

    def test_concurrent_asend_reuse_and_just_started_non_none(self):
        async def waiting():
            await YieldOnce("pause")
            yield 42

        g = waiting()
        aw1 = g.asend(None)
        self.assertEqual(aw1.send(None), "pause")
        self.assertTrue(g.ag_running)

        # Concurrent asend while ag_running_async == 1 must fail cleanly.
        async def try_concurrent():
            return await g.asend(None)

        for _ in range(10):
            with self.assertRaisesRegex(RuntimeError, "already running"):
                run_coro(try_concurrent())
            self.assertTrue(g.ag_running)

        # Finish aw1 cleanly.
        with self.assertRaises(StopIteration) as cm:
            aw1.send("ok")
        self.assertEqual(cm.exception.value, 42)
        self.assertFalse(g.ag_running)

        # Reusing already awaited asend must raise RuntimeError.
        async def reuse(aw):
            return await aw

        for _ in range(10):
            with self.assertRaisesRegex(RuntimeError, "already awaited"):
                run_coro(reuse(aw1))

        # Sending non-None to just-started async generator must raise TypeError.
        async def fresh():
            yield 1

        async def bad_start():
            fg = fresh()
            try:
                await fg.asend(123)
            finally:
                self.assertFalse(fg.ag_running)

        for _ in range(10):
            with self.assertRaisesRegex(TypeError, "non-None"):
                run_coro(bad_start())

    def test_asyncgen_hooks(self):
        firstiters = 0
        finalizers = 0
        old_hooks = sys.get_asyncgen_hooks()

        def on_firstiter(agen):
            nonlocal firstiters
            firstiters += 1

        def on_finalizer(agen):
            nonlocal finalizers
            finalizers += 1

        sys.set_asyncgen_hooks(
            firstiter=on_firstiter,
            finalizer=on_finalizer,
        )
        try:
            async def agen():
                yield 1
                yield 2

            async def run_one():
                g = agen()
                self.assertEqual(await anext(g), 1)
                # Leave unclosed so finalizer hook runs on GC.

            for _ in range(15):
                run_coro(run_one())
            gc.collect()
            self.assertEqual(firstiters, 15)
            self.assertEqual(finalizers, 15)
        finally:
            sys.set_asyncgen_hooks(*old_hooks)

    def test_recursion_error_cleanup(self):
        async def rec_agen(depth):
            if depth <= 0:
                yield 1
                return
            async for x in rec_agen(depth - 1):
                yield x

        async def run_deep():
            return [x async for x in rec_agen(500)]

        old_limit = sys.getrecursionlimit()
        sys.setrecursionlimit(80)
        try:
            for _ in range(5):
                with self.assertRaises(RecursionError):
                    run_coro(run_deep())
        finally:
            sys.setrecursionlimit(old_limit)

    def test_polymorphic_send_respecialization(self):
        class CustomAsyncIter:
            def __init__(self, n):
                self.i = 0
                self.n = n

            def __aiter__(self):
                return self

            async def __anext__(self):
                if self.i >= self.n:
                    raise StopAsyncIteration
                v = self.i
                self.i += 1
                return v

        async def real_agen(n):
            for i in range(n):
                yield i

        async def loop_any(ait):
            s = 0
            async for x in ait:
                s += x
            return s

        for k in range(40):
            ait = real_agen(10) if (k % 2 == 0) else CustomAsyncIter(10)
            self.assertEqual(run_coro(loop_any(ait)), 45)

    def test_monitoring_py_yield_and_branch_events(self):
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID
        yield_types = []
        branch_events = []

        async def agen():
            yield 10
            await YieldOnce("tok")
            yield 20

        async def consumer():
            out = []
            async for x in agen():
                out.append(x)
            return out

        def on_yield(code, offset, retval):
            yield_types.append((code.co_name, type(retval).__name__))

        def on_branch_left(code, offset, dest):
            branch_events.append(("left", code.co_name))

        def on_branch_right(code, offset, dest):
            branch_events.append(("right", code.co_name))

        # Warm up first so JIT compiles both functions before enabling monitoring.
        for _ in range(25):
            c = consumer()
            self.assertEqual(c.send(None), "tok")
            with self.assertRaises(StopIteration) as cm:
                c.send("done")
            self.assertEqual(cm.exception.value, [10, 20])

        sys.monitoring.use_tool_id(tool, "test_iter86")
        try:
            sys.monitoring.register_callback(tool, E.PY_YIELD, on_yield)
            sys.monitoring.register_callback(tool, E.BRANCH_LEFT, on_branch_left)
            sys.monitoring.register_callback(tool, E.BRANCH_RIGHT, on_branch_right)
            sys.monitoring.set_local_events(tool, agen.__code__, E.PY_YIELD)
            sys.monitoring.set_local_events(
                tool, consumer.__code__, E.BRANCH_LEFT | E.BRANCH_RIGHT
            )

            c = consumer()
            self.assertEqual(c.send(None), "tok")
            with self.assertRaises(StopIteration) as cm:
                c.send("done")
            self.assertEqual(cm.exception.value, [10, 20])

            # Direct yields in async gen must report async_generator_wrapped_value;
            # delegated await yields raw token ("str").
            self.assertEqual(
                yield_types,
                [
                    ("agen", "async_generator_wrapped_value"),
                    ("agen", "str"),
                    ("agen", "async_generator_wrapped_value"),
                ],
            )
            self.assertEqual(
                branch_events,
                [("left", "consumer"), ("left", "consumer"), ("right", "consumer")],
            )
        finally:
            sys.monitoring.set_local_events(tool, agen.__code__, 0)
            sys.monitoring.set_local_events(tool, consumer.__code__, 0)
            sys.monitoring.register_callback(tool, E.PY_YIELD, None)
            sys.monitoring.register_callback(tool, E.BRANCH_LEFT, None)
            sys.monitoring.register_callback(tool, E.BRANCH_RIGHT, None)
            sys.monitoring.free_tool_id(tool)

    def test_monitoring_branch_left_raises_on_async_yield(self):
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID

        async def agen():
            yield 1
            yield 2

        async def consumer():
            out = []
            async for x in agen():
                out.append(x)
            return out

        for _ in range(25):
            self.assertEqual(run_coro(consumer()), [1, 2])

        def boom(code, offset, dest):
            raise ZeroDivisionError("from BRANCH_LEFT")

        sys.monitoring.use_tool_id(tool, "test_iter86_err")
        try:
            sys.monitoring.register_callback(tool, E.BRANCH_LEFT, boom)
            sys.monitoring.set_local_events(tool, consumer.__code__, E.BRANCH_LEFT)
            with self.assertRaisesRegex(ZeroDivisionError, "from BRANCH_LEFT"):
                run_coro(consumer())
        finally:
            sys.monitoring.set_local_events(tool, consumer.__code__, 0)
            sys.monitoring.register_callback(tool, E.BRANCH_LEFT, None)
            sys.monitoring.free_tool_id(tool)

    def test_mid_step_monitoring_enable_observer_fence(self):
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID
        seen = []

        async def agen(toggle_code):
            yield 1
            # Enable monitoring on consumer while consumer is suspended at Send.AsyncGen!
            sys.monitoring.set_local_events(tool, toggle_code, E.BRANCH_LEFT)
            yield 2

        async def consumer():
            out = []
            async for x in agen(consumer.__code__):
                out.append(x)
            return out

        def record(code, offset, dest):
            seen.append(code.co_name)

        sys.monitoring.use_tool_id(tool, "test_iter86_fence")
        try:
            sys.monitoring.register_callback(tool, E.BRANCH_LEFT, record)
            for _ in range(25):
                seen.clear()
                sys.monitoring.set_local_events(tool, consumer.__code__, 0)
                self.assertEqual(run_coro(consumer()), [1, 2])
                self.assertEqual(seen, ["consumer"])
        finally:
            sys.monitoring.set_local_events(tool, consumer.__code__, 0)
            sys.monitoring.register_callback(tool, E.BRANCH_LEFT, None)
            sys.monitoring.free_tool_id(tool)

    def test_gc_while_suspended(self):
        async def agen():
            x = [1, 2, 3]
            yield x
            await YieldOnce("gc_tok")
            yield x

        g = agen()
        self.assertEqual(run_coro(anext(g)), [1, 2, 3])
        gc.collect()
        aw = anext(g)
        self.assertEqual(aw.send(None), "gc_tok")
        gc.collect()
        with self.assertRaises(StopIteration) as cm:
            aw.send("ok")
        self.assertEqual(cm.exception.value, [1, 2, 3])
        gc.collect()
        with self.assertRaises(StopAsyncIteration):
            run_coro(anext(g))


if __name__ == "__main__":
    unittest.main()
