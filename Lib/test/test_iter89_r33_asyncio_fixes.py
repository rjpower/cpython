"""Regression tests for Round-33 asyncio.eager_task_factory frame & traceback fidelity (Track 89B).

Covers:
1. R33-O5 (Opus Bug 05):
   - sys._getframe(1) inside an eagerly started coroutine is 'factory'.
   - loop.set_debug(True): t._source_traceback[-2:] is ['create_task', 'factory'].
   - loop.create_task(123) TypeError traceback includes 'factory'.
   - sys.setprofile emits no synthetic '_call_eager_task_factory' /
     '_eager_task_factory' c_call events.
2. R33-N4 (Neon Bug 04):
   - sys._getframe(1) / inspect.stack() inside an eagerly started coroutine
     includes ['factory', 'create_task'].
   - Exception raised inside eager_start.__bool__() includes 'factory' in its
     traceback.
"""

import asyncio
import contextvars
import inspect
import sys
import traceback
import unittest

try:
    import _asyncio
except ImportError:
    _asyncio = None


class _EvilBool:
    def __bool__(self):
        raise KeyError("bad_bool")


@unittest.skipIf(_asyncio is None, "requires _asyncio")
class Iter89R33AsyncioEagerFrameFidelityTests(unittest.TestCase):
    def test_no_frame_skipping_c_helpers_exposed(self):
        self.assertFalse(hasattr(_asyncio, "_call_eager_task_factory"))
        self.assertFalse(hasattr(_asyncio, "_eager_task_factory"))
        self.assertFalse(hasattr(_asyncio, "_register_eager_task_factory"))

    def test_getframe_and_inspect_stack_include_factory(self):
        """R33-O5 + R33-N4: sys._getframe and inspect.stack() must see 'factory'."""
        async def eager_coro():
            f1 = sys._getframe(1)
            f2 = f1.f_back
            stack_names = [fi.function for fi in inspect.stack()[:4]]
            return [f1.f_code.co_name, f2.f_code.co_name], stack_names

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)

            # Empty-kwargs fast path in create_task & factory
            frames1, stack1 = await loop.create_task(eager_coro())
            # Non-empty kwargs path
            ctx = contextvars.copy_context()
            frames2, stack2 = await loop.create_task(
                eager_coro(), name="named", context=ctx
            )
            # Top-level asyncio.create_task helper
            frames3, stack3 = await asyncio.create_task(eager_coro())
            return (frames1, stack1), (frames2, stack2), (frames3, stack3)

        (f1, s1), (f2, s2), (f3, s3) = asyncio.run(main())
        self.assertEqual(f1, ["factory", "create_task"])
        self.assertEqual(s1, ["eager_coro", "factory", "create_task", "main"])
        self.assertEqual(f2, ["factory", "create_task"])
        self.assertEqual(s2, ["eager_coro", "factory", "create_task", "main"])
        self.assertEqual(f3, ["factory", "create_task"])
        self.assertEqual(
            s3, ["eager_coro", "factory", "create_task", "create_task"]
        )

    def test_debug_source_traceback_includes_factory(self):
        """R33-O5: loop.set_debug(True) t._source_traceback[-2:] == ['create_task', 'factory']."""
        async def child():
            return 1

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            loop.set_debug(True)
            try:
                t1 = loop.create_task(child())
                tb1 = [f.name for f in t1._source_traceback[-2:]]
                await t1

                t2 = loop.create_task(child(), name="dbg")
                tb2 = [f.name for f in t2._source_traceback[-2:]]
                await t2

                t3 = loop.create_task(child(), eager_start=False)
                tb3 = [f.name for f in t3._source_traceback[-2:]]
                await t3
                return tb1, tb2, tb3
            finally:
                loop.set_debug(False)

        tb1, tb2, tb3 = asyncio.run(main())
        self.assertEqual(tb1, ["create_task", "factory"])
        self.assertEqual(tb2, ["create_task", "factory"])
        self.assertEqual(tb3, ["create_task", "factory"])

    def test_invalid_coro_typeerror_traceback_includes_factory(self):
        """R33-O5: loop.create_task(123) TypeError traceback must include 'factory'."""
        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            tb_empty = None
            tb_kw = None
            try:
                loop.create_task(123)
            except TypeError as e:
                tb_empty = [f.name for f in traceback.extract_tb(e.__traceback__)]
            try:
                loop.create_task(123, name="bad")
            except TypeError as e:
                tb_kw = [f.name for f in traceback.extract_tb(e.__traceback__)]
            return tb_empty, tb_kw

        tb_empty, tb_kw = asyncio.run(main())
        self.assertEqual(tb_empty, ["main", "create_task", "factory"])
        self.assertEqual(tb_kw, ["main", "create_task", "factory"])

    def test_eager_start_bool_error_traceback_includes_factory(self):
        """R33-N4: eager_start.__bool__() error traceback must include 'factory'."""
        async def noop():
            return 1

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            results = []
            for kwargs in (
                {"eager_start": _EvilBool()},
                {"eager_start": _EvilBool(), "name": "evil"},
            ):
                c = noop()
                try:
                    loop.create_task(c, **kwargs)
                except KeyError as e:
                    results.append(
                        [fs.name for fs in traceback.extract_tb(e.__traceback__)]
                    )
                finally:
                    c.close()
            return results

        tb1, tb2 = asyncio.run(main())
        self.assertEqual(tb1, ["main", "create_task", "factory", "__bool__"])
        self.assertEqual(tb2, ["main", "create_task", "factory", "__bool__"])

    def test_setprofile_no_spurious_eager_c_calls(self):
        """R33-O5: sys.setprofile must see Python 'factory' and no synthetic eager c_calls."""
        async def child():
            return 42

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            py_calls = []
            c_calls = []

            def prof(frame, event, arg):
                if event == "call":
                    py_calls.append(frame.f_code.co_name)
                elif event == "c_call":
                    c_calls.append(arg.__name__)

            c = child()
            sys.setprofile(prof)
            try:
                t = loop.create_task(c)
            finally:
                sys.setprofile(None)
            res = await t
            return res, py_calls, c_calls

        res, py_calls, c_calls = asyncio.run(main())
        self.assertEqual(res, 42)
        self.assertIn("create_task", py_calls)
        self.assertIn("factory", py_calls)
        self.assertEqual([n for n in c_calls if "eager" in n], [])


if __name__ == "__main__":
    unittest.main()
