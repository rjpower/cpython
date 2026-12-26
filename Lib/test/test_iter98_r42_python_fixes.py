"""Regression tests for PyJIT Iter 98 Track 98A (Round-42 Python/ & Modules/ fixes)."""

import functools
import gc
import json
import operator
import pickle
import sys
import textwrap
import types
import unittest
import weakref
from test import support
from test.support import import_helper, script_helper

_json = import_helper.import_module("_json")


class TStringFormatSpecSubclassTests(unittest.TestCase):
    """R42-N1: PEP 750 t-string dynamic format spec returning a str subclass."""

    def test_dynamic_format_spec_str_subclass(self):
        class SubStr(str):
            def __format__(self, spec):
                return self

        spec = SubStr(">5")
        out = []
        for i in range(60):
            t = t"{i:{spec}}"
            if i == 59:
                fs = t.interpolations[0].format_spec
                out.append((fs, type(fs)))
        self.assertEqual(out, [(">5", SubStr)])
        self.assertIs(out[0][0], spec)

    def test_dynamic_format_spec_with_conversions(self):
        class SubStr(str):
            def __format__(self, spec):
                return self

        spec = SubStr("<8")
        for i in range(40):
            t = t"{i!r:{spec}}"
            self.assertIs(type(t.interpolations[0].format_spec), SubStr)
            self.assertEqual(t.interpolations[0].format_spec, "<8")
            self.assertEqual(t.interpolations[0].conversion, "r")


class GCDeleteTests(unittest.TestCase):
    """R42-O6: delete_garbage_vec calls tp_clear unconditionally before Py_DECREF."""

    def test_delete_garbage_clears_lru_cache_cycle_safely(self):
        class C:
            pass

        class Trigger:
            __slots__ = ()

            def __del__(self):
                C.__del__ = lambda s: s.w(0)

        def build():
            @functools.lru_cache(maxsize=4)
            def w(x):
                return Trigger()

            w(0)
            c = C()
            c.w = w
            h = [c]
            w.h = h
            del w, c
            gc.collect()

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            with support.catch_unraisable_exception():
                build()
                gc.collect()
        finally:
            if was_enabled:
                gc.enable()

    def test_delete_garbage_clears_closure_cycle_before_decref(self):
        class C:
            pass

        class Trigger:
            __slots__ = ()

            def __del__(self):
                C.__del__ = lambda s: s.target()

        def build():
            x = 1

            def closure_fn():
                return x

            c = C()
            c.target = closure_fn
            t = Trigger()
            cyc = [closure_fn, c, t]
            c.cyc = cyc
            closure_fn._cyc = cyc
            del closure_fn, c, t, cyc

        was_enabled = gc.isenabled()
        gc.disable()
        try:
            with support.catch_unraisable_exception() as cm:
                build()
                gc.collect()
                if cm.unraisable is not None:
                    self.assertIs(cm.unraisable.exc_type, AttributeError)
        finally:
            if was_enabled:
                gc.enable()

    def test_delete_garbage_clears_partial_and_itemgetter_cycles(self):
        for make_target in (
            lambda: functools.partial(int, "10"),
            lambda: operator.itemgetter(0),
        ):
            with self.subTest(make_target=make_target):
                class C:
                    pass

                class Trigger:
                    __slots__ = ()

                    def __del__(self):
                        C.__del__ = lambda s: s.target([1])

                def build():
                    target = make_target()
                    c = C()
                    c.target = target
                    t = Trigger()
                    cyc = [target, c, t]
                    c.cyc = cyc
                    del target, c, t, cyc

                was_enabled = gc.isenabled()
                gc.disable()
                try:
                    with support.catch_unraisable_exception():
                        build()
                        gc.collect()
                finally:
                    if was_enabled:
                        gc.enable()

