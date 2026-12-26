"""Regression tests for Round-32 stdlib C-extension soundness fixes (Track 88B).

Covers:
1. R32-O3: _pickle PyMemoTable_Clear synchronous finalizer draining & re-entrant
   table mutation/resize/replacement safety (no corrupt pickles, no stale
   mt_allocated / heap OOB, no ref leaks).
2. R32-O4: asyncio.eager_task_factory restored as a real types.FunctionType
   matching upstream copy/deepcopy/weakref/WeakSet/inspect.signature/descriptor/
   setprofile/settrace/monitoring semantics with guarded C fast dispatch.
3. R32-O5: Unforgeable one-shot BaseEventLoop registration in _asyncio so
   pre-use monkeypatches (even from a class named BaseEventLoop) are never
   cached or bypassed.
"""

import asyncio
import copy
import gc
import inspect
import io
import pickle
import subprocess
import sys
import types
import unittest
import weakref

try:
    import _asyncio
except ImportError:
    _asyncio = None

try:
    import _pickle
except ImportError:
    _pickle = None


def _run_subprocess(code):
    return subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        check=False,
    )


@unittest.skipIf(_pickle is None, "requires _pickle")
class PickleMemoClearReentrancyTests(unittest.TestCase):
    def test_clear_memo_reentrant_dump_no_corrupt_pickle(self):
        """R32-O3: __del__ dumping 400 lists during clear_memo() must not corrupt."""
        keep = [[] for _ in range(400)]
        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)
        events = []

        class D:
            def __reduce__(self):
                return (int, ())

            def __del__(self):
                events.append("del_enter")
                p.dump(keep)
                events.append("del_exit")

        p.dump(D())
        events.append("before_clear")
        p.clear_memo()
        events.append("after_clear")

        self.assertEqual(
            events, ["before_clear", "del_enter", "del_exit", "after_clear"]
        )
        self.assertEqual(p.memo.copy(), {})

        buf.seek(0)
        buf.truncate()
        p.dump(keep)
        self.assertEqual(pickle.loads(buf.getvalue()), keep)

    def test_clear_memo_reentrant_resize_copy_no_oob(self):
        """R32-O3 Test B: copying memo after re-entrant resize must not OOB."""
        keep = [[] for _ in range(400)]
        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)

        class D:
            def __reduce__(self):
                return (int, ())

            def __del__(self):
                p.dump(keep)

        p.dump(D())
        p.clear_memo()

        q = _pickle.Pickler(io.BytesIO(), 4)
        q.memo = p.memo
        q.dump([[] for _ in range(400)])
        self.assertEqual(len(q.memo.copy()), 401)

    def test_memo_proxy_clear_reentrant_dump(self):
        """Pickler.memo.clear() must share the same draining & re-clear semantics."""
        keep = [[] for _ in range(400)]
        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)
        ran = []

        class D:
            def __reduce__(self):
                return (int, ())

            def __del__(self):
                ran.append(True)
                p.dump(keep)

        p.dump(D())
        p.memo.clear()
        self.assertEqual(ran, [True])
        self.assertEqual(p.memo.copy(), {})

        buf.seek(0)
        buf.truncate()
        p.dump(keep)
        self.assertEqual(pickle.loads(buf.getvalue()), keep)

    def test_clear_memo_reentrant_memo_replacement_no_uaf(self):
        """Replacing p.memo inside __del__ during clear_memo() must not UAF."""
        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)
        extra = [1, 2, 3]
        ran = []

        class D:
            def __reduce__(self):
                return (int, ())

            def __del__(self):
                ran.append(True)
                p.memo = {id(extra): (0, extra)}

        p.dump(D())
        p.clear_memo()
        self.assertEqual(ran, [True])
        self.assertEqual(p.memo.copy(), {})

    def test_clear_memo_reentrant_inline_keys_and_recursive_clear(self):
        """Inline int/float keys and recursive clear_memo() inside __del__."""
        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)
        ran = []

        class D:
            def __reduce__(self):
                return (int, ())

            def __del__(self):
                ran.append(True)
                p.memo = {1: (0, 42), 2: (1, 3.5)}
                p.clear_memo()
                p.memo = {3: (2, 99)}

        p.dump(D())
        p.clear_memo()
        self.assertEqual(ran, [True])
        self.assertEqual(p.memo.copy(), {})
        # Dumping normal objects afterward must still work cleanly.
        obj = {"a": [1, 2, 3]}
        buf.seek(0)
        buf.truncate()
        p.dump(obj)
        self.assertEqual(pickle.loads(buf.getvalue()), obj)

    def test_clear_memo_weakref_callback_synchronous(self):
        """Weakref callback on a memo key runs synchronously inside clear_memo()."""
        keep = [[] for _ in range(200)]
        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)
        events = []

        class W:
            def __reduce__(self):
                return (int, ())

        w = W()
        ref = weakref.ref(w, lambda _r: (events.append("wr"), p.dump(keep)))
        p.dump(w)
        del w
        events.append("before")
        p.clear_memo()
        events.append("after")

        self.assertIsNone(ref())
        self.assertEqual(events, ["before", "wr", "after"])
        self.assertEqual(p.memo.copy(), {})

        buf.seek(0)
        buf.truncate()
        p.dump(keep)
        self.assertEqual(pickle.loads(buf.getvalue()), keep)

    def test_clear_memo_no_refcount_leak_on_reentrant_dump(self):
        """Re-inserted entries cleared after drain must release all references."""
        keep = [[] for _ in range(100)]
        gc.collect()
        rc_before = sys.getrefcount(keep)

        buf = io.BytesIO()
        p = _pickle.Pickler(buf, 4)

        class D:
            def __reduce__(self):
                return (int, ())

            def __del__(self):
                p.dump(keep)

        p.dump(D())
        p.clear_memo()
        gc.collect()
        self.assertEqual(sys.getrefcount(keep), rc_before)


