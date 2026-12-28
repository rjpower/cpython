"""Regression tests for Track 116A Round-60 PyJIT Python/ & Modules/ fixes.

Covers:
1. Python/ceval_call.{h,c} (Neon R60-N01):
   - Whole-class generator gen_prologue() GC-tracking unification:
     _PyEval_gen_prologue_run() untracks freshly allocated generators across
     cell creation and genexp iter()/aiter() (re-tracking only on success if
     tracked on entry), so gc.get_objects() cannot observe a half-initialized
     generator or async generator on any creation path (call_new_generator,
     call_bind_core, _PyRop_PlanGenerator, _PyRop_NewIterGenerator,
     eval_new_generator).
2. Python/rop_externs_frame.c & Python/ceval.c (Opus Bug 5):
   - _PyRop_GroupMatch() safely materializes non-object (inline int/float)
     remainders returned by custom ExceptionGroup.split(), and
     _PyEval_ExceptionGroupMatch() avoids asserting PyExceptionInstance_Check
     on non-exception remainders so _PyExc_PrepReraiseStar() raises ValueError
     matching upstream.
3. Python/ceval.c & Python/ceval_call.c (Opus Bug 6):
   - _Py_CheckRecursiveCallPy() computes the headroom check in int64_t so
     py_recursion_limit == INT_MAX (2**31 - 1) cannot overflow signed 32-bit
     int and trigger Py_FatalError.
   - eval_new_generator() guards _Py_CheckRecursiveCallPy() behind
     cur_depth >= tstate->py_recursion_limit while preserving R56/R57
     recursion-limit and arg-binding order semantics.
4. Modules/itertoolsmodule.c (Opus Bug 3 & Bug 7):
   - pairwise_next_value() clears both po->it and po->old when the first
     element fetch exhausts or errors (including after re-entrant calls that
     populated po->old).
   - itertools.count retains the original int-subclass step alongside fast
     mode and uses it in count_nextlong() when switching at sys.maxsize, so
     overridden __radd__ is invoked at the transition while fast mode remains
     exact int below sys.maxsize.
5. Modules/_operator.c (Opus Bug 9):
   - itemgetter and attrgetter tp_call wrappers check _PyArg_NoKeywords()
     before PyVectorcall_Call(), so .__call__(..., **{1: 2}) raises
     "itemgetter() takes no keyword arguments" /
     "attrgetter() takes no keyword arguments" matching upstream.
"""

import gc
import itertools
from operator import attrgetter, itemgetter
import sys
import types
import unittest
import weakref


