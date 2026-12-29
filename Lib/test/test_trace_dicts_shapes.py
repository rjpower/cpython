"""Tests for dict lookups, polymorphic shapes, and AttrWrite tracing (Unit D8)."""

import os
import subprocess
import sys
import textwrap
import unittest

from test.support import Py_SHAPES, cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")


def run_trace_dump(body):
    """Run body under PYTHON_JIT=on PYTHON_TRACE=on -X trace_dump and return (stdout, stderr)."""
    code = textwrap.dedent(body)
    env = os.environ.copy()
    env["PYTHON_JIT"] = "on"
    env["PYTHON_JIT_WARMUP"] = "512"
    env["PYTHON_TRACE"] = "on"
    proc = subprocess.run(
        [sys.executable, "-S", "-X", "trace_dump", "-c", code],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"child exited {proc.returncode}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


def compiled_traces(stderr, func_name):
    """Extract compiled trace text blocks whose root code is func_name."""
    traces = []
    lines = stderr.splitlines()
    i = 0
    while i < len(lines):
        if lines[i] == "pytrace-log 1":
            log_lines = []
            i += 1
            while i < len(lines) and lines[i].startswith(("status ", "code ", "e ")):
                log_lines.append(lines[i])
                i += 1
            is_root = any(
                line.startswith("code c0 ") and f" {func_name} " in line
                for line in log_lines
            )
            if is_root and i < len(lines) and lines[i].startswith("pytrace-trace 1"):
                trace_lines = list(log_lines)
                trace_lines.append(lines[i])
                i += 1
                while i < len(lines) and not lines[i].startswith(("pytrace-log ", "side ")):
                    trace_lines.append(lines[i])
                    i += 1
                traces.append("\n".join(trace_lines))
        else:
            i += 1
    return traces


@cpython_only
class DictLookupTraceTests(unittest.TestCase):

    def test_string_key_combined_dict_no_flush_no_reentry(self):
        out, err = run_trace_dump("""\
            def loop(d, n):
                s = 0
                for i in range(n):
                    s += d["alpha"] + d["beta"]
                return s

            d = {"alpha": 3, "beta": 7, "gamma": 11}
            for _ in range(50):
                assert loop(d, 200) == 2000
            print("OK")
        """)
        self.assertEqual(out.strip(), "OK")
        traces = compiled_traces(err, "loop")
        self.assertTrue(traces, f"expected compiled trace for loop:\n{err}")
        tr = traces[0]
        self.assertIn("py.GetItem.Dict", tr)
        self.assertIn("obj.DictFirstProbe", tr)
        self.assertNotIn("trace.Flush", tr)
        self.assertNotIn("obj.Subscript", tr)

    def test_string_key_split_dict_and_unhashed_keys(self):
        out, err = run_trace_dump("""\
            class Box:
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            def loop_split(d, n):
                s = 0
                for i in range(n):
                    s += d["a"] + d["b"]
                return s

            def loop_dynamic_keys(d, keys):
                s = 0
                for k in keys:
                    s += d[k]
                return s

            b = Box(4, 9)
            sd = b.__dict__  # split unicode dict
            for _ in range(50):
                assert loop_split(sd, 200) == 2600

            # Freshly constructed unhashed str keys (hash == -1 on first lookup)
            base = {f"k_{i}": i for i in range(64)}
            for _ in range(40):
                fresh_keys = ["".join(["k", "_", str(i % 64)]) for i in range(128)]
                assert loop_dynamic_keys(base, fresh_keys) == sum(i % 64 for i in range(128))
            print("OK")
        """)
        self.assertEqual(out.strip(), "OK")
        for fn in ("loop_split", "loop_dynamic_keys"):
            traces = compiled_traces(err, fn)
            self.assertTrue(traces, f"expected compiled trace for {fn}:\n{err}")
            tr = traces[0]
            self.assertIn("py.GetItem.Dict", tr)
            self.assertIn("obj.DictFirstProbe", tr)
            self.assertNotIn("trace.Flush", tr)
            self.assertNotIn("obj.Subscript", tr)

    def test_general_dict_int_and_str_collisions_and_subclasses(self):
        out, err = run_trace_dump("""\
            def loop_int(d, keys):
                s = 0
                for k in keys:
                    s += d[k]
                return s

            def loop_str(d, keys):
                s = 0
                for k in keys:
                    s += d[k]
                return s

            # Mixed int + str keys -> DICT_KEYS_GENERAL
            gd = {i: i * 2 for i in range(100)}
            for i in range(50):
                gd[f"s{i}"] = i * 3

            int_keys = [i % 100 for i in range(200)]
            for _ in range(50):
                assert loop_int(gd, int_keys) == sum((i % 100) * 2 for i in range(200))

            str_keys = [f"s{i % 50}" for i in range(200)]
            for _ in range(50):
                assert loop_str(gd, str_keys) == sum((i % 50) * 3 for i in range(200))

            # Inlined helper doing `if k in memo: return memo[k]` (regression check for deepcopy_memo)
            def lookup_inlined(k, memo):
                if k in memo:
                    return memo[k]
                return 0

            def outer_memo(items, memo):
                s = 0
                for x in items:
                    s += lookup_inlined(x, memo)
                return s

            for _ in range(50):
                assert outer_memo(int_keys, gd) == sum((i % 100) * 2 for i in range(200))

            # Exact Python semantics: 1 == 1.0 == True, str subclass, __missing__, KeyError
            class MyStr(str):
                def __eq__(self, other):
                    return super().__eq__(other)
                def __hash__(self):
                    return super().__hash__()

            class DefaultMissing(dict):
                def __missing__(self, key):
                    return 999

            d_eq = {1.0: "float_one", MyStr("hi"): "sub_str"}
            assert loop_int({1: 10, 2: 20}, [1.0, True, 2]) == 40
            assert d_eq[1] == "float_one"
            assert d_eq["hi"] == "sub_str"

            dm = DefaultMissing(a=1)
            assert loop_str(dm, ["a", "missing"] * 50) == 50 * 1000

            try:
                loop_str({"a": 1}, ["a", "a", "missing"])
            except KeyError:
                pass
            else:
                raise AssertionError("expected KeyError")

            # Dict mutation inside loop (resizing + value replacement + refcounting)
            class Val:
                def __init__(self, v):
                    self.v = v

            def mutate_loop(d, n):
                total = 0
                for i in range(n):
                    d[f"dyn_{i}"] = Val(i)
                    total += d["anchor"].v
                    if i == n // 2:
                        d["anchor"] = Val(10)
                return total

            md = {"anchor": Val(1)}
            got = mutate_loop(md, 200)
            assert got == 101 * 1 + 99 * 10, got
            print("OK")
        """)
        self.assertEqual(out.strip(), "OK")
        for fn in ("loop_int", "loop_str"):
            traces = compiled_traces(err, fn)
            self.assertTrue(traces, f"expected compiled trace for {fn}:\n{err}")
            tr = traces[0]
            self.assertIn("obj.DictFirstProbe", tr)
            self.assertNotIn("trace.Flush", tr)
            self.assertNotIn("obj.Subscript", tr)

        memo_traces = compiled_traces(err, "outer_memo")
        self.assertTrue(memo_traces, f"expected compiled trace for outer_memo:\n{err}")
        memo_tr = memo_traces[0]
        self.assertIn("py.GetItem.Dict", memo_tr)
        self.assertIn("obj.DictFirstProbe", memo_tr)
        self.assertNotIn("obj.Subscript", memo_tr)
        getitem_lines = [line for line in memo_tr.splitlines() if "py.GetItem.Dict:" in line]
        self.assertTrue(getitem_lines)
        for line in getitem_lines:
            self.assertNotIn("trace.Flush", line)


@cpython_only
class ShapesAndAttrWriteTraceTests(unittest.TestCase):

    def test_templates_are_traceable(self):
        for arm in ("AttrWrite.Instance", "AttrWrite.Hint", "GetAttr.PolyInstance", "GetItem.Dict"):
            info = _testinternalcapi.trace_template_info(arm)
            self.assertEqual(info["reason"], "", f"{arm} not traceable: {info}")

    def test_attrwrite_instance_replace_and_add_in_trace(self):
        out, err = run_trace_dump("""\
            import _testinternalcapi
            _testinternalcapi.trace_configure(10, 10)
            class Node:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.y = 1

            def write_replace(items):
                idx = 0
                for o in items:
                    o.x = idx
                    idx += 1
                return sum(o.x for o in items)

            def write_add(items):
                idx = 0
                for o in items:
                    o.tag = idx
                    idx += 1
                return sum(o.tag for o in items)

            objs = [Node(0, i % 2 == 0) for i in range(200)]
            for _ in range(50):
                assert write_replace(objs) == sum(range(200))

            # Pre-seed shape transitions for both shapes
            seed0, seed1 = Node(0, False), Node(0, True)
            seed0.tag = -1
            seed1.tag = -1
            for _ in range(40):
                fresh = [Node(0, i % 2 == 0) for i in range(120)]
                assert write_add(fresh) == sum(range(120))
            assert list(vars(fresh[0])) == ["x", "y", "tag"]
            assert list(vars(fresh[1])) == ["x", "tag"]
            print("OK")
        """)
        self.assertEqual(out.strip(), "OK")
        for fn in ("write_replace", "write_add"):
            traces = compiled_traces(err, fn)
            self.assertTrue(traces, f"expected compiled trace for {fn}:\n{err}")
            tr = traces[0]
            self.assertIn("py.AttrWrite.Instance", tr)
            self.assertNotIn("trace.Flush", tr)

    def test_attrwrite_hint_split_and_combined_in_trace(self):
        out, err = run_trace_dump("""\
            import _testinternalcapi
            _testinternalcapi.trace_configure(10, 10)
            class Rec:
                def __init__(self, v):
                    self.v = v

            def write_v_comb(items):
                idx = 0
                for o in items:
                    o.v = idx
                    idx += 1
                return sum(o.v for o in items)

            def write_v_split(items):
                idx = 0
                for o in items:
                    o.v = idx
                    idx += 1
                return sum(o.v for o in items)

            comb = []
            for i in range(200):
                r = Rec(0)
                r.__dict__ = {"v": 0, "extra": i}
                comb.append(r)

            for _ in range(50):
                assert write_v_comb(comb) == sum(range(200))

            split_objs = []
            for i in range(200):
                r = Rec(0)
                _ = r.__dict__
                split_objs.append(r)

            for _ in range(50):
                assert write_v_split(split_objs) == sum(range(200))
            print("OK")
        """)
        self.assertEqual(out.strip(), "OK")
        for fn in ("write_v_comb", "write_v_split"):
            traces = compiled_traces(err, fn)
            self.assertTrue(traces, f"expected compiled trace for {fn}:\n{err}")
            tr = traces[0]
            self.assertIn("py.AttrWrite.Hint", tr)
            self.assertNotIn("trace.Flush", tr)

    @unittest.skipUnless(Py_SHAPES, "requires --with-shapes")
    def test_same_type_and_poly_multi_shape_getattr_in_trace(self):
        out, err = run_trace_dump("""\
            class Person:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.y = 1

            class Other:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.z = 2

            def sum_same_type(items):
                s = 0
                for o in items:
                    s += o.x
                return s

            def sum_multi_type(items):
                s = 0
                for o in items:
                    s += o.x
                return s

            p1, p2 = Person(1, False), Person(2, True)
            o1, o2 = Other(3, False), Other(4, True)

            same_items = [p1, p2] * 100
            for _ in range(50):
                assert sum_same_type(same_items) == 300

            poly_items = [p1, o1, p2, o2] * 60
            for _ in range(50):
                assert sum_multi_type(poly_items) == 600
            print("OK")
        """)
        self.assertEqual(out.strip(), "OK")
        t1 = compiled_traces(err, "sum_same_type")
        self.assertTrue(t1, f"expected compiled trace for sum_same_type:\n{err}")
        self.assertIn("py.GetAttr.Instance", t1[0])
        self.assertNotIn("py.GetAttr.Generic", t1[0])
        self.assertNotIn("trace.Flush", t1[0])

        t2 = compiled_traces(err, "sum_multi_type")
        self.assertTrue(t2, f"expected compiled trace for sum_multi_type:\n{err}")
        self.assertIn("py.GetAttr.PolyInstance", t2[0])
        self.assertNotIn("py.GetAttr.Generic", t2[0])
        self.assertNotIn("trace.Flush", t2[0])


if __name__ == "__main__":
    unittest.main()