@unittest.skipIf(_asyncio is None, "requires _asyncio")
class AsyncioEagerTaskFactoryCompatTests(unittest.TestCase):
    def test_function_type_copy_deepcopy_weakref_signature(self):
        """R32-O4: eager_task_factory must be a real FunctionType matching upstream."""
        f = asyncio.eager_task_factory
        self.assertIsInstance(f, types.FunctionType)
        self.assertTrue(inspect.isfunction(f))
        self.assertTrue(inspect.isroutine(f))
        self.assertIs(copy.copy(f), f)
        self.assertIs(copy.deepcopy({"tf": f})["tf"], f)
        self.assertIs(weakref.ref(f)(), f)
        self.assertIn(f, weakref.WeakSet([f]))

        sig = inspect.signature(f)
        self.assertEqual(
            list(sig.parameters.keys()),
            ["loop", "coro", "eager_start", "kwargs"],
        )
        self.assertIs(sig.parameters["eager_start"].default, True)
        self.assertEqual(
            sig.parameters["kwargs"].kind, inspect.Parameter.VAR_KEYWORD
        )

        # create_eager_task_factory(Task) also returns a real Python function.
        f2 = asyncio.create_eager_task_factory(asyncio.Task)
        self.assertIsInstance(f2, types.FunctionType)
        self.assertIs(copy.copy(f2), f2)
        self.assertIs(weakref.ref(f2)(), f2)
        self.assertEqual(
            list(inspect.signature(f2).parameters.keys()),
            ["loop", "coro", "eager_start", "kwargs"],
        )

    def test_descriptor_binding_and_custom_attr(self):
        """R31-O4 + arbitrary function attributes on eager_task_factory."""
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
            self.assertEqual(
                list(inspect.signature(bound).parameters.keys()),
                ["coro", "eager_start", "kwargs"],
            )
            self.assertEqual(loop.run_until_complete(coro), 42)
        finally:
            coro.close()
            loop.close()

        f = asyncio.eager_task_factory
        f._test_iter88_marker = 123
        try:
            self.assertEqual(f._test_iter88_marker, 123)
        finally:
            del f._test_iter88_marker

    def test_setprofile_sees_factory_direct_and_via_create_task(self):
        """sys.setprofile must observe 'factory' both directly and via create_task."""
        direct_calls = []
        create_task_calls = []

        def make_prof(bucket):
            def prof(frame, event, arg):
                if event == "call":
                    bucket.append(frame.f_code.co_name)
            return prof

        async def child():
            return 7

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)

            sys.setprofile(make_prof(direct_calls))
            try:
                t1 = asyncio.eager_task_factory(loop, child())
            finally:
                sys.setprofile(None)

            sys.setprofile(make_prof(create_task_calls))
            try:
                t2 = loop.create_task(child())
            finally:
                sys.setprofile(None)

            return await t1, await t2

        self.assertEqual(asyncio.run(main()), (7, 7))
        self.assertIn("factory", direct_calls)
        self.assertIn("factory", create_task_calls)

    def test_monitoring_sees_factory_via_create_task(self):
        """Global and per-code sys.monitoring must observe eager_task_factory."""
        tool_id = 5
        if sys.monitoring.get_tool(tool_id) is not None:
            self.skipTest(f"monitoring tool {tool_id} already in use")

        seen = []

        def on_start(code, offset):
            if code is asyncio.eager_task_factory.__code__:
                seen.append(code.co_name)

        async def child():
            return 9

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            t = loop.create_task(child())
            return await t

        sys.monitoring.use_tool_id(tool_id, "test_iter88_eager")
        try:
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, on_start
            )
            sys.monitoring.set_local_events(
                tool_id,
                asyncio.eager_task_factory.__code__,
                sys.monitoring.events.PY_START,
            )
            self.assertEqual(asyncio.run(main()), 9)
        finally:
            sys.monitoring.set_local_events(
                tool_id, asyncio.eager_task_factory.__code__, 0
            )
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, None
            )
            sys.monitoring.free_tool_id(tool_id)

        self.assertGreaterEqual(len(seen), 1)
        self.assertTrue(all(name == "factory" for name in seen), seen)

    def test_runtime_mutations_invalidate_fast_path(self):
        """Mutating __kwdefaults__, __closure__, or __code__ must take effect."""
        code = """
import asyncio

async def child():
    return 11

# 1. Mutate __kwdefaults__ in place: eager_start default becomes False.
async def check_kwdefaults():
    loop = asyncio.get_running_loop()
    loop.set_task_factory(asyncio.eager_task_factory)
    t_eager = loop.create_task(child())
    assert t_eager.done(), "expected eager before mutation"
    await t_eager

    asyncio.eager_task_factory.__kwdefaults__["eager_start"] = False
    try:
        t_lazy = loop.create_task(child())
        assert not t_lazy.done(), "expected non-eager after __kwdefaults__ mutation"
        assert await t_lazy == 11
    finally:
        asyncio.eager_task_factory.__kwdefaults__["eager_start"] = True

asyncio.run(check_kwdefaults())

# 2. Mutate __closure__[0].cell_contents in place.
called = []
orig_cell = asyncio.eager_task_factory.__closure__[0].cell_contents
def custom_c(loop, coro, *, eager_start=True, **kwargs):
    called.append(eager_start)
    return orig_cell(loop, coro, eager_start=eager_start, **kwargs)

async def check_closure():
    loop = asyncio.get_running_loop()
    loop.set_task_factory(asyncio.eager_task_factory)
    asyncio.eager_task_factory.__closure__[0].cell_contents = custom_c
    try:
        t = loop.create_task(child())
        assert await t == 11
    finally:
        asyncio.eager_task_factory.__closure__[0].cell_contents = orig_cell

asyncio.run(check_closure())
assert called == [True], called

# 3. Mutate __code__ in place.
orig_code = asyncio.eager_task_factory.__code__
def _make_alt():
    _c_factory = None
    def alt_factory(loop, coro, *, eager_start=True, **kwargs):
        loop._iter88_code_called = getattr(loop, "_iter88_code_called", 0) + 1
        return _c_factory(loop, coro, eager_start=False, **kwargs)
    return alt_factory
alt_factory = _make_alt()

async def check_code():
    loop = asyncio.get_running_loop()
    loop.set_task_factory(asyncio.eager_task_factory)
    asyncio.eager_task_factory.__code__ = alt_factory.__code__
    try:
        t = loop.create_task(child())
        assert not t.done(), "expected non-eager from swapped __code__"
        assert await t == 11
        return getattr(loop, "_iter88_code_called", 0)
    finally:
        asyncio.eager_task_factory.__code__ = orig_code

n_called = asyncio.run(check_code())
assert n_called >= 1, n_called
print("OK")
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")


@unittest.skipIf(_asyncio is None, "requires _asyncio")
class BaseEventLoopRegistrationTests(unittest.TestCase):
    def test_prepatch_get_debug_same_qualname_not_bypassed(self):
        """R32-O5: pre-use BaseEventLoop.get_debug patch must not be bypassed."""
        code = """