class TestGenPrologueGCTracking(unittest.TestCase):
    """Neon R60-N01: gen_prologue() must keep gen GC-untracked across prologue."""

    def test_sync_genexp_exact_call_hides_gen_during_iter(self):
        class BadIter:
            def __init__(self, attack=False):
                self.attack = attack

            def __iter__(self):
                if self.attack:
                    for obj in gc.get_objects():
                        if (isinstance(obj, types.GeneratorType)
                                and obj.gi_code.co_name == "<genexpr>"):
                            next(obj)
                    raise RuntimeError("boom")
                return iter(())

        def make_gen(it):
            return (x for x in it)

        # Warm up to specialize call_new_generator / JIT paths
        for _ in range(200):
            self.assertEqual(list(make_gen(BadIter(False))), [])
        gc.collect()

        with self.assertRaisesRegex(RuntimeError, "boom"):
            make_gen(BadIter(True))

    def test_async_genexp_exact_call_hides_agen_during_aiter(self):
        class BadAIter:
            def __init__(self, attack=False):
                self.attack = attack

            def __aiter__(self):
                if self.attack:
                    for obj in gc.get_objects():
                        if (isinstance(obj, types.AsyncGeneratorType)
                                and obj.ag_code.co_name == "<genexpr>"):
                            an = obj.__anext__()
                            an.send(None)
                    raise RuntimeError("aboom")
                return self

            async def __anext__(self):
                raise StopAsyncIteration

        async def make_agen(it):
            return (x async for x in it)

        for _ in range(200):
            coro = make_agen(BadAIter(False))
            try:
                coro.send(None)
            except StopIteration as e:
                ag = e.value
            del coro, ag
        gc.collect()

        coro = make_agen(BadAIter(True))
        with self.assertRaisesRegex(RuntimeError, "aboom"):
            coro.send(None)

    def test_genexp_nested_closure_cell_and_gc_visibility(self):
        observed = []

        class ProbeIter:
            def __init__(self, probe=False):
                self.probe = probe

            def __iter__(self):
                if self.probe:
                    for obj in gc.get_objects():
                        if (isinstance(obj, types.GeneratorType)
                                and obj.gi_code.co_name == "<genexpr>"):
                            observed.append(obj)
                return iter((1, 2))

        def make_gen(it, factor):
            return (x * factor for x in it)

        for _ in range(200):
            self.assertEqual(list(make_gen(ProbeIter(False), 3)), [3, 6])
        gc.collect()

        g = make_gen(ProbeIter(True), 3)
        # During __iter__, the half-initialized genexp must not be GC-tracked
        self.assertEqual(observed, [])
        # After successful creation, the generator MUST be GC-tracked
        self.assertTrue(gc.is_tracked(g))
        self.assertEqual(list(g), [3, 6])

    def test_genexp_discard_del_does_not_observe_failing_gen(self):
        observed = []

        class ArgWatcher:
            def __del__(self):
                for obj in gc.get_objects():
                    if (isinstance(obj, types.GeneratorType)
                            and obj.gi_code.co_name == "<genexpr>"):
                        observed.append(obj)

        class FailIter:
            def __init__(self, fail=False):
                self.fail = fail
                self.watcher = ArgWatcher() if fail else None

            def __iter__(self):
                if self.fail:
                    raise RuntimeError("iter_fail")
                return iter(())

        def make_gen(it):
            return (x for x in it)

        for _ in range(200):
            list(make_gen(FailIter(False)))
        gc.collect()

        with self.assertRaisesRegex(RuntimeError, "iter_fail"):
            make_gen(FailIter(True))
        gc.collect()
        self.assertEqual(observed, [])

    def test_iter_generator_and_kwarg_plan_generator_tracked_after_success(self):
        class CustomIterable:
            def __iter__(self):
                val = 10
                def inner():
                    return val
                yield inner()

        def kw_gen(a, b=2):
            def inner():
                return a + b
            yield inner()

        for _ in range(200):
            it = iter(CustomIterable())
            self.assertTrue(gc.is_tracked(it))
            self.assertEqual(next(it), 10)

            g = kw_gen(1, b=5)
            self.assertTrue(gc.is_tracked(g))
            self.assertEqual(next(g), 6)


class TestExceptStarGroupMatchNonExceptionRest(unittest.TestCase):
    """Opus Bug 5: custom ExceptionGroup.split() returning non-exception rest."""

    def _run_custom_split(self, split_return):
        class EG(ExceptionGroup):
            def split(self, typ):
                return split_return

        with self.assertRaises(ValueError) as cm:
            try:
                raise EG("x", [ValueError(1), TypeError(2)])
            except* ValueError:
                raise KeyError("from handler")
            except* TypeError:
                pass
        return cm.exception

    def test_inline_int_rest(self):
        exc = self._run_custom_split((ValueError("match"), 5))
        self.assertEqual(
            str(exc),
            "Item 1 of second argument (exceptions) is not an exception",
        )

    def test_inline_float_rest(self):
        exc = self._run_custom_split((ValueError("match"), 3.25))
        self.assertEqual(
            str(exc),
            "Item 1 of second argument (exceptions) is not an exception",
        )

    def test_heap_int_and_str_rest(self):
        for bad_rest in (10**40, "not_an_exception", (1, 2)):
            with self.subTest(bad_rest=bad_rest):
                exc = self._run_custom_split((ValueError("match"), bad_rest))
                self.assertEqual(
                    str(exc),
                    "Item 1 of second argument (exceptions) is not an exception",
                )

    def test_exception_class_rest(self):
        exc = self._run_custom_split((ValueError("match"), TypeError))
        self.assertEqual(
            str(exc),
            "Item 0 of second argument (exceptions) is not an exception",
        )

    def test_inline_int_rest_through_multiple_except_star_clauses(self):
        class EG(ExceptionGroup):
            def split(self, typ):
                return ValueError("match"), 42

        with self.assertRaises(ValueError) as cm:
            try:
                raise EG("x", [ValueError(1), TypeError(2)])
            except* ValueError:
                raise RuntimeError("from handler")
            except* KeyError:
                pass
            except* TypeError:
                pass
        self.assertEqual(
            str(cm.exception),
            "Item 1 of second argument (exceptions) is not an exception",
        )


