"""Regression tests for side-trace annotations, zip(strict=True) exhaustion
finalizers, register-CFG store elimination, ROP operand retirement order,
trace virtual-frame callee retirement, trace enumerate result synchronization,
and trace sink re-anchor safety.
"""

import gc
import json
import os
import subprocess
import sys
import textwrap
import unittest

from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")


def _run_py(code, extra_env=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PYTHON")}
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        [sys.executable, "-s", "-P", "-c", textwrap.dedent(code)],
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout


@unittest.skipUnless(
    hasattr(_testinternalcapi, "trace_unit_annotations"),
    "Trace-JIT annotation hook unavailable",
)
class SideTraceAnnotationTests(unittest.TestCase):
    def test_side_trace_inside_larger_inlined_callee_annotates_without_abort(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def big_callee(x):
                a = x + 1; b = a + 2; c = b + 3; d = c + 4; e = d + 5
                f = e + 6; g = f + 7; h = g + 8; i = h + 9; j = i + 10
                k = j + 11; l = k + 12; m = l + 13; n = m + 14
                # Trigger the side trace near the end of small_loop(6000) so it
                # compiles and runs ~160 linked iterations without hitting the
                # 256-exit materializing-exit thrash retirement window (L6).
                if x > 5800:
                    return n + 100
                return n + 1

            def small_loop(n):
                s = 0
                for i in range(n):
                    s += big_callee(i)
                return s

            res = small_loop(6000)
            ann = t.trace_unit_annotations(small_loop.__code__)
            assert ann is not None, "expected trace annotations with PYTHON_JIT_ANNOTATE=1"
            big_lines = set()
            loop_lines = set()
            for sp in ann["spans"]:
                for qn, fn, ln, cw, kind in sp["stack"]:
                    if "big_callee" in qn and ln > 0:
                        big_lines.add(ln)
                    if "small_loop" in qn and ln > 0:
                        loop_lines.add(ln)
            print(json.dumps({
                "res": res,
                "nspans": len(ann["spans"]),
                "big_first": big_callee.__code__.co_firstlineno,
                "big_lines": sorted(big_lines),
                "loop_first": small_loop.__code__.co_firstlineno,
                "loop_lines": sorted(loop_lines),
            }))
            """,
            extra_env={
                "PYTHON_JIT": "on",
                "PYTHON_JIT_WARMUP": "512",
                "PYTHON_TRACE": "on",
                "PYTHON_JIT_ANNOTATE": "1",
            },
        )
        data = json.loads(out.strip())
        self.assertEqual(data["res"], 18652701)
        self.assertGreater(data["nspans"], 0)
        self.assertTrue(
            any(
                data["big_first"] <= ln <= data["big_first"] + 8
                for ln in data["big_lines"]
            ),
            f"big_callee lines {data['big_lines']} not near {data['big_first']}",
        )
        self.assertTrue(
            any(
                data["loop_first"] <= ln <= data["loop_first"] + 5
                for ln in data["loop_lines"]
            ),
            f"small_loop lines {data['loop_lines']} not near {data['loop_first']}",
        )

    def test_nested_inlined_side_trace_annotation(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def leaf(x):
                a = x + 1; b = a + 2; c = b + 3; d = c + 4
                e = d + 5; f = e + 6; g = f + 7; h = g + 8
                if x > 1000:
                    return h + 50
                return h + 1

            def mid(x):
                return leaf(x) + 2

            def outer(n):
                acc = 0
                for i in range(n):
                    acc += mid(i)
                return acc

            res = outer(3000)
            ann = t.trace_unit_annotations(outer.__code__)
            assert ann is not None
            names = {
                qn
                for sp in ann["spans"]
                for qn, fn, ln, cw, kind in sp["stack"]
            }
            print(json.dumps({"res": res, "names": sorted(names)}))
            """,
            extra_env={
                "PYTHON_JIT": "on",
                "PYTHON_JIT_WARMUP": "512",
                "PYTHON_TRACE": "on",
                "PYTHON_JIT_ANNOTATE": "1",
            },
        )
        data = json.loads(out.strip())
        expected = sum(
            (i + 36 + (50 if i > 1000 else 1) + 2) for i in range(3000)
        )
        self.assertEqual(data["res"], expected)
        self.assertTrue(any("leaf" in n for n in data["names"]), data["names"])
        self.assertTrue(any("outer" in n for n in data["names"]), data["names"])


class ZipStrictExhaustionFinalizerTests(unittest.TestCase):
    def test_element_del_clears_second_list_raises_stopiteration(self):
        for _ in range(50):
            log = []

            class ClearOnDel:
                def __init__(self, tag, target):
                    self.tag = tag
                    self.target = target

                def __del__(self):
                    log.append(self.tag)
                    if self.target is not None:
                        self.target.clear()

            ys = [10, 20, 30]
            z = zip(
                [ClearOnDel("x0", ys), ClearOnDel("x1", None)],
                ys,
                strict=True,
            )
            self.assertEqual(len(next(z)), 2)
            self.assertEqual(len(next(z)), 2)
            with self.assertRaises(StopIteration):
                next(z)
            del z
            self.assertEqual(log, ["x0", "x1"])

    def test_list_subclass_del_clears_second_list_raises_stopiteration(self):
        for _ in range(50):
            log = []
            ys = [10, 20]

            class MutList(list):
                def __del__(self):
                    log.append("list_del")
                    ys.clear()

            z = zip(MutList([1]), ys, strict=True)
            self.assertEqual(next(z), (1, 10))
            with self.assertRaises(StopIteration):
                next(z)
            self.assertEqual(log, ["list_del"])
            del z

    def test_three_way_cascading_exhaustion_del(self):
        for _ in range(50):
            log = []
            zs = [100, 200]

            class ClearOnDel:
                def __init__(self, tag, target):
                    self.tag = tag
                    self.target = target

                def __del__(self):
                    log.append(self.tag)
                    if self.target is not None:
                        self.target.clear()

            xs = [1]
            z = zip(xs, [ClearOnDel("y0", zs), ClearOnDel("y1", None)], zs, strict=True)
            self.assertEqual(next(z)[0], 1)
            with self.assertRaises(ValueError):
                next(z)
            del z
            self.assertEqual(log, ["y1", "y0"])

            log.clear()
            zs2 = [100, 200, 300]
            z2 = zip(
                [1, 2],
                [ClearOnDel("a0", zs2), ClearOnDel("a1", None)],
                zs2,
                strict=True,
            )
            self.assertEqual(next(z2)[0], 1)
            self.assertEqual(next(z2)[0], 2)
            with self.assertRaises(StopIteration):
                next(z2)
            del z2
            self.assertEqual(log, ["a0", "a1"])

    def test_strict_mismatch_still_raises_valueerror(self):
        log = []

        class NoteOnDel:
            def __del__(self):
                log.append("del")

        ys = [10, 20]
        z = zip([NoteOnDel()], ys, strict=True)
        next(z)
        with self.assertRaises(ValueError):
            next(z)
        del z
        self.assertEqual(log, ["del"])


class StoreElimAndRopRetireOrderTests(unittest.TestCase):
    def test_store_elim_does_not_publish_before_temp_list_del(self):
        seen = []

        class A:
            def __del__(self):
                f = sys._getframe(1)
                seen.append(f.f_locals.get("r"))

        def f():
            r = "old"
            r = len([A()])
            return r

        for _ in range(400):
            seen.clear()
            res = f()
            self.assertEqual(res, 1)
            self.assertEqual(seen, ["old"])

    def test_compare_contains_and_init_operand_destructor_dst_visibility(self):
        log = []

        class Tok:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                d = f.f_locals.get("dst", "NONE")
                val = (
                    d.tag
                    if isinstance(d, Tok)
                    else (type(d).__name__ if not isinstance(d, (int, bool)) else d)
                )
                log.append((self.tag, val))

            def __lt__(self, other):
                return True

            def __contains__(self, item):
                return True

        class Pt:
            __slots__ = ("x",)

            def __init__(self, a):
                self.x = 1

        def run():
            log.clear()
            dst = Tok("old")
            dst = Tok("lhs") < Tok("rhs")
            r_lt = tuple(log)

            log.clear()
            dst = Tok("old")
            dst = Tok("item") in Tok("ctr")
            r_in = tuple(log)

            log.clear()
            dst = -1
            dst = Pt(Tok("init_arg"))
            r_init = tuple(log)
            return (r_lt, r_in, r_init)

        expected = (
            (("rhs", "old"), ("lhs", "old"), ("old", True)),
            (("ctr", "old"), ("item", "old"), ("old", True)),
            (("init_arg", -1),),
        )
        for _ in range(400):
            self.assertEqual(run(), expected)

    def test_getitem_and_binary_rop_specialized_arms_retire_order(self):
        code = """
            import json, sys

            log = []

            class Tok:
                def __init__(self, tag):
                    self.tag = tag

                def __del__(self):
                    f = sys._getframe(1)
                    d = f.f_locals.get("dst", "NONE")
                    log.append((self.tag, d.tag if isinstance(d, Tok) else d))

                def __getitem__(self, key):
                    return 42

                def __add__(self, other):
                    return 42

                def __sub__(self, other):
                    return 42

                def __mul__(self, other):
                    return 42

            def check(op):
                seen = set()
                for _ in range(400):
                    log.clear()
                    dst = Tok("old_dst")
                    if op == "gi":
                        dst = Tok("ctr")[Tok("key")]
                    elif op == "add":
                        dst = Tok("lhs") + Tok("rhs")
                    elif op == "sub":
                        dst = Tok("lhs") - Tok("rhs")
                    else:
                        dst = Tok("lhs") * Tok("rhs")
                    seen.add((dst, tuple(log)))
                return sorted(seen)

            print(json.dumps({
                "gi": check("gi"),
                "add": check("add"),
                "sub": check("sub"),
                "mul": check("mul"),
            }))
        """
        exp_gi = [[42, [["key", "old_dst"], ["ctr", "old_dst"], ["old_dst", 42]]]]
        exp_bin = [[42, [["rhs", "old_dst"], ["lhs", "old_dst"], ["old_dst", 42]]]]
        for env in (
            {"PYTHON_JIT": "off", "PYTHON_TRACE": "off"},
            {"PYTHON_JIT": "off", "PYTHON_TRACE": "always"},
        ):
            data = json.loads(_run_py(code, extra_env=env).strip())
            self.assertEqual(data["gi"], exp_gi, env)
            self.assertEqual(data["add"], exp_bin, env)
            self.assertEqual(data["sub"], exp_bin, env)
            self.assertEqual(data["mul"], exp_bin, env)


class TraceVFrameRetireFuncTests(unittest.TestCase):
    def test_dying_closure_del_sees_old_caller_local(self):
        def read_x():
            f = sys._getframe(1)
            while f is not None:
                if f.f_code.co_name == "hot_loop":
                    return f.f_locals.get("x", "<missing>")
                f = f.f_back
            return "<no-frame>"

        class Tok:
            def __init__(self, log):
                self.log = log

            def __del__(self):
                self.log.append(read_x())

        def make_zero_local_fn(log):
            t = Tok(log)
            return lambda: (t if False else 73)

        def hot_loop(log):
            acc = 0
            for _ in range(3500):
                x = "old"
                x = make_zero_local_fn(log)()
                acc += x
            return acc

        log = []
        total = hot_loop(log)
        self.assertEqual(total, 3500 * 73)
        self.assertEqual(len(log), 3500)
        self.assertEqual(log.count("old"), 3500)
        self.assertEqual(log.count(73), 0)

    @unittest.skipUnless(
        hasattr(_testinternalcapi, "trace_compile_locs"),
        "Trace-JIT compile inspection unavailable",
    )
    def test_module_global_callee_stays_virtual(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def add_one(v):
                return v + 1

            def hot(n):
                s = 0
                for i in range(n):
                    s += add_one(i)
                return s

            t.trace_configure(5, 0)
            res = hot(40)
            info = t.trace_compile_locs(True)
            assert res == sum(i + 1 for i in range(40)), res
            assert info is not None and info["why"] == "", info
            print(json.dumps({
                "has_materialize": "frame.Materialize" in info["ir_text"],
            }))
            """,
            extra_env={"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
        )
        data = json.loads(out.strip())
        self.assertFalse(data["has_materialize"])


class TraceEnumerateResultSyncTests(unittest.TestCase):
    def test_gc_get_referents_matches_last_yielded_pair_after_break(self):
        def hot(it, stop):
            last = None
            for i, x in it:
                last = (i, x)
                if i == stop:
                    break
            return last

        xs = [None] * 200
        it = enumerate(xs)
        last = hot(it, 50)
        refs = [r for r in gc.get_referents(it) if isinstance(r, tuple)]
        self.assertEqual(last, (50, None))
        self.assertEqual(refs, [(50, None)])

        ys = list(range(4000))
        it_big = enumerate(ys)
        last_big = hot(it_big, 3200)
        refs_big = [r for r in gc.get_referents(it_big) if isinstance(r, tuple)]
        self.assertEqual(last_big, (3200, 3200))
        self.assertEqual(refs_big, [(3200, 3200)])

    def test_saved_enumerate_pair_is_not_clobbered_by_traced_loop(self):
        def hot(it, stop):
            for i, x in it:
                if i == stop:
                    break
            return i

        xs = [None] * 200
        it = enumerate(xs)
        saved = next(it)
        self.assertEqual(saved, (0, None))
        res = hot(it, 50)
        self.assertEqual(res, 50)
        self.assertEqual(saved, (0, None))
        refs = [r for r in gc.get_referents(it) if isinstance(r, tuple)]
        self.assertEqual(refs, [(0, None)])

    def test_unescaped_temp_enumerate_loop_correctness(self):
        def sum_weighted(xs):
            s = 0
            for i, x in enumerate(xs):
                s += i * x
            return s

        xs = list(range(500))
        expected = sum(i * x for i, x in enumerate(xs))
        for _ in range(10):
            self.assertEqual(sum_weighted(xs), expected)


class TraceSinkReanchorHardeningTests(unittest.TestCase):
    def test_overlapping_short_lived_allocations_with_guarded_exits(self):
        destroyed = []

        class Box:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

            def __del__(self):
                destroyed.append(self.v)

        def loop_nested(n):
            acc = 0
            for i in range(n):
                a = Box(i)
                b = Box(i + 1)
                pair = (a.v, b.v)
                if i % 37 == 0:
                    acc += pair[0] + pair[1]
                else:
                    acc += pair[0]
            return acc

        res = loop_nested(500)
        expected = sum((2 * i + 1) if i % 37 == 0 else i for i in range(500))
        self.assertEqual(res, expected)
        self.assertEqual(len(destroyed), 1000)


if __name__ == "__main__":
    unittest.main()