import asyncio
from asyncio import base_events

class BaseEventLoop:
    def get_debug(self):
        return True

base_events.BaseEventLoop.get_debug = BaseEventLoop.get_debug

loop = asyncio.new_event_loop()
try:
    fut = loop.create_future()
    assert loop.get_debug() is True
    assert fut._source_traceback is not None
    print("OK")
finally:
    loop.close()
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")

    def test_prepatch_is_running_same_qualname_not_bypassed(self):
        """R32-O5: pre-use BaseEventLoop.is_running patch must not be bypassed."""
        code = """
import asyncio
from asyncio import base_events

calls = []
class BaseEventLoop:
    def is_running(self):
        calls.append(True)
        return False

base_events.BaseEventLoop.is_running = BaseEventLoop.is_running

loop = asyncio.new_event_loop()
try:
    async def noop():
        return 1
    coro = noop()
    t = asyncio.Task(coro, loop=loop, eager_start=True)
    assert len(calls) >= 1, f"patched is_running was bypassed: {calls}"
    t.cancel()
    try:
        loop.run_until_complete(t)
    except asyncio.CancelledError:
        pass
    print("OK")
finally:
    loop.close()
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")

    def test_spoofed_register_base_event_loop_ignored(self):
        """User calls to _asyncio._register_base_event_loop must be ignored."""
        code = """
