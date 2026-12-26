import asyncio
import contextvars
import inspect
import math
import types
import unittest

try:
    import _asyncio
except ImportError:
    _asyncio = None


class _BadBool:
    def __bool__(self):
        raise RuntimeError("bad bool evaluated")


@unittest.skipIf(_asyncio is None, "requires _asyncio")
class Iter84AsyncioEagerTests(unittest.TestCase):
    def setUp(self):
        self.loop = asyncio.new_event_loop()

    def tearDown(self):
        self.loop.close()

    def _run_eager(self, coro):
        self.loop.set_task_factory(asyncio.eager_task_factory)
        return self.loop.run_until_complete(coro)

    def test_eager_task_factory_binding_and_signature(self):
        self.assertIsInstance(asyncio.eager_task_factory, types.FunctionType)
        self.assertIsInstance(
            asyncio.create_eager_task_factory(asyncio.Task),
            types.FunctionType,
        )
        sig = inspect.signature(asyncio.eager_task_factory)
        self.assertEqual(
            list(sig.parameters.keys()),
            ["loop", "coro", "eager_start", "kwargs"],
        )
        self.assertIs(sig.parameters["eager_start"].default, True)
        csig = inspect.signature(_asyncio._eager_task_factory)
        self.assertEqual(
            list(csig.parameters.keys()),
            ["loop", "coro", "name", "context", "eager_start"],
        )
        self.assertIs(csig.parameters["eager_start"].default, True)

    def test_create_eager_task_factory_custom_subclass_forwards_kwargs(self):
        seen = []

        class CustomTask(asyncio.Task):
            def __init__(self, coro, *, extra=None, **kwargs):
                seen.append(extra)
                super().__init__(coro, **kwargs)

        factory = asyncio.create_eager_task_factory(CustomTask)
        self.assertIsNot(factory, _asyncio._eager_task_factory)
        self.loop.set_task_factory(factory)

        async def child():
            return 123

        async def main():
            t = self.loop.create_task(child(), extra="custom-kw")
            self.assertIsInstance(t, CustomTask)
            self.assertTrue(t.done())
            return await t

        self.assertEqual(self.loop.run_until_complete(main()), 123)
        self.assertEqual(seen, [None, "custom-kw"])

    def test_task_vectorcall_and_subclass_hooks(self):
        events = []

        class NewOverrideTask(asyncio.Task):
            def __new__(cls, *args, **kwargs):
                events.append("new")
                return super().__new__(cls)

            def __init__(self, coro, *, tag=None, **kwargs):
                events.append(("init", tag))
                super().__init__(coro, **kwargs)

        async def leaf():
            return 7

        async def main():
            # Exact Task via vectorcall with keywords and non-interned kwargs.
            c1 = leaf()
            t1 = asyncio.Task(c1, loop=self.loop, eager_start=True)
            self.assertTrue(t1.done())
            self.assertEqual(await t1, 7)

            kw_name = "".join(["na", "me"])
            kw_eager = "".join(["eager_", "start"])
            c2 = leaf()
            t2 = asyncio.Task(
                c2,
                **{"".join(["lo", "op"]): self.loop, kw_name: "dyn", kw_eager: True},
            )
            self.assertTrue(t2.done())
            self.assertEqual(t2.get_name(), "dyn")
            self.assertEqual(await t2, 7)

            # coro passed by keyword exercises fallback parser.
            c3 = leaf()
            t3 = asyncio.Task(coro=c3, loop=self.loop, eager_start=True)
            self.assertTrue(t3.done())
            self.assertEqual(await t3, 7)

            # Subclass must bypass Task.tp_value_vectorcall and run __new__/__init__.
            c4 = leaf()
            t4 = NewOverrideTask(c4, loop=self.loop, eager_start=True, tag="sub")
            self.assertIsInstance(t4, NewOverrideTask)
            self.assertEqual(await t4, 7)

        self.loop.run_until_complete(main())
        self.assertEqual(events, ["new", ("init", "sub")])

    def test_task_and_factory_error_precedence(self):
        async def noop():
            return 1

        # Unknown kwarg must raise TypeError before evaluating eager_start.__bool__.
        c = noop()
        try:
            with self.assertRaises(TypeError):
                asyncio.Task(c, eager_start=_BadBool(), bogus=1)
        finally:
            c.close()

        c = noop()
        try:
            with self.assertRaises(TypeError):
                _asyncio._eager_task_factory(
                    self.loop, c, eager_start=_BadBool(), bogus=1
                )
        finally:
            c.close()

        # Non-string keyword key.
        c = noop()
        try:
            with self.assertRaises(TypeError):
                asyncio.Task(c, **{1: 2})  # type: ignore[arg-type]
        finally:
            c.close()

        # Duplicate positional + keyword.
        c = noop()
        try:
            with self.assertRaises(TypeError):
                asyncio.Task(c, coro=c)
        finally:
            c.close()

        c = noop()
        try:
            with self.assertRaises(TypeError):
                _asyncio._eager_task_factory(self.loop, c, loop=self.loop)
        finally:
            c.close()

        # Missing required arguments.
        with self.assertRaises(TypeError):
            asyncio.Task()
        with self.assertRaises(TypeError):
            _asyncio._eager_task_factory(self.loop)

        # Bad bool raises when all keyword names are valid.
        c = noop()
        try:
            with self.assertRaisesRegex(RuntimeError, "bad bool evaluated"):
                asyncio.Task(c, loop=self.loop, eager_start=_BadBool())
        finally:
            c.close()

    def test_eager_factory_keyword_and_non_interned_args(self):
        ctx = contextvars.Context()
        var = contextvars.ContextVar("v", default=0)
        ctx.run(var.set, 99)

        async def read_var():
            return var.get()

        async def main():
            t1 = _asyncio._eager_task_factory(
                loop=self.loop, coro=read_var(), name="kw-call", context=ctx
            )
            self.assertTrue(t1.done())
            self.assertEqual(t1.get_name(), "kw-call")
            self.assertEqual(await t1, 99)

            t2 = _asyncio._eager_task_factory(
                self.loop,
                read_var(),
                **{
                    "".join(["na", "me"]): "non-interned",
                    "".join(["eager_", "start"]): False,
                },
            )
            self.assertFalse(t2.done())
            self.assertEqual(t2.get_name(), "non-interned")
            self.assertEqual(await t2, 0)

        self.loop.run_until_complete(main())

    def test_value_native_send_and_future_iter_return_types(self):
        values = [
            None,
            True,
            False,
            0,
            1,
            -1,
            42,
            10**9,
            -(1 << 49),
            (1 << 50) - 1,
            1 << 100,
            -(1 << 100),
            0.0,
            -0.0,
            3.141592653589793,
            float("inf"),
            float("nan"),
            "hello",
            (1, 2, 3),
        ]

        async def ret(v):
            return v

        async def ret_after_yield(v):
            await asyncio.sleep(0)
            return v

        async def main():
            for v in values:
                t_eager = self.loop.create_task(ret(v))
                self.assertTrue(t_eager.done())
                got = await t_eager
                if isinstance(v, float) and math.isnan(v):
                    self.assertTrue(math.isnan(got))
                else:
                    self.assertEqual(got, v)
                    self.assertIs(type(got), type(v))

                t_sched = self.loop.create_task(ret_after_yield(v))
                self.assertFalse(t_sched.done())
                got2 = await t_sched
                if isinstance(v, float) and math.isnan(v):
                    self.assertTrue(math.isnan(got2))
                else:
                    self.assertEqual(got2, v)
                    self.assertIs(type(got2), type(v))

        self._run_eager(main())

    def test_throw_stopiteration_with_inline_value_and_bad_yield(self):
        async def catch_cancel_return_int():
            try:
                await asyncio.sleep(10)
            except asyncio.CancelledError:
                return 123456789

        @types.coroutine
        def yield_bare_none():
            yield None

        @types.coroutine
        def yield_inline_int():
            yield 42

        async def run_bare_none():
            await yield_bare_none()

        async def run_inline_int():
            await yield_inline_int()

        async def main():
            t = self.loop.create_task(catch_cancel_return_int())
            self.assertFalse(t.done())
            t.cancel()
            res = await t
            self.assertEqual(res, 123456789)

            t_bare = self.loop.create_task(run_bare_none())
            self.assertIsNone(await t_bare)

            t_bad = self.loop.create_task(run_inline_int())
            with self.assertRaisesRegex(RuntimeError, "Task got bad yield: 42"):
                await t_bad

        self._run_eager(main())

    def test_eager_task_tree_sum(self):
        async def tree(depth):
            if depth == 0:
                return 1
            t1 = self.loop.create_task(tree(depth - 1))
            t2 = self.loop.create_task(tree(depth - 1))
            return (await t1) + (await t2)

        self.assertEqual(self._run_eager(tree(10)), 1024)

    def test_eager_task_recursion_limit(self):
        async def rec(n):
            if n <= 0:
                return 0
            return await self.loop.create_task(rec(n - 1))

        with self.assertRaises(RecursionError):
            self._run_eager(rec(2000))

    def test_eager_task_propagates_system_exit(self):
        async def die():
            raise SystemExit(17)

        self.loop.set_exception_handler(lambda loop, ctx: None)

        async def main():
            self.loop.create_task(die())

        with self.assertRaises(SystemExit) as cm:
            self._run_eager(main())
        self.assertEqual(cm.exception.code, 17)

    def test_loop_debug_fast_path_and_overrides(self):
        # 1. Standard BaseEventLoop: debug False vs True.
        self.loop.set_debug(False)
        f1 = self.loop.create_future()
        self.assertIsNone(f1._source_traceback)

        self.loop.set_debug(True)
        f2 = self.loop.create_future()
        self.assertIsNotNone(f2._source_traceback)

        self.loop.set_debug(False)
        f3 = self.loop.create_future()
        self.assertIsNone(f3._source_traceback)

        # 2. Materialized __dict__ via vars(loop) still respects set_debug.
        d = vars(self.loop)
        d["custom_probe"] = 1
        self.loop.set_debug(True)
        f4 = self.loop.create_future()
        self.assertIsNotNone(f4._source_traceback)
        self.loop.set_debug(False)
        f5 = self.loop.create_future()
        self.assertIsNone(f5._source_traceback)

        # 3. Instance monkey-patch on get_debug MUST take precedence over _debug.
        calls = []
        self.loop.get_debug = lambda: (calls.append(1) or True)
        f6 = self.loop.create_future()
        self.assertEqual(calls, [1])
        self.assertIsNotNone(f6._source_traceback)
        del self.loop.get_debug

        # 4. Instance monkey-patch on is_running MUST disable eager start.
        async def leaf():
            return 55

        async def check_instance_is_running_override():
            self.loop.is_running = lambda: False
            try:
                t = self.loop.create_task(leaf())
                self.assertFalse(t.done())
                return await t
            finally:
                del self.loop.is_running

        self.assertEqual(self._run_eager(check_instance_is_running_override()), 55)

    def test_loop_subclass_overrides_bypass_fast_path(self):
        base_cls = type(self.loop)

        class CustomDebugLoop(base_cls):
            def __init__(self):
                self.debug_calls = 0
                super().__init__()

            def get_debug(self):
                self.debug_calls += 1
                return True

        loop1 = CustomDebugLoop()
        try:
            before = loop1.debug_calls
            fut = loop1.create_future()
            self.assertEqual(loop1.debug_calls, before + 1)
            self.assertIsNotNone(fut._source_traceback)
        finally:
            loop1.close()

        class CustomRunningLoop(base_cls):
            def __init__(self):
                self.running_calls = 0
                super().__init__()

            def is_running(self):
                self.running_calls += 1
                return False

        loop2 = CustomRunningLoop()
        try:
            loop2.set_task_factory(asyncio.eager_task_factory)

            async def leaf():
                return 3

            async def main():
                # Call real BaseEventLoop.is_running via super inside run_until_complete,
                # while Task.__init__ calls our overridden is_running() -> False.
                t = loop2.create_task(leaf())
                self.assertFalse(t.done())
                return await t

            # Run a task directly via loop2.create_task without running loop2.
            c = leaf()
            t = loop2.create_task(c)
            self.assertGreaterEqual(loop2.running_calls, 1)
            self.assertFalse(t.done())
            t._log_destroy_pending = False
            t.cancel()
            c.close()
        finally:
            loop2.close()

        class PropertyDebugLoop(base_cls):
            def __init__(self):
                self.prop_reads = 0
                super().__init__()

            @property
            def _debug(self):
                self.prop_reads += 1
                return True

            @_debug.setter
            def _debug(self, value):
                self.__dict__["_real_debug"] = value

        loop3 = PropertyDebugLoop()
        try:
            before = loop3.prop_reads
            fut = loop3.create_future()
            self.assertGreater(loop3.prop_reads, before)
            self.assertIsNotNone(fut._source_traceback)
        finally:
            loop3.close()

    def test_loop_deleted_debug_attr_raises_attribute_error(self):
        loop = asyncio.new_event_loop()
        try:
            del loop._debug
            with self.assertRaises(AttributeError):
                loop.create_future()
        finally:
            loop._debug = False
            loop.close()

    def test_getargs_unpack_keywords_general(self):
        # Exercise _PyArg_UnpackKeywordsValue on builtins with multiple optional kwargs.
        self.assertEqual("a b c".split(maxsplit=1), ["a", "b c"])
        self.assertEqual("a b c".split(**{"".join(["max", "split"]): 1}), ["a", "b c"])
        self.assertEqual(
            "a-b-c".split(**{"".join(["s", "ep"]): "-", "".join(["max", "split"]): 1}),
            ["a", "b-c"],
        )
        with self.assertRaises(TypeError):
            "a-b".split("-", sep="-")
        with self.assertRaises(TypeError):
            "a-b".split(**{1: "-"})  # type: ignore[arg-type]
        with self.assertRaises(TypeError):
            "a-b".split(unknown_kw=1)


if __name__ == "__main__":
    unittest.main()