class TestRecursionHeadroomIntMaxOverflow(unittest.TestCase):
    """Opus Bug 6: _Py_CheckRecursiveCallPy must not overflow INT_MAX + 50."""

    def test_int_max_recursion_limit_inside_throw_init(self):
        old_limit = sys.getrecursionlimit()
        try:
            def g(a, b=2):
                yield a + b

            class E(Exception):
                def __init__(self, *args):
                    sys.setrecursionlimit(2**31 - 1)
                    gen = g(1, b=2)
                    self.val = next(gen)

            def trigger():
                yield

            it = trigger()
            next(it)
            with self.assertRaises(E) as cm:
                it.throw(E)
            self.assertEqual(cm.exception.val, 3)
        finally:
            sys.setrecursionlimit(old_limit)

    def test_eval_new_generator_arg_error_before_recursion_error(self):
        # Preserve R57 Opus Bug 7: invalid args at recursion limit raise
        # TypeError before RecursionError for plain, generator, and coroutine.
        def plain(x):
            pass

        def gen(x):
            yield x

        async def coro(x):
            pass

        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(200)
            results = {}

            def make(fn):
                def recurse():
                    try:
                        recurse()
                    except RecursionError:
                        if fn.__name__ not in results:
                            try:
                                fn()
                            except Exception as e:
                                results[fn.__name__] = type(e).__name__
                return recurse

            for fn in (plain, gen, coro):
                make(fn)()
            self.assertEqual(
                results,
                {"plain": "TypeError", "gen": "TypeError", "coro": "TypeError"},
            )
        finally:
            sys.setrecursionlimit(old_limit)

    def test_generator_call_respects_recursion_limit(self):
        # Preserve R56 Opus Bug 9: calling a generator consumes 1 depth level.
        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(200)

            def g(x):
                yield x

            def a(n):
                return a(n - 1) if n else g(1)

            def b(n):
                return b(n - 1) if n else 1

            for _ in range(500):
                a(1)
                b(1)

            def deepest(fn):
                n = 0
                while True:
                    try:
                        fn(n)
                    except RecursionError:
                        return n
                    n += 1

            self.assertEqual(deepest(b) - deepest(a), 1)
        finally:
            sys.setrecursionlimit(old_limit)


