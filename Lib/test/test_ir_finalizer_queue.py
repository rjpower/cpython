"""The finalizer queue (pyjit/design/jit.md, section 2.5).

Python never runs inside a release: finalizers, weakref callbacks and the
deallocators' Python calls go to a per-thread FIFO queue, which drains at
defined points.  These tests check the order, the drain points, exceptions,
resurrection, the collector's path and threads.
"""

import functools
import gc
import io
import sys
import textwrap
import threading
import unittest
import weakref
from test import support
from test.support import import_helper, ir_dis, script_helper, threading_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")


def queued():
    return _testinternalcapi.finalizer_queue_count()


class Logged:
    """An object whose finalizer appends its name to a log"""

    def __init__(self, log, name, token=None):
        self.log = log
        self.name = name
        self.token = token

    def __del__(self):
        self.log.append(self.name)


class TestCase(unittest.TestCase):

    def setUp(self):
        self.token = object()
        self.base = sys.getrefcount(self.token)

    def tearDown(self):
        # Every case leaves the queue empty and its objects released
        self.assertEqual(queued(), 0)
        self.assertEqual(sys.getrefcount(self.token), self.base)


class OrderTests(TestCase):

    def test_fifo(self):
        # map() calls the push from C, with no drain point between: the
        # entries queue up, and the end of list() runs them in order
        log = []
        calls = [lambda i=i: log.append(i) for i in range(5)]
        list(map(_testinternalcapi.finalizer_queue_push, calls))
        self.assertEqual(log, [0, 1, 2, 3, 4])

    def test_released_items_in_release_order(self):
        log = []
        items = [Logged(log, i, self.token) for i in range(3)]
        del items
        self.assertEqual(sorted(log), [0, 1, 2])

    def test_finalize_precedes_callback(self):
        log = []
        o = Logged(log, "del", self.token)
        r = weakref.ref(o, lambda ref: log.append("callback"))
        del o
        self.assertEqual(log, ["del", "callback"])
        self.assertIsNone(r())

    def test_generator_callback_precedes_finalize(self):
        # Generators clear weakrefs before calling their finalizer (matching
        # upstream gen_dealloc), so weakref callbacks queue before close().
        log = []

        def gen():
            try:
                yield 1
            finally:
                log.append("close")

        g = gen()
        next(g)
        r = weakref.ref(g, lambda ref: log.append("callback"))
        del g
        self.assertEqual(log, ["callback", "close"])
        self.assertIsNone(r())

    def test_finalizer_adds_entries(self):
        # The drain runs until the queue is empty, including the entries
        # that it adds
        log = []

        class Chain:
            def __init__(self, name, next=None):
                self.name = name
                self.next = next

            def __del__(self):
                log.append(self.name)
                self.next = None

        c = Chain("a", Chain("b", Chain("c")))
        del c
        self.assertEqual(log, ["a", "b", "c"])

    def test_callback_adds_entries(self):
        log = []
        holder = [Logged(log, "held", self.token)]

        def callback(ref):
            log.append("callback")
            holder.clear()

        o = Logged(log, "o", self.token)
        r = weakref.ref(o, callback)
        del o
        self.assertEqual(log, ["o", "callback", "held"])