class GeneratorPrologueAndTrackingTests(unittest.TestCase):
    """R42-O12 & R42-O14: genexp recursion guard & untracked generator creation."""

    def test_sync_genexp_iter_recursion_error(self):
        genexp_code = (x for x in ()).gi_code

        class C:
            pass

        C.__iter__ = types.FunctionType(genexp_code, globals())
        with self.assertRaises(RecursionError):
            for _ in C():
                pass

    def test_async_genexp_aiter_recursion_error(self):
        async def _make():
            return (x async for x in _empty_aiter())

        async def _empty_aiter():
            if False:
                yield 0

        coro = _make()
        try:
            ag = coro.send(None)
        except StopIteration as e:
            ag = e.value
        agenexp_code = ag.ag_code
        ag.ag_frame and None

        class C:
            pass

        C.__aiter__ = types.FunctionType(agenexp_code, globals())

        async def drive():
            async for _ in C():
                pass

        c = drive()
        with self.assertRaises(RecursionError):
            c.send(None)

    def test_half_bound_generator_not_visible_to_gc(self):
        found = []

        def g(x, y):
            yield (x, y)

        class K(str):
            __hash__ = str.__hash__

            def __eq__(self, other):
                for o in gc.get_objects():
                    if type(o) is types.GeneratorType and o.gi_code is g.__code__:
                        found.append(o)
                return str.__eq__(self, other)

        with self.assertRaises(TypeError):
            g(**{K("x"): object()})
        self.assertEqual(found, [])

    def test_genexp_not_visible_to_gc_during_iter_prologue(self):
        found = []
        target_code = (x for x in ()).gi_code

        class EvilIterable:
            def __iter__(self):
                for o in gc.get_objects():
                    if type(o) is types.GeneratorType and o.gi_code is target_code:
                        found.append(o)
                return iter(())

        genexp_fn = types.FunctionType(target_code, globals())
        g = genexp_fn(EvilIterable())
        self.assertEqual(list(g), [])
        self.assertEqual(found, [])


class MonitoringFixesTests(unittest.TestCase):
    """R42-O13 & R42-O16a: unbounded C_RETURN disable depth & STOP_ITERATION tuple."""

    def test_c_return_preserved_past_depth_64(self):
        M = sys.monitoring
        E = M.events
        T = 1
        N = 100

        ns = {}
        for i in range(N):
            exec(f"def f{i}(x): return next(map(f{i + 1}, (0,)))", ns)
        exec(f"def f{N}(x): return 0", ns)

        hits = 0

        def on_call(code, off, fn, arg):
            return M.DISABLE

        def on_ret(code, off, fn, arg):
            nonlocal hits
            hits += fn is next

        M.use_tool_id(T, "iter98_r42_o13")
        try:
            M.register_callback(T, E.CALL, on_call)
            M.register_callback(T, E.C_RETURN, on_ret)
            M.set_events(T, E.CALL)
            ns["f0"](0)
        finally:
            M.set_events(T, 0)
            M.free_tool_id(T)

        self.assertEqual(hits, N)

    def test_c_raise_preserved_past_depth_64(self):
        M = sys.monitoring
        E = M.events
        T = 1
        N = 80

        ns = {}
        for i in range(N):
            exec(f"def f{i}(x): return next(map(f{i + 1}, (0,)))", ns)
        exec(f"def f{N}(x): raise ValueError('boom')", ns)

        raises = 0

        def on_call(code, off, fn, arg):
            return M.DISABLE

        def on_raise(code, off, fn, exc):
            nonlocal raises
            raises += fn is next

        M.use_tool_id(T, "iter98_r42_o13_raise")
        try:
            M.register_callback(T, E.CALL, on_call)
            M.register_callback(T, E.C_RAISE, on_raise)
            M.set_events(T, E.CALL)
            with self.assertRaises(ValueError):
                ns["f0"](0)
        finally:
            M.set_events(T, 0)
            M.free_tool_id(T)

        self.assertEqual(raises, N)

    def test_stop_iteration_tuple_return_matches_upstream(self):
        M = sys.monitoring
        E = M.events

        def g_tuple():
            yield 0
            return (1, 2)

        def g_none():
            yield 0
            return None

        def g_scalar():
            yield 0
            return 42

        def d(sub):
            yield from sub()

        seen = []

        def on_stop(code, off, exc):
            if code is d.__code__:
                seen.append((exc.args, exc.value))

        M.use_tool_id(1, "iter98_r42_o16a")
        try:
            M.register_callback(1, E.STOP_ITERATION, on_stop)
            M.set_events(1, E.STOP_ITERATION)
            list(d(g_tuple))
            list(d(g_none))
            list(d(g_scalar))
        finally:
            M.set_events(1, 0)
            M.free_tool_id(1)

        self.assertEqual(seen, [
            ((1, 2), 1),
            ((), None),
            ((42,), 42),
        ])