class TestItertoolsPairwiseAndCount(unittest.TestCase):
    """Opus Bug 3 (pairwise stale po->old) & Bug 7 (count int-subclass step)."""

    def test_pairwise_reentrant_exhaustion_clears_old(self):
        class O:
            pass

        refs = []

        class It:
            n = 0

            def __iter__(self):
                return self

            def __next__(self):
                self.n += 1
                if self.n == 1:
                    r1 = next(pw)
                    r2 = next(pw)
                    del r1, r2
                    raise StopIteration
                o = O()
                refs.append(weakref.ref(o))
                return o

        pw = itertools.pairwise(It())
        self.assertIsNone(next(pw, None))
        gc.collect()
        self.assertEqual(len(refs), 3)
        self.assertIsNone(refs[2]())
        self.assertIsNone(next(pw, None))

    def test_pairwise_reentrant_error_clears_old(self):
        class O:
            pass

        refs = []

        class It:
            n = 0

            def __iter__(self):
                return self

            def __next__(self):
                self.n += 1
                if self.n == 1:
                    r1 = next(pw)
                    r2 = next(pw)
                    del r1, r2
                    raise RuntimeError("first_fetch_boom")
                o = O()
                refs.append(weakref.ref(o))
                return o

        pw = itertools.pairwise(It())
        with self.assertRaisesRegex(RuntimeError, "first_fetch_boom"):
            next(pw)
        gc.collect()
        self.assertEqual(len(refs), 3)
        self.assertIsNone(refs[2]())
        self.assertIsNone(next(pw, None))

    def test_count_int_subclass_step_at_maxsize(self):
        class S(int):
            def __radd__(self, other):
                return "radd"

        c = itertools.count(sys.maxsize, S(1))
        self.assertEqual(repr(c), f"count({sys.maxsize})")
        self.assertEqual(next(c), sys.maxsize)
        self.assertEqual(repr(c), "count('radd')")
        self.assertEqual(next(c), "radd")

    def test_count_int_subclass_step_crosses_maxsize_boundary(self):
        calls = []

        class S(int):
            def __radd__(self, other):
                calls.append(other)
                return ("radd", other)

        c = itertools.count(sys.maxsize - 2, S(1))
        # Below sys.maxsize: fast mode returns exact int without calling __radd__
        v0 = next(c)
        v1 = next(c)
        self.assertEqual(v0, sys.maxsize - 2)
        self.assertEqual(v1, sys.maxsize - 1)
        self.assertIs(type(v0), int)
        self.assertIs(type(v1), int)
        self.assertEqual(calls, [])
        # At sys.maxsize: switches to slow mode and invokes S(1).__radd__
        v2 = next(c)
        self.assertEqual(v2, sys.maxsize)
        self.assertEqual(calls, [sys.maxsize])
        v3 = next(c)
        self.assertEqual(v3, ("radd", sys.maxsize))

    def test_count_fast_mode_normalizes_bool_start_and_preserves_repr(self):
        class S(int):
            def __radd__(self, other):
                return "should_not_call_in_fast_mode"

        c = itertools.count(True, S(1))
        self.assertEqual(repr(c), "count(1)")
        v = next(c)
        self.assertEqual(v, 1)
        self.assertIs(type(v), int)
        self.assertEqual(next(c), 2)

        c2 = itertools.count(0, S(2))
        self.assertEqual(repr(c2), "count(0, 2)")
        self.assertEqual(next(c2), 0)
        self.assertEqual(next(c2), "should_not_call_in_fast_mode")


class TestOperatorItemgetterAttrgetterCallKwargs(unittest.TestCase):
    """Opus Bug 9: itemgetter/attrgetter.__call__ rejects kwargs before key check."""

    def test_nonstr_kwargs_via_dunder_call(self):
        cases = [
            (itemgetter(0), [1], "itemgetter() takes no keyword arguments"),
            (itemgetter(0, 1), [1, 2], "itemgetter() takes no keyword arguments"),
            (attrgetter("real"), 1, "attrgetter() takes no keyword arguments"),
            (
                attrgetter("real", "imag"),
                1,
                "attrgetter() takes no keyword arguments",
            ),
        ]
        for getter, arg, expected in cases:
            with self.subTest(getter=getter):
                with self.assertRaises(TypeError) as cm:
                    getter.__call__(arg, **{1: 2})
                self.assertEqual(str(cm.exception), expected)

                # Also with 0 or 2 positional args: NoKeywords runs first
                with self.assertRaises(TypeError) as cm0:
                    getter.__call__(**{1: 2})
                self.assertEqual(str(cm0.exception), expected)

                with self.assertRaises(TypeError) as cm2:
                    getter.__call__(arg, arg, **{1: 2})
                self.assertEqual(str(cm2.exception), expected)

                # Regular string kwargs also give the same message
                with self.assertRaises(TypeError) as cm_str:
                    getter.__call__(arg, x=1)
                self.assertEqual(str(cm_str.exception), expected)

    def test_empty_kwargs_and_normal_dunder_call(self):
        ig = itemgetter(0)
        ag = attrgetter("real")
        self.assertEqual(ig.__call__([42], **{}), 42)
        self.assertEqual(ag.__call__(7, **{}), 7)
        with self.assertRaisesRegex(TypeError, "itemgetter expected 1 argument, got 0"):
            ig.__call__()
        with self.assertRaisesRegex(TypeError, "attrgetter expected 1 argument, got 0"):
            ag.__call__()


if __name__ == "__main__":
    unittest.main()