import _asyncio
import asyncio
from asyncio import base_events

class BaseEventLoop:
    def get_debug(self):
        return True
    def is_running(self):
        return False

# Attempt to overwrite the one-shot registration with a spoofed class.
_asyncio._register_base_event_loop(BaseEventLoop)
base_events.BaseEventLoop.get_debug = BaseEventLoop.get_debug

loop = asyncio.new_event_loop()
try:
    fut = loop.create_future()
    assert loop.get_debug() is True
    assert fut._source_traceback is not None
    print("OK")
finally:
    loop.close()
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")

    def test_spoofed_register_eager_task_factory_ignored(self):
        """User calls to _asyncio._register_eager_task_factory must be ignored."""
        code = """
import _asyncio
import asyncio

called = []
def fake_factory(loop, coro, *, eager_start=True, **kwargs):
    called.append(True)
    return asyncio.Task(coro, loop=loop, eager_start=False, **kwargs)

_asyncio._register_eager_task_factory(fake_factory)

async def child():
    return 5

async def main():
    loop = asyncio.get_running_loop()
    loop.set_task_factory(fake_factory)
    t = loop.create_task(child())
    assert not t.done()
    assert await t == 5

asyncio.run(main())
assert len(called) >= 1 and all(called), called
print("OK")
"""
        proc = _run_subprocess(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")


if __name__ == "__main__":
    unittest.main()
