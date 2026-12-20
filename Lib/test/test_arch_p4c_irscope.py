"""Tests for Track P4C: structured _PyIRScope table in regcfg and
replacement of frame_jump.c's save_tops fixpoint (fixes R6-Opus-3 structurally).
"""

import gc
import sys
import unittest
import warnings
import weakref
from test import support


def _run_jump(func, from_rel, to_rel, *, nth=1, args=()):
    code = func.__code__
    base = code.co_firstlineno
    state = {"hits": 0, "status": None, "error": None}

    def tracer(frame, event, arg):
        if event == "line" and frame.f_code is code and frame.f_lineno == base + from_rel:
            state["hits"] += 1
            if state["hits"] == nth:
                try:
                    frame.f_lineno = base + to_rel
                    state["status"] = "ok"
                except Exception as exc:
                    state["status"] = type(exc).__name__
                    state["error"] = str(exc)
        return tracer

    with warnings.catch_warnings():
        warnings.simplefilter("ignore", RuntimeWarning)
        old = sys.gettrace()
        sys.settrace(tracer)
        try:
            res = func(*args)
        finally:
            sys.settrace(old)
    return state["status"], res, state["error"]


class TestArchP4CIRScope(unittest.TestCase):
    def test_r6_opus_3_disjoint_comprehensions_sharing_k_unbound(self):
        """Exact R6-Opus-3 reproducer: later comprehension sharing `k` in
        try/except must not poison jumping out of an earlier comprehension in
        try/finally."""
        def f():
            r = []
            try:
                dd = {k: k for k in range(3)}
                r.append(len(dd))
            finally:
                r.append("fin")
            try:
                ss = {k for k in range(2)}
            except ZeroDivisionError:
                pass
            return r

        status, res, err = _run_jump(f, 3, 6, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertEqual(res, ["fin"])

    def test_disjoint_comprehensions_sharing_k_bound(self):
        """When outer `k` is bound before the first comprehension, jumping out
        to `finally:` restores outer `k`, and the subsequent comprehension
        sharing `k` preserves outer `k` too."""
        marker = object()

        def f():
            k = marker
            r = []
            try:
                dd = {k: k for k in range(3)}
                r.append(len(dd))
            finally:
                r.append(("fin", k))
            try:
                ss = {k for k in range(2)}
                r.append(len(ss))
            except ZeroDivisionError:
                pass
            return r, k

        status, (res, k_out), err = _run_jump(f, 4, 7, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertEqual(res, [("fin", marker), 2])
        self.assertIs(k_out, marker)

    def test_disjoint_comprehensions_in_try_and_finally_sharing_k(self):
        """Jumping from a comprehension in `try` into a `finally` that itself
        contains another comprehension sharing `k`."""
        def f():
            k = "outer"
            r = []
            try:
                a = [k for k in range(3)]
                r.append(a)
            finally:
                b = [k + 10 for k in range(2)]
                r.append((b, k))
            return r, k

        status, (res, k_out), err = _run_jump(f, 4, 7, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertEqual(res, [([10, 11], "outer")])
        self.assertEqual(k_out, "outer")

    def test_three_disjoint_comprehensions_list_set_dict(self):
        """Three disjoint comprehensions sharing `k` across try/except/finally."""
        def f():
            k = "kept"
            out = []
            try:
                a = [k for k in range(3)]
                out.append(("a", len(a)))
            finally:
                out.append(("fin1", k))
            try:
                b = {k for k in range(2)}
                out.append(("b", len(b)))
            except ValueError:
                pass
            c = {k: k * 2 for k in range(2)}
            out.append(("c", len(c), k))
            return out

        status, res, err = _run_jump(f, 4, 7, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertEqual(res, [("fin1", "kept"), ("b", 2), ("c", 2, "kept")])

    def test_nested_comprehension_shadowing_outer_k_restore(self):
        """Jumping out of a nested comprehension shadowing outer `k` restores
        the outermost `k` accurately (not the intermediate comprehension's `k`)."""
        outer_k = ("outer", 42)

        def f():
            k = outer_k
            res = [
                [
                    k + 100
                    for k in range(3)
                ]
                for k in range(4)
            ]
            return k, res

        # base+0: def f():
        # base+1: k = outer_k
        # base+2: res = [
        # base+3:   [
        # base+4:     k + 100
        # base+5:     for k in range(3)
        # base+6:   ]
        # base+7:   for k in range(4)
        # base+8: ]
        # base+9: return k, res
        status, (k_out, res), err = _run_jump(f, 4, 9, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertIs(k_out, outer_k)
        self.assertIsNone(res)

    def test_triple_nested_comprehension_shadowing_outer_k(self):
        """Jumping out from 3-deep nested comprehensions all shadowing `k`."""
        sentinel = object()

        def f():
            k = sentinel
            x = [
                [
                    [
                        k
                        for k in range(2)
                    ]
                    for k in range(2)
                ]
                for k in range(2)
            ]
            return k

        status, k_out, err = _run_jump(f, 5, 12, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertIs(k_out, sentinel)

    def test_multi_variable_comprehension_restores_all_outer_locals(self):
        """Jumping out of a multi-clause comprehension restores every outer
        local saved by its SaveLocal scopes."""
        def f():
            a = "outer_a"
            b = "outer_b"
            pairs = [
                (a, b)
                for a in range(3)
                for b in range(3)
            ]
            return a, b

        status, (a_out, b_out), err = _run_jump(f, 4, 8, nth=3)
        self.assertEqual(status, "ok", err)
        self.assertEqual((a_out, b_out), ("outer_a", "outer_b"))

    def test_comprehension_inside_for_loop_jump_out(self):
        """Jumping out of a comprehension inside an outer `for` loop restores
        outer `k` cleanly (previously rejected by cyclic-producer BFS)."""
        def f():
            k = "outer"
            for i in range(2):
                dd = [
                    k * 2
                    for k in range(3)
                ]
            return k

        status, k_out, err = _run_jump(f, 4, 7, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertEqual(k_out, "outer")

    def test_jump_into_comprehension_from_outside_rejected(self):
        """Jumping INTO a comprehension body from outside must remain rejected."""
        def f():
            y = 1
            x = [
                k * 2
                for k in range(3)
            ]
            return y, x

        status, res, _ = _run_jump(f, 1, 3, nth=1)
        self.assertEqual(status, "ValueError")
        self.assertEqual(res, (1, [0, 2, 4]))

    def test_jump_into_nested_comprehension_rejected(self):
        """Jumping from outside directly into a nested comprehension must fail."""
        def f():
            k = "outer"
            z = [
                [
                    k + 1
                    for k in range(2)
                ]
                for k in range(2)
            ]
            return k, z

        status, res, _ = _run_jump(f, 1, 4, nth=1)
        self.assertEqual(status, "ValueError")
        self.assertEqual(res, ("outer", [[1, 2], [1, 2]]))

    def test_gc_refcount_and_teardown_on_jump_out(self):
        """Jumping out of nested comprehensions keeps outer `k` alive with
        exact refcount and releases abandoned comprehension temporaries."""
        finalized = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                finalized.append(self.tag)

        outer = Tracked("outer")
        outer_ref = weakref.ref(outer)
        inner_refs = []

        def make_items(prefix):
            items = [Tracked(f"{prefix}{i}") for i in range(3)]
            inner_refs.extend(weakref.ref(x) for x in items)
            return items

        def f():
            k = outer
            res = [
                [
                    k
                    for k in make_items("in")
                ]
                for k in make_items("out")
            ]
            return k

        status, k_out, err = _run_jump(f, 4, 9, nth=2)
        self.assertEqual(status, "ok", err)
        self.assertIs(k_out, outer)
        del k_out
        support.gc_collect()
        # Outer object must still be alive; abandoned comprehension items must
        # have been cleanly released.
        self.assertIsNotNone(outer_ref())
        self.assertNotIn("outer", finalized)
        self.assertTrue(all(r() is None for r in inner_refs))

        del outer
        support.gc_collect()
        self.assertIsNone(outer_ref())
        self.assertIn("outer", finalized)

    def test_code_teardown_with_and_without_scopes(self):
        """Repeatedly compile, execute, and destroy code objects both with and
        without SaveLocal scopes to verify clean _PyCodeIR / _PyCodeExec teardown."""
        for i in range(40):
            ns = {}
            exec(
                f"def no_scope(x):\n    return x + {i}\n"
                f"def with_scope(n):\n"
                f"    a = [k for k in range(n)]\n"
                f"    b = [[k for k in range(2)] for k in range(n)]\n"
                f"    return len(a) + len(b)\n",
                ns,
            )
            self.assertEqual(ns["no_scope"](5), 5 + i)
            self.assertEqual(ns["with_scope"](3), 6)
            del ns
        gc.collect()


if __name__ == "__main__":
    unittest.main()
