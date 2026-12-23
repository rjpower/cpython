"""Tests for Track 56A: Shared IR Provenance (JitLocTable/JitLocCursor),
Shared IR Rewriter (JitIRCopy/JitBoundaryOps/CompactInPlace/Split), and
Unified Native Code-to-Source Annotations (target/annot.c) in Trace-JIT.
"""

import json
import os
import subprocess
import sys
import textwrap
import unittest

from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")


def _run_py(code, extra_env=None):
    env = os.environ.copy()
    env.pop("PYTHON_JIT_ANNOTATE", None)
    env.pop("PYTHON_TRACE_DUMP", None)
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        env=env,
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
    hasattr(_testinternalcapi, "jit_test_loc_table"),
    "Trace-JIT / shared IR provenance hooks unavailable",
)
class TestSharedIRLocAndRewrite(unittest.TestCase):
    def test_loc_table_beyond_old_bitpack_limits(self):
        def caller(x):
            return x + 1

        def callee(y):
            return y * 2

        res = _testinternalcapi.jit_test_loc_table(caller.__code__, callee.__code__)
        # 3000 distinct entries + sentinel 0 => 3001 entries (> old 2048 ceiling)
        self.assertEqual(res["high_n"], 3001)
        self.assertGreater(res["caller_id"], 0)
        self.assertGreater(res["callee_id"], res["caller_id"])
        self.assertGreater(res["hoisted_id"], res["callee_id"])

    def test_ir_copy_boundary_compact_and_split(self):
        def sample(a, b):
            return a + b

        res = _testinternalcapi.jit_test_ir_rewrite(sample.__code__)
        self.assertTrue(res["ok"])
        self.assertEqual(res["copy_nins"], 3)
        self.assertEqual(res["compact_nins"], 4)

    def test_trace_locs_survive_all_passes_and_inline_chains(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def leaf(v):
                return (v + 3) * 2

            def mid(v):
                return leaf(v) - 1

            def outer_loop(n):
                acc = 0
                for i in range(n):
                    acc += mid(i)
                return acc

            t.trace_configure(5, 0)
            res = outer_loop(30)
            info = t.trace_compile_locs(True)
            assert res == sum(((i + 3) * 2 - 1) for i in range(30)), res
            assert info is not None and info["why"] == "", info
            # Every single surviving IR instruction must carry a valid non-zero JitLocId.
            locs = info["locs"]
            assert len(locs) > 0
            for row in locs:
                op, loc_id, kind, cw, aux, cname, parent, flags = row
                assert loc_id > 0, f"missing loc on {row}"
                assert parent < loc_id, f"non-acyclic parent on {row}"
            cnames = {row[5] for row in locs}
            # Inlined callee entries must carry non-zero parent pointing to caller.
            inlined_rows = [row for row in locs if row[6] > 0]
            print(json.dumps({
                "nlocs": info["nlocs"],
                "ncodes": info["ncodes"],
                "nins": len(locs),
                "cnames": sorted(cnames),
                "ninlined_rows": len(inlined_rows),
                "has_arrow": " <- " in info["ir_text"],
            }))
            """,
            extra_env={"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
        )
        data = json.loads(out.strip())
        self.assertGreater(data["nlocs"], 1)
        self.assertGreaterEqual(data["ncodes"], 3)
        self.assertGreater(data["ninlined_rows"], 0)
        self.assertTrue(data["has_arrow"])
        self.assertTrue(any("outer_loop" in c for c in data["cnames"]))
        self.assertTrue(any("mid" in c for c in data["cnames"]))
        self.assertTrue(any("leaf" in c for c in data["cnames"]))

    def test_trace_unroll_marks_cloned_locs(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def tight_fsum(n):
                s = 0.0
                x = 0.25
                for i in range(n):
                    s += x
                return s

            t.trace_configure(5, 0)
            res = tight_fsum(40)
            info = t.trace_compile_locs(False)
            assert res == 10.0, res
            assert info is not None and info["why"] == "", info
            cloned = [row for row in info["locs"] if (row[7] & 2) != 0]
            print(json.dumps({
                "nins": len(info["locs"]),
                "ncloned": len(cloned),
                "has_cloned_tag": "+cloned" in info["ir_text"],
            }))
            """,
            extra_env={"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
        )
        data = json.loads(out.strip())
        self.assertGreater(data["nins"], 0)
        # Tight range-sum loop unrolls 2x or 4x, tagging cloned iterations.
        self.assertGreater(data["ncloned"], 0)
        self.assertTrue(data["has_cloned_tag"])


@unittest.skipUnless(
    hasattr(_testinternalcapi, "trace_unit_annotations"),
    "Trace-JIT annotation hook unavailable",
)
class TestTraceNativeAnnotations(unittest.TestCase):
    def test_trace_annotations_disabled_by_default(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def hot_loop(n):
                total = 0
                for i in range(n):
                    total += i * 2 + 1
                return total

            t.trace_configure(5, 0)
            assert hot_loop(50) == sum(i * 2 + 1 for i in range(50))
            ann = t.trace_unit_annotations(hot_loop.__code__)
            print(json.dumps({"ann_is_none": ann is None}))
            """,
            extra_env={"PYTHON_JIT": "always", "PYTHON_TRACE": "always"},
        )
        data = json.loads(out.strip())
        self.assertTrue(data["ann_is_none"])

    def test_trace_annotations_exact_lines_and_inline_stack(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def helper(x):
                y = x * 3
                return y + 7

            def traced_caller(n):
                acc = 0
                for i in range(n):
                    acc += helper(i)
                return acc

            t.trace_configure(5, 0)
            res = traced_caller(60)
            assert res == sum(i * 3 + 7 for i in range(60)), res
            ann = t.trace_unit_annotations(traced_caller.__code__)
            assert ann is not None, "expected trace annotations when PYTHON_JIT_ANNOTATE=1"
            assert ann["tier"] == "trace", ann["tier"]
            assert ann["hot_bytes"] > 0
            assert len(ann["spans"]) > 0

            helper_start = helper.__code__.co_firstlineno
            caller_start = traced_caller.__code__.co_firstlineno
            helper_lines = set()
            caller_lines = set()
            inline_stacks = []

            for sp in ann["spans"]:
                assert sp["off_end"] > sp["off_start"], sp
                if not sp["is_cold"]:
                    assert sp["off_end"] <= ann["hot_bytes"], sp
                else:
                    assert sp["off_end"] <= ann["cold_bytes"], sp
                st = sp["stack"]
                if len(st) >= 2:
                    inline_stacks.append(st)
                    inner_qn, inner_fn, inner_ln, inner_cw, inner_kind = st[0]
                    outer_qn, outer_fn, outer_ln, outer_cw, outer_kind = st[1]
                    if "helper" in inner_qn and "traced_caller" in outer_qn:
                        if inner_ln > 0:
                            helper_lines.add(inner_ln)
                        if outer_ln > 0:
                            caller_lines.add(outer_ln)
                elif len(st) == 1:
                    qn, fn, ln, cw, kind = st[0]
                    if "traced_caller" in qn and kind == "body" and ln > 0:
                        caller_lines.add(ln)

            print(json.dumps({
                "nspans": len(ann["spans"]),
                "ninlined": len(inline_stacks),
                "helper_start": helper_start,
                "caller_start": caller_start,
                "helper_lines": sorted(helper_lines),
                "caller_lines": sorted(caller_lines),
            }))
            """,
            extra_env={
                "PYTHON_JIT": "always",
                "PYTHON_TRACE": "always",
                "PYTHON_JIT_ANNOTATE": "1",
            },
        )
        data = json.loads(out.strip())
        self.assertGreater(data["nspans"], 0)
        self.assertGreater(data["ninlined"], 0)
        # helper body spans lines [helper_start + 1, helper_start + 2]
        self.assertTrue(
            any(
                data["helper_start"] <= ln <= data["helper_start"] + 3
                for ln in data["helper_lines"]
            ),
            f"helper lines {data['helper_lines']} not near {data['helper_start']}",
        )
        # traced_caller loop body spans lines [caller_start + 2, caller_start + 3]
        self.assertTrue(
            any(
                data["caller_start"] <= ln <= data["caller_start"] + 4
                for ln in data["caller_lines"]
            ),
            f"caller lines {data['caller_lines']} not near {data['caller_start']}",
        )

    def test_trace_annotations_nested_two_level_inline(self):
        out = _run_py(
            """
            import json
            import _testinternalcapi as t

            def inner2(v):
                return v + 11

            def inner1(v):
                return inner2(v) * 2

            def outer_nested(n):
                s = 0
                for i in range(n):
                    s += inner1(i)
                return s

            t.trace_configure(5, 0)
            assert outer_nested(60) == sum((i + 11) * 2 for i in range(60))
            ann = t.trace_unit_annotations(outer_nested.__code__)
            assert ann is not None
            deep_stacks = [
                [frame[0] for frame in sp["stack"]]
                for sp in ann["spans"]
                if len(sp["stack"]) >= 3
            ]
            print(json.dumps({"deep_stacks": deep_stacks[:5]}))
            """,
            extra_env={
                "PYTHON_JIT": "always",
                "PYTHON_TRACE": "always",
                "PYTHON_JIT_ANNOTATE": "1",
            },
        )
        data = json.loads(out.strip())
        self.assertTrue(
            any(
                "inner2" in st[0] and "inner1" in st[1] and "outer_nested" in st[2]
                for st in data["deep_stacks"]
            ),
            f"expected 3-frame inline stack [inner2, inner1, outer_nested], got {data['deep_stacks']}",
        )


if __name__ == "__main__":
    unittest.main()