class BuiltinsFixesTests(unittest.TestCase):
    """R42-O4, R42-O5, and sum float fallback."""

    def test_all_any_filter_class_change_raises_attribute_error(self):
        class NoNext:
            pass

        class It:
            def __init__(self, val):
                self.value = val

            def __iter__(self):
                return self

            def __next__(self):
                self.__class__ = NoNext
                return self.value

        with self.assertRaises(AttributeError):
            all(It(1))
        with self.assertRaises(AttributeError):
            any(It(0))
        with self.assertRaises(AttributeError):
            next(filter(None, It(0)))
        with self.assertRaises(AttributeError):
            next(filter(lambda x: False, It(1)))

    def test_min_max_did_you_mean_suggestions(self):
        for fn in (min, max):
            with self.subTest(fn=fn.__name__):
                with self.assertRaisesRegex(TypeError, r"Did you mean 'default'\?"):
                    fn([], defaul=0)
                with self.assertRaisesRegex(TypeError, r"Did you mean 'key'\?"):
                    fn([1, 2], ke=int)
                with self.assertRaisesRegex(
                    TypeError, r"takes at most 2 keyword arguments \(3 given\)"
                ):
                    fn([1], a=1, b=2, c=3)

    def test_sum_float_fallback(self):
        class Box:
            def __init__(self, v):
                self.v = v

            def __radd__(self, other):
                return other + self.v

        self.assertEqual(sum([1.5, 2.5, Box(3.0)]), 7.0)


class FinalizerQueueDrainLostTests(unittest.TestCase):
    """Latent Python/finalizer_queue.c: draining entries queued during report_lost."""

    def test_finalizer_queued_during_report_lost_still_drains(self):
        res = script_helper.assert_python_ok(
            "-c",
            textwrap.dedent("""
                import sys, weakref
                import _testinternalcapi as t

                N = t.FINALIZER_QUEUE_RESERVE + 3
                log = []

                class Late:
                    def __del__(self):
                        log.append("late_del")

                class Buffer:
                    def __buffer__(self, flags):
                        return memoryview(b"x")
                    def __release_buffer__(self, view):
                        pass

                holder = [Late()]

                def hook(u):
                    log.append(("lost", u.exc_type.__name__))
                    t.finalizer_queue_limit(-1)
                    holder.clear()

                sys.unraisablehook = hook
                views = [memoryview(Buffer()) for _ in range(N)]
                t.finalizer_queue_limit(0)
                del views
                t.finalizer_queue_limit(-1)
                assert t.finalizer_queue_count() == 0, t.finalizer_queue_count()
                assert "late_del" in log, log
                print("OK")
            """),
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")


class _PickleSlotted:
    __slots__ = ("a", "b")

    def __init__(self, a=0, b=0):
        self.a = a
        self.b = b


class _PickleWithSlotStateError:
    __slots__ = ("x",)

    def __getstate__(self):
        return (None, {"x": 1})

    def __setattr__(self, name, value):
        raise RuntimeError("slotstate boom")


class PickleAndJsonLatentFixesTests(unittest.TestCase):
    """Latent Modules/_pickle.c and Modules/_json.c fixes."""

    def test_pickle_slotstate_roundtrip_and_setattr_error(self):
        s = _PickleSlotted(10, "hi")
        restored = pickle.loads(pickle.dumps(s))
        self.assertEqual((restored.a, restored.b), (10, "hi"))

        payload = pickle.dumps(_PickleWithSlotStateError())
        with self.assertRaisesRegex(RuntimeError, "slotstate boom"):
            pickle.loads(payload)

    def test_json_scanner_and_encoder_non_str_kwargs_errors(self):
        scanner = _json.make_scanner(json.JSONDecoder())
        encoder = _json.make_encoder(
            None, None, _json.encode_basestring, None, ":", ",", False, False, True
        )
        cases = [
            (scanner, ("1", 0), {1: 2}, r"scan_once\(\) takes at most 2 arguments \(3 given\)"),
            (scanner, (), {1: 2}, r"scan_once\(\) missing required argument 'string' \(pos 1\)"),
            (scanner, ("1", 0, 3), {1: 2}, r"scan_once\(\) takes at most 2 arguments \(4 given\)"),
            (encoder, ("1", 0), {1: 2}, r"_iterencode\(\) takes at most 2 arguments \(3 given\)"),
            (encoder, (), {1: 2}, r"_iterencode\(\) missing required argument 'obj' \(pos 1\)"),
            (encoder, ("1", 0, 3), {1: 2}, r"_iterencode\(\) takes at most 2 arguments \(4 given\)"),
        ]
        for fn, args, kw, pattern in cases:
            with self.subTest(fn=type(fn).__name__, args=args, kw=kw):
                with self.assertRaisesRegex(TypeError, pattern):
                    fn(*args, **kw)

        # Normal calls still work identically.
        self.assertEqual(scanner("123", 0), (123, 3))
        self.assertEqual(encoder([1, 2], 0), ("[1,2]",))


if __name__ == "__main__":
    unittest.main()
