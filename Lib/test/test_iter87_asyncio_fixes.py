import asyncio
import contextvars
import inspect
import subprocess
import sys
import types
import unittest


class TestIter87AsyncioFixes(unittest.TestCase):

    # --- Bug 1: DICT_KEYS_GENERAL loop.__dict__ ---

    def test_loop_dict_general_no_crash(self):
        loop = asyncio.new_event_loop()
        try:
            loop.set_debug(False)
            # Warm up std_loop fast path first.
            f0 = asyncio.Future(loop=loop)
            self.assertIsNone(f0._source_traceback)

            # Force loop.__dict__ to DICT_KEYS_GENERAL.
            loop.__dict__[1] = 2
            f1 = asyncio.Future(loop=loop)
            self.assertIsNone(f1._source_traceback)

            loop.set_debug(True)
            f2 = asyncio.Future(loop=loop)
            self.assertIsNotNone(f2._source_traceback)

            # Exercise loop_is_running fast path as well.
            async def inner():
                return 123

            loop.set_task_factory(asyncio.eager_task_factory)
            self.assertEqual(loop.run_until_complete(inner()), 123)
        finally:
            loop.close()

    def test_loop_dict_general_mutating_eq_key(self):
        loop = asyncio.new_event_loop()
        orig_dict = dict(loop.__dict__)
        try:
            loop.set_debug(False)
            asyncio.Future(loop=loop)

            mutated = []

            class MutatingKey:
                def __hash__(self):
                    return hash("_debug")

                def __eq__(self, other):
                    if other == "_debug" and not mutated:
                        mutated.append(True)
                        # Replace loop.__dict__ during lookup.
                        new_dict = dict(orig_dict)
                        new_dict["_debug"] = True
                        loop.__dict__ = new_dict
                    return False

            loop.__dict__[MutatingKey()] = "sentinel"
            f = asyncio.Future(loop=loop)
            self.assertIsNotNone(f)
            self.assertEqual(mutated, [True])
        finally:
            loop.__dict__ = orig_dict
            loop.close()

    def test_loop_dict_general_raising_eq_key_propagates(self):
        loop = asyncio.new_event_loop()
        orig_dict = dict(loop.__dict__)
        try:
            loop.set_debug(False)
            asyncio.Future(loop=loop)

            class ExplodingKey:
                def __hash__(self):
                    return hash("get_debug")

                def __eq__(self, other):
                    if other == "get_debug":
                        raise RuntimeError("boom from __eq__")
                    return False

            loop.__dict__[ExplodingKey()] = "boom"
            with self.assertRaisesRegex(RuntimeError, "boom from __eq__"):
                asyncio.Future(loop=loop)
        finally:
            loop.__dict__ = orig_dict
            loop.close()

    def test_loop_dict_unicode_shadowed_method(self):
        loop = asyncio.new_event_loop()
        try:
            loop.set_debug(False)
            asyncio.Future(loop=loop)

            # Materialize unicode-only __dict__ and shadow get_debug.
            called = []
            loop.__dict__["get_debug"] = lambda: (called.append(True) or True)
            f = asyncio.Future(loop=loop)
            self.assertEqual(called, [True])
            self.assertIsNotNone(f._source_traceback)
        finally:
            loop.__dict__.pop("get_debug", None)
            loop.close()

    # --- Bug 2: asyncio.eager_task_factory descriptor (__get__) binding ---

    def test_eager_task_factory_class_attribute_descriptor_binding(self):
        class EagerLoop(asyncio.SelectorEventLoop):
            create_task = asyncio.eager_task_factory

        async def main():
            return 42

        loop = EagerLoop()
        coro = main()
        try:
            self.assertIs(EagerLoop.create_task, asyncio.eager_task_factory)
            bound = loop.create_task
            self.assertIsInstance(bound, types.MethodType)
            self.assertIs(bound.__self__, loop)
            self.assertIs(bound.__func__, asyncio.eager_task_factory)
            self.assertEqual(loop.run_until_complete(coro), 42)
        finally:
            coro.close()
            loop.close()

    def test_eager_task_factory_bound_and_unbound_calls(self):
        class EagerLoop(asyncio.SelectorEventLoop):
            create_task = asyncio.eager_task_factory

        async def value(x):
            return x + 1

        loop = EagerLoop()
        try:
            # Direct method call (LOAD_ATTR method fast path).
            async def runner():
                t1 = loop.create_task(value(10), name="direct")
                self.assertTrue(t1.done())
                self.assertEqual(t1.get_name(), "direct")

                # Explicit bound method object call with eager_start=False and context.
                ctx = contextvars.copy_context()
                bound = loop.create_task
                t2 = bound(value(20), name="bound", context=ctx, eager_start=False)
                self.assertFalse(t2.done())
                self.assertEqual(t2.get_name(), "bound")

                # Unbound call via class attribute.
                t3 = EagerLoop.create_task(loop, value(30))
                self.assertTrue(t3.done())

                # Keyword call for loop and coro.
                t4 = asyncio.eager_task_factory(loop=loop, coro=value(40))
                self.assertTrue(t4.done())

                return await t1, await t2, await t3, await t4

            self.assertEqual(loop.run_until_complete(runner()), (11, 21, 31, 41))
        finally:
            loop.close()

    def test_eager_task_factory_descriptor_none_and_signature(self):
        self.assertIs(
            asyncio.eager_task_factory.__get__(None, type(None)),
            asyncio.eager_task_factory,
        )
        self.assertIsInstance(asyncio.eager_task_factory, types.FunctionType)
        self.assertIsInstance(
            asyncio.create_eager_task_factory(asyncio.Task),
            types.FunctionType,
        )
        self.assertTrue(callable(asyncio.eager_task_factory))
        self.assertTrue(inspect.isfunction(asyncio.eager_task_factory))
        self.assertTrue(inspect.isroutine(asyncio.eager_task_factory))

        sig = inspect.signature(asyncio.eager_task_factory)
        self.assertEqual(
            list(sig.parameters.keys()),
            ["loop", "coro", "eager_start", "kwargs"],
        )
        self.assertIs(sig.parameters["eager_start"].default, True)

        class EagerLoop(asyncio.SelectorEventLoop):
            create_task = asyncio.eager_task_factory

        loop = EagerLoop()
        try:
            bsig = inspect.signature(loop.create_task)
            self.assertEqual(
                list(bsig.parameters.keys()),
                ["coro", "eager_start", "kwargs"],
            )
        finally:
            loop.close()

        with self.assertRaises(TypeError):
            type(asyncio.eager_task_factory)()

    # --- Bug 3: BaseEventLoop.get_debug.__code__ / is_running.__code__ swaps ---

    def _run_subprocess(self, code):
        proc = subprocess.run(
            [sys.executable, "-c", code],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(
            proc.returncode, 0,
            f"subprocess failed (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        return proc.stdout.strip()

    def test_base_event_loop_get_debug_code_swap(self):
        out = self._run_subprocess("""
import asyncio

loop = asyncio.new_event_loop()
loop.set_debug(False)
f0 = asyncio.Future(loop=loop)
assert f0._source_traceback is None

def always_debug(self):
    return True

asyncio.BaseEventLoop.get_debug.__code__ = always_debug.__code__
f1 = asyncio.Future(loop=loop)
assert loop.get_debug() is True
assert f1._source_traceback is not None
loop.close()
print("OK")
""")
        self.assertEqual(out, "OK")

    def test_base_event_loop_get_debug_code_swap_in_run(self):
        out = self._run_subprocess("""
import asyncio

orig_gd = asyncio.BaseEventLoop.get_debug.__code__

def always_true(self):
    return True

async def main():
    loop = asyncio.get_running_loop()
    f1 = loop.create_future()
    asyncio.BaseEventLoop.get_debug.__code__ = always_true.__code__
    try:
        f2 = loop.create_future()
        return (f1._source_traceback is not None, f2._source_traceback is not None)
    finally:
        asyncio.BaseEventLoop.get_debug.__code__ = orig_gd

res = asyncio.run(main())
assert res == (False, True), f"unexpected {res}"
print("OK")
""")
        self.assertEqual(out, "OK")

    def test_base_event_loop_is_running_code_swap(self):
        out = self._run_subprocess("""
import asyncio

async def noop():
    return 7

async def main():
    loop = asyncio.get_running_loop()
    loop.set_task_factory(asyncio.eager_task_factory)
    # Warm up std_loop_cache with running loop.
    t1 = loop.create_task(noop())
    assert t1.done()

    calls = []
    def fake_is_running(self):
        calls.append(1)
        return False

    orig = asyncio.BaseEventLoop.is_running.__code__
    # Swap __code__ (must have no freevars, so mutate an attribute on self).
    def mark_and_not_running(self):
        self._mut_is_running_hit = True
        return False

    asyncio.BaseEventLoop.is_running.__code__ = mark_and_not_running.__code__
    try:
        t2 = loop.create_task(noop())
        # When is_running() returns False, eager start is skipped and task is scheduled.
        assert getattr(loop, "_mut_is_running_hit", False) is True
        assert not t2.done()
    finally:
        asyncio.BaseEventLoop.is_running.__code__ = orig
    assert await t2 == 7

asyncio.run(main())
print("OK")
""")
        self.assertEqual(out, "OK")

    # --- Bug 4: sys.setprofile / sys.settrace / sys.monitoring visibility ---

    def test_setprofile_sees_get_debug_and_is_running(self):
        loop = asyncio.new_event_loop()
        try:
            loop.set_debug(False)
            # Warm up std_loop_cache before enabling profiler.
            asyncio.Future(loop=loop)

            seen = []

            def prof(frame, event, arg):
                if event == "call":
                    seen.append(frame.f_code.co_name)

            sys.setprofile(prof)
            try:
                asyncio.Future(loop=loop)
            finally:
                sys.setprofile(None)
            self.assertIn("get_debug", seen)

            async def noop():
                return 1

            async def driver():
                rloop = asyncio.get_running_loop()
                rloop.set_task_factory(asyncio.eager_task_factory)
                # Warm up before profiling.
                await rloop.create_task(noop())
                seen2 = []

                def prof2(frame, event, arg):
                    if event == "call":
                        seen2.append(frame.f_code.co_name)

                sys.setprofile(prof2)
                try:
                    t = rloop.create_task(noop())
                finally:
                    sys.setprofile(None)
                await t
                return seen2

            seen2 = loop.run_until_complete(driver())
            self.assertIn("get_debug", seen2)
            self.assertIn("is_running", seen2)
        finally:
            loop.close()

    def test_settrace_sees_get_debug_and_is_running(self):
        loop = asyncio.new_event_loop()
        try:
            loop.set_debug(False)
            asyncio.Future(loop=loop)

            seen = []

            def tracer(frame, event, arg):
                if event == "call":
                    seen.append(frame.f_code.co_name)
                return tracer

            sys.settrace(tracer)
            try:
                asyncio.Future(loop=loop)
            finally:
                sys.settrace(None)
            self.assertIn("get_debug", seen)
        finally:
            loop.close()

    def test_sys_monitoring_global_and_local_events(self):
        tool_id = 3
        events = sys.monitoring.events
        loop = asyncio.new_event_loop()
        try:
            loop.set_debug(False)
            # Warm up fast path before registering monitoring.
            asyncio.Future(loop=loop)

            sys.monitoring.use_tool_id(tool_id, "test_iter87_asyncio")
            try:
                # 1. Global PY_START + PY_RETURN
                seen_global = []

                def on_start(code, offset):
                    seen_global.append(("start", code.co_name))

                def on_return(code, offset, retval):
                    seen_global.append(("return", code.co_name))

                sys.monitoring.register_callback(tool_id, events.PY_START, on_start)
                sys.monitoring.register_callback(tool_id, events.PY_RETURN, on_return)
                sys.monitoring.set_events(tool_id, events.PY_START | events.PY_RETURN)
                try:
                    asyncio.Future(loop=loop)
                finally:
                    sys.monitoring.set_events(tool_id, events.NO_EVENTS)
                    sys.monitoring.register_callback(tool_id, events.PY_START, None)
                    sys.monitoring.register_callback(tool_id, events.PY_RETURN, None)

                self.assertIn(("start", "get_debug"), seen_global)
                self.assertIn(("return", "get_debug"), seen_global)

                # 2. Local PY_START on BaseEventLoop.get_debug.__code__ only
                seen_local = []

                def on_local_start(code, offset):
                    seen_local.append(code.co_name)

                gd_code = asyncio.BaseEventLoop.get_debug.__code__
                sys.monitoring.register_callback(tool_id, events.PY_START, on_local_start)
                sys.monitoring.set_local_events(tool_id, gd_code, events.PY_START)
                try:
                    asyncio.Future(loop=loop)
                finally:
                    sys.monitoring.set_local_events(tool_id, gd_code, events.NO_EVENTS)
                    sys.monitoring.register_callback(tool_id, events.PY_START, None)

                self.assertIn("get_debug", seen_local)
            finally:
                sys.monitoring.free_tool_id(tool_id)
        finally:
            loop.close()


if __name__ == "__main__":
    unittest.main()