class DrainPointTests(TestCase):

    def test_del_statement(self):
        log = []
        x = Logged(log, "x", self.token)
        del x
        self.assertEqual(log, ["x"])

    def test_rebinding(self):
        log = []
        x = Logged(log, "x", self.token)
        x = None
        self.assertEqual(log, ["x"])

    def test_end_of_native_call(self):
        log = []
        items = [Logged(log, "item", self.token)]
        items.clear()
        self.assertEqual(log, ["item"])

    def test_dict_store_replaces(self):
        log = []
        d = {"k": Logged(log, "old", self.token)}
        d["k"] = 1
        self.assertEqual(log, ["old"])

    def test_queued_call_runs_before_next_statement(self):
        log = []
        _testinternalcapi.finalizer_queue_push(lambda: log.append("call"))
        self.assertEqual(log, ["call"])

    def test_raise(self):
        # The unwinding releases the call's argument temporary; the drain at
        # the raise runs its finalizer before the handler
        log = []
        zero = 0

        def g(a, b):
            pass

        try:
            g(Logged(log, "temp", self.token), 1 // zero)
        except ZeroDivisionError:
            self.assertEqual(log, ["temp"])
        else:
            self.fail("no ZeroDivisionError")

    def test_gc_collect(self):
        log = []
        a = Logged(log, "a", self.token)
        a.cycle = a
        del a
        self.assertEqual(log, [])
        gc.collect()
        self.assertEqual(log, ["a"])

    def test_function_return(self):
        log = []

        def f():
            x = Logged(log, "x", self.token)

        f()
        self.assertEqual(log, ["x"])

    def test_generator_abandoned_in_native_call(self):
        log = []

        def gen():
            try:
                yield 1
                yield 2
            finally:
                log.append("close")

        self.assertTrue(any(gen()))
        self.assertEqual(log, ["close"])


class FrameTests(TestCase):

    def test_frame_depth_inside_del(self):
        seen = []

        class Probe:
            def __del__(self):
                seen.append(sys._getframe(1).f_code.co_name)

        def releases_by_statement():
            p = Probe()
            del p

        def releases_in_native_call():
            items = [Probe()]
            items.clear()

        releases_by_statement()
        releases_in_native_call()
        self.assertEqual(seen, ["releases_by_statement",
                                "releases_in_native_call"])


class ExceptionTests(TestCase):

    def test_finalizer_exception_is_unraisable(self):
        class Raises:
            def __del__(self):
                raise KeyError("in __del__")

        log = []
        with support.catch_unraisable_exception() as cm:
            x = Raises()
            y = Logged(log, "y", self.token)
            del x, y
            self.assertIsInstance(cm.unraisable.exc_value, KeyError)
        # The drain went on after the exception
        self.assertEqual(log, ["y"])

    def test_callback_exception_is_unraisable(self):
        def callback(ref):
            raise KeyError("in callback")

        with support.catch_unraisable_exception() as cm:
            o = Logged([], "o", self.token)
            r = weakref.ref(o, callback)
            del o
            self.assertIsInstance(cm.unraisable.exc_value, KeyError)

    def test_pending_exception_kept(self):
        class Raises:
            def __del__(self):
                raise KeyError("in __del__")

        def f():
            x = Raises()
            raise ValueError("raised")

        with support.catch_unraisable_exception() as cm:
            with self.assertRaisesRegex(ValueError, "raised"):
                f()
            self.assertIsInstance(cm.unraisable.exc_value, KeyError)

    def test_queued_call_exception_is_unraisable(self):
        def fail():
            raise KeyError("in call")

        with support.catch_unraisable_exception() as cm:
            _testinternalcapi.finalizer_queue_push(fail)
            self.assertIsInstance(cm.unraisable.exc_value, KeyError)


class ResurrectionTests(TestCase):

    def test_resurrection_runs_once(self):
        saved = []
        runs = []

        class Phoenix:
            def __del__(self):
                runs.append(1)
                saved.append(self)

        p = Phoenix()
        p.value = 42
        r = weakref.ref(p)
        del p
        self.assertEqual(runs, [1])
        self.assertEqual(saved[0].value, 42)
        # A resurrecting finalizer leaves the weak references
        self.assertIs(r(), saved[0])
        saved.clear()
        self.assertEqual(runs, [1])
        self.assertIsNone(r())

    def test_resurrection_skips_callbacks(self):
        saved = []
        log = []

        class Phoenix:
            def __del__(self):
                saved.append(self)

        p = Phoenix()
        r = weakref.ref(p, lambda ref: log.append("callback"))
        del p
        self.assertEqual(log, [])
        saved.clear()
        self.assertEqual(log, ["callback"])

    def test_finalized_flag_set_before_finalizer(self):
        seen = []

        class Probe:
            def __del__(self):
                seen.append(gc.is_finalized(self))

        p = Probe()
        del p
        self.assertEqual(seen, [True])


class CollectorTests(TestCase):

    def test_cycle_finalizer_and_callback(self):
        log = []

        class Node(Logged):
            pass

        a = Node(log, "a", self.token)
        b = Node(log, "b", self.token)
        a.other, b.other = b, a
        r = weakref.ref(a, lambda ref: log.append("callback"))
        del a, b
        gc.collect()
        self.assertEqual(sorted(log), ["a", "b", "callback"])
        self.assertIsNone(r())

    def test_cycle_resurrection(self):
        saved = []
        runs = []

        class Phoenix:
            def __del__(self):
                runs.append(1)
                saved.append(self)

        p = Phoenix()
        p.cycle = p
        del p
        gc.collect()
        self.assertEqual(runs, [1])
        self.assertEqual(len(saved), 1)
        saved.clear()
        gc.collect()
        # The finalizer ran once
        self.assertEqual(runs, [1])

    def test_finalizer_of_object_released_by_clear(self):
        # A cycle that holds a non-cyclic object with a finalizer: the clear
        # releases it, and gc.collect() drains before it returns
        log = []
        holder = []
        holder.append(holder)
        holder.append(Logged(log, "held", self.token))
        del holder
        gc.collect()
        self.assertEqual(log, ["held"])


class ThreadTests(TestCase):

    @threading_helper.requires_working_threading()
    def test_finalizers_run_on_releasing_thread(self):
        # Each thread has its own queue: a finalizer runs on the thread whose
        # release queued it, before that thread's next statement
        results = []

        class Probe:
            def __init__(self, seen):
                self.seen = seen

            def __del__(self):
                self.seen.append(threading.get_ident())

        def run():
            for _ in range(100):
                seen = []
                p = Probe(seen)
                del p
                results.append(seen == [threading.get_ident()])

        threads = [threading.Thread(target=run) for _ in range(4)]
        with threading_helper.start_threads(threads):
            pass
        self.assertEqual(results, [True] * 400)

    @threading_helper.requires_working_threading()
    def test_thread_state_clear_drains(self):
        log = []
        local = threading.local()

        def run():
            local.x = Logged(log, "local", self.token)

        t = threading.Thread(target=run)
        t.start()
        t.join()
        self.assertEqual(log, ["local"])


    @threading_helper.requires_working_threading()
    def test_thread_state_clear_finalizes_before_context_and_hooks(self):
        # As upstream: what the thread's locals release is finalized while
        # its context and async generator hooks are still set
        import _thread
        import contextvars
        var = contextvars.ContextVar("var")
        seen = []
        local = threading.local()

        def firstiter(agen):
            pass

        class Probe:
            def __del__(self):
                seen.append((var.get(None), sys.get_asyncgen_hooks().firstiter))

        def run():
            var.set("thread")
            sys.set_asyncgen_hooks(firstiter=firstiter)
            local.probe = Probe()

        _thread.start_joinable_thread(run).join()
        self.assertEqual(seen, [("thread", firstiter)])


    def test_adopted_entries(self):
        # A thread state cleared by another thread hands on its waiting
        # entries, a call(NULL, NULL) too, but not one that runs
        self.assertEqual(_testinternalcapi.finalizer_queue_adopt(), (1, 0))


class ReleaseTests(TestCase):
    """Deallocators that would run Python queue it.  The probes are C
    callables: a Python function's start polls, which would drain the queue
    inside the release and hide the order."""

    def test_function_watcher_destroy_is_queued(self):
        # Run inside the release, the watcher would see the function still
        # alive (resurrected for the notification); queued, it runs once the
        # function is freed
        _testcapi = import_helper.import_module("_testcapi")
        seen = []

        def f():
            pass
        f_id = id(f)
        ref = weakref.ref(f)

        def watcher(event, func, new_value):
            if event == _testcapi.PYFUNC_EVENT_DESTROY and func == f_id:
                seen.append(ref() is None)

        wid = _testcapi.add_func_watcher(watcher)
        try:
            del f
        finally:
            _testcapi.clear_func_watcher(wid)
        self.assertEqual(seen, [True])

    def test_legacy_tp_del_is_queued(self):
        _testcapi = import_helper.import_module("_testcapi")
        out = io.StringIO()

        class Logged:
            def __del__(self):
                out.write("logged\n")

        @_testcapi.with_tp_del
        class Legacy:
            __tp_del__ = functools.partial(print, "legacy", file=out)

        items = [Legacy(), Logged()]
        del items
        self.assertEqual([line.split()[0] for line in out.getvalue().splitlines()],
                         ["logged", "legacy"])

    def test_legacy_tp_del_resurrection(self):
        _testcapi = import_helper.import_module("_testcapi")
        kept = []
        resurrect = [True]

        @_testcapi.with_tp_del
        class Legacy:
            def __tp_del__(self):
                if resurrect:
                    kept.append(self)

        obj = Legacy()
        del obj
        self.assertEqual(len(kept), 1)
        # Resurrected, it runs again when it dies again, as upstream
        kept.clear()
        self.assertEqual(len(kept), 1)
        resurrect.clear()
        kept.clear()
        self.assertEqual(kept, [])

    def test_python_buffer_release_is_queued(self):
        # Releasing a buffer whose exporter defines __release_buffer__ runs
        # Python: the deallocations that hold such a buffer queue it, so it
        # runs after the whole release
        import pickle
        import struct
        log = []

        class Marker:
            pass

        class Buffer:
            def __init__(self, name, marker):
                self.name = name
                self.marker = marker

            def __buffer__(self, flags):
                return memoryview(b"xy")

            def __release_buffer__(self, view):
                log.append((self.name, self.marker() is None))

        marker = Marker()
        ref = weakref.ref(marker)
        items = [marker,
                 memoryview(Buffer("memoryview", ref)),
                 struct.iter_unpack("b", Buffer("iter_unpack", ref)),
                 pickle.PickleBuffer(Buffer("PickleBuffer", ref))]
        del marker
        del items
        self.assertEqual(sorted(log), [("PickleBuffer", True),
                                       ("iter_unpack", True),
                                       ("memoryview", True)])

    def test_io_base_dealloc_keeps_the_type_count(self):
        import _io
        for cls in (_io._IOBase, _io._RawIOBase, _io._BufferedIOBase,
                    _io._TextIOBase):
            with self.subTest(cls=cls.__name__):
                before = sys.getrefcount(cls)
                for _ in range(100):
                    obj = cls()
                    del obj
                self.assertEqual(sys.getrefcount(cls), before)


def run_child(source, **env):
    """Run source in a child process; returns its output lines"""
    res = script_helper.assert_python_ok(
        "-c", textwrap.dedent(source), __isolated=False, **env)
    return res.out.decode().splitlines()


# A loop whose rebinding of box closes the previous box, whose finalizer and
# weakref callback read the loop's frame.  Run with the queue's array capped
# at LIMIT entries (-1: no cap), so that the entries spill.
REBIND_LOOP = """
    import sys, weakref
    import _testinternalcapi as t

    log = []

    def callback(ref):
        loc = sys._getframe(1).f_locals
        if "i" in loc:
            log.append(("cb", loc["i"], loc["box"].k))

    class Fin:
        def __init__(self, k):
            self.k = k
            self.ref = weakref.ref(self, callback)
        def __del__(self):
            loc = sys._getframe(1).f_locals
            if "i" in loc:
                log.append(("del", self.k, loc["i"], loc["box"].k))

    class Buffer:
        # An exporter whose release runs Python
        def __init__(self, k):
            self.k = k
        def __buffer__(self, flags):
            return memoryview(b"x")
        def __release_buffer__(self, view):
            loc = sys._getframe(1).f_locals
            if "i" in loc:
                log.append(("rel", self.k, loc["i"], loc["cur"].k))

    def loop(n):
        box = Fin(0)
        i = 0
        s = 0
        while i < n:
            i += 1
            s += i
            box = Fin(i)
        return s

    def views(n):
        cur = Buffer(0)
        mv = memoryview(cur)
        i = 0
        while i < n:
            i += 1
            cur = Buffer(i)
            mv = memoryview(cur)
        return i

    prev = t.finalizer_queue_limit(LIMIT)
    s = loop(300)
    v = views(300)
    t.finalizer_queue_limit(prev)
    # Each box's finalizer and callback ran once, at the store that replaced
    # it, and saw the frame as the store left it
    dels = [e for e in log if e[0] == "del"]
    print(s, v, sorted(e[1] for e in dels) == list(range(300)))
    print([e for e in dels if e[2] != e[1] + 1 or e[3] != e[2]])
    print(sum(e[0] == "cb" for e in log), [e for e in log if e[0] == "cb" and e[1] != e[2]])
    rels = [e for e in log if e[0] == "rel"]
    print(sorted(e[1] for e in rels) == list(range(300)),
          [e for e in rels if e[2] != e[1] + 1 or e[3] != e[2]])
    print("traced", any(e[5] for e in t.trace_entries(loop.__code__))
          if hasattr(t, "trace_entries") else None)
"""


class SpillTests(TestCase):
    """The queue never runs an entry inside a release, even when its array
    cannot grow (_testinternalcapi.finalizer_queue_limit caps it): a dying
    GC object's finalize entry and a weakref callback spill through their
    own objects, other entries go to a fixed reserve, and beyond it are lost
    and reported at the next drain."""

    def setUp(self):
        super().setUp()
        self.prev = _testinternalcapi.finalizer_queue_limit(-1)

    def tearDown(self):
        _testinternalcapi.finalizer_queue_limit(self.prev)
        super().tearDown()

    def test_finalizers_and_callbacks_spill(self):
        log = []

        class Marker:
            pass

        class Fin:
            def __init__(self, k, marker):
                self.k = k
                self.marker = marker
                self.ref = weakref.ref(self, lambda r, k=k: log.append(("cb", k)))

            def __del__(self):
                # Run after the release, never inside it: the marker, which
                # the list releases last, is gone
                log.append(("del", self.k, self.marker() is None))

        marker = Marker()
        items = [marker] + [Fin(k, weakref.ref(marker)) for k in range(50)]
        del marker
        _testinternalcapi.finalizer_queue_limit(0)
        del items
        _testinternalcapi.finalizer_queue_limit(-1)
        dels = [e for e in log if e[0] == "del"]
        self.assertEqual(sorted(e[1] for e in dels), list(range(50)))
        self.assertTrue(all(e[2] for e in dels))
        self.assertEqual(sorted(e[1] for e in log if e[0] == "cb"), list(range(50)))
        # An object's finalizer precedes its callback
        for k in range(50):
            self.assertLess(log.index(("del", k, True)), log.index(("cb", k)))

    def test_spilled_finalizer_resurrects(self):
        kept = []

        class Fin:
            def __del__(self):
                kept.append(self)

        _testinternalcapi.finalizer_queue_limit(0)
        obj = Fin()
        del obj
        _testinternalcapi.finalizer_queue_limit(-1)
        self.assertEqual(len(kept), 1)
        self.assertTrue(gc.is_tracked(kept[0]))
        kept.clear()

    def test_reserve_and_loss(self):
        # Entries with no link of their own (here the queued releases of
        # exporters with __release_buffer__) take the reserve; the rest are
        # lost: they never run, and the next drain reports their count
        out = run_child("""
            import sys, weakref
            import _testinternalcapi as t
            N = t.FINALIZER_QUEUE_RESERVE + 3
            log = []
            class Marker:
                pass
            class Buffer:
                def __init__(self, marker):
                    self.marker = marker
                def __buffer__(self, flags):
                    return memoryview(b"x")
                def __release_buffer__(self, view):
                    log.append(self.marker() is None)
            marker = Marker()
            views = [marker] + [memoryview(Buffer(weakref.ref(marker)))
                                for _ in range(N)]
            del marker
            reports = []
            sys.unraisablehook = lambda u: reports.append(
                (u.exc_type.__name__, u.err_msg))
            t.finalizer_queue_limit(0)
            del views
            t.finalizer_queue_limit(-1)
            print(len(log) == t.FINALIZER_QUEUE_RESERVE, all(log))
            print(reports)
        """)
        self.assertEqual(out, [
            "True True",
            "[('MemoryError', 'Exception ignored while queueing 3 finalizers "
            "or deferred calls, which will never run')]",
        ])

    def test_rebinding_loop(self):
        # The interpreter and, where tracing is compiled in, a trace that
        # closes the old value of a home: what the release queues runs once,
        # after the store, and reads the frame as the store left it
        modes = ["off"]
        if hasattr(_testinternalcapi, "trace_compile_last"):
            modes.append("always")
        for limit in (-1, 0):
            for trace in modes:
                with self.subTest(limit=limit, trace=trace):
                    out = run_child(REBIND_LOOP.replace("LIMIT", str(limit)),
                                    PYTHON_JIT="always", PYTHON_TRACE=trace)
                    self.assertEqual(out[:4], [
                        "45150 300 True", "[]", "300 []", "True []"])
                    if trace == "always":
                        self.assertEqual(out[4], "traced True")


class StoreDrainTests(TestCase):
    """A specialized attribute store drains at its word: the finalizer of
    the value it displaced has run before the next statement."""

    WARM = 400

    def check(self, arm, targets):
        # Each case compiles its own store, whose word specializes once
        log = []
        namespace = {"log": log}
        exec(textwrap.dedent("""
            def store(o, v):
                o.x = v
                return list(log)
        """), namespace)
        store = namespace["store"]
        for n in range(self.WARM):
            store(targets[n % len(targets)], n)
        self.assertIn(arm, set(ir_dis.executing_arms(store.__code__)))
        store(targets[0], Logged(log, "old", self.token))
        self.assertEqual(store(targets[0], None), ["old"])

    def test_instance(self):
        # One class, two shapes: the store goes through the instance's values
        class Empty:
            pass
        targets = []
        for i in range(8):
            o = Empty()
            if i % 2:
                o.a = 1
            o.x = None
            targets.append(o)
        self.check("AttrWrite.Instance", targets)

    def test_slot(self):
        class Slotted:
            __slots__ = ("x",)
        self.check("AttrWrite.Slot", [Slotted(), Slotted()])

    def test_shape(self):
        class Plain:
            def __init__(self):
                self.x = None
        self.check("AttrWrite.Shape", [Plain(), Plain()])

    def test_hint(self):
        # An instance whose dict was materialized
        class Plain:
            def __init__(self):
                self.x = None
        targets = [Plain(), Plain()]
        for o in targets:
            o.__dict__
        self.check("AttrWrite.Hint", targets)


class ReturnDrainTests(unittest.TestCase):
    """A return's store into the caller's slot closes the slot's old value,
    and a finalizer run by that close can change the caller's tracing: the
    caller goes on at the head it has after the close."""

    def test_settrace_cleared_by_displaced_value(self):
        code = textwrap.dedent("""
            import sys

            class D:
                def __del__(self):
                    sys.settrace(None)

            def t(frame, event, arg):
                return t

            def g():
                sys.settrace(t)
                return 1

            def f():
                x = D()
                x = g()
                return x

            assert f() == 1
            assert sys.gettrace() is None
        """)
        script_helper.assert_python_ok("-c", code)

    def test_monitoring_cleared_by_displaced_value(self):
        code = textwrap.dedent("""
            import sys
            mon = sys.monitoring
            TOOL = 3
            mon.use_tool_id(TOOL, "test")
            lines = []
            mon.register_callback(TOOL, mon.events.LINE,
                                  lambda code, line: lines.append(line))

            class D:
                def __del__(self):
                    mon.set_events(TOOL, 0)

            def g():
                mon.set_events(TOOL, mon.events.LINE)
                return 1

            def f():
                x = D()
                x = g()
                return x

            assert f() == 1
            assert mon.get_events(TOOL) == 0
            n = len(lines)
            f
            assert len(lines) == n
        """)
        script_helper.assert_python_ok("-c", code)


class ObservedSendTests(TestCase):
    """An observed send of a receiver that is not entered (a PEP 523 hook
    refuses the claim) runs the STOP_ITERATION event before the window is
    retired; finalizers queued by the event's release wait for the word's
    exit, and every operand of the window is released."""

    def test_window_released_with_entries_queued(self):
        mon = sys.monitoring
        tool = 4
        mon.use_tool_id(tool, "test")
        self.addCleanup(mon.free_tool_id, tool)
        log = []
        refs = {}

        class Value:
            pass

        def stop(code, offset, exc):
            # The event's exception dies in C after the callback, with the
            # only reference to a finalizable object
            exc.payload = Logged(log, "payload", self.token)

        def inner():
            yield 1
            return 2

        def receiver():
            g = inner()
            refs["receiver"] = weakref.ref(g)
            return g

        def outer():
            # Only the send window holds the receiver
            return (yield from receiver())

        mon.register_callback(tool, mon.events.STOP_ITERATION, stop)
        self.addCleanup(mon.register_callback, tool, mon.events.STOP_ITERATION, None)
        mon.set_events(tool, mon.events.STOP_ITERATION)
        self.addCleanup(mon.set_events, tool, 0)
        o = outer()
        next(o)
        v = Value()
        refs["value"] = weakref.ref(v)
        recorded = []
        _testinternalcapi.set_eval_frame_record(recorded)
        try:
            with self.assertRaises(StopIteration) as cm:
                o.send(v)
        finally:
            _testinternalcapi.set_eval_frame_default()
        self.assertEqual(cm.exception.value, 2)
        self.assertEqual(log, ["payload"])
        del v, cm, o
        self.assertIsNone(refs["receiver"]())
        self.assertIsNone(refs["value"]())


class FinalizationTests(unittest.TestCase):

    def test_interpreter_finalization_drains(self):
        code = textwrap.dedent("""
            class A:
                def __del__(self):
                    print("finalized", flush=True)
            a = A()
        """)
        rc, out, err = script_helper.assert_python_ok("-c", code)
        self.assertEqual(out.strip(), b"finalized")


if __name__ == "__main__":
    unittest.main()
