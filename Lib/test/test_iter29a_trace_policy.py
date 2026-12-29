"""Tests for Track 29A: Trace Policy Tuning & +Tr/-Tr Parity.

Covers:
1. Selective Method-JIT virtual iterators under default PYTHON_TRACE=on:
   - zip(a, b), zip(s[:-1], s[1:]), enumerate(zip(s[:-1], s[1:])), and
     s[start:stop] use zero-alloc JIT-M virtual iterators (no OSR trace site).
   - Plain enumerate(seq) remains eligible for JIT-T's inline Enumerate.index
     lowering under default PYTHON_TRACE=on.
   - Under PYTHON_TRACE=always, virtual iterators defer so every loop stays
     traceable.
2. First-observation blacklisting of dynamic inner-loop unroll declines
   (_PyTrace_ABORT_DECLINED from ForbidInnerLoopUnroll) without blocking outer
   loops whose inner loop runs <= 1 iteration.
3. Pre-admission max_loop_words (128) gate rejecting mega-body loops while
   preserving compact hot loops and 1-side-trace loops (mako pattern).
4. Early-thrash retirement (32 / 64 / 128 unlinked exit windows) retiring
   unprofitable loops promptly under default heat gating.
5. Immediate unit-publish blacklisting for 2D buffer Tier-2 loops
   (_PyJIT_OSR_LOOP_OPT_BUFFER).
"""

import ast
import textwrap
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_entries"):
    raise unittest.SkipTest("tracing is compiled out")


def run_child(body, *, jit="on", trace="on", extra_args=()):
    script = "import _testinternalcapi as t\n" + textwrap.dedent(body)
    res = script_helper.assert_python_ok(
        *extra_args, "-c", script,
        PYTHON_JIT=jit, PYTHON_TRACE=trace, __isolated=False,
    )
    out = res.out.decode().strip().splitlines()
    err = res.err.decode()
    return ast.literal_eval(out[-1]), err


@cpython_only
class VirtualIterTraceParityTests(unittest.TestCase):

    def test_zip_adj_zip_slice_virtualized_under_trace_on(self):
        # Under default PYTHON_TRACE=on, zip/adj-zip/enum-adj-zip/slice loops
        # are lowered as JIT-M virtual iterators (no Jump.Warm OSR sites),
        # while plain enumerate() stays eligible for JIT-T's inline lowering.
        body = """
        def zip2_loop(a, b):
            s = 0
            for x, y in zip(a, b):
                s += x * y
            return s

        def adj_zip_loop(a):
            s = 0
            for x, y in zip(a[:-1], a[1:]):
                s += x + y
            return s

        def enum_adj_zip_loop(a):
            s = 0
            for i, (x, y) in enumerate(zip(a[:-1], a[1:])):
                s += i + x + y
            return s

        def slice_loop(a):
            s = 0
            for x in a[1:-1]:
                s += x
            return s

        def plain_enum_loop(a):
            s = 0
            for i, x in enumerate(a):
                s += i * x
            return s

        a = list(range(120))
        b = list(range(10, 130))
        for _ in range(200):
            r_zip = zip2_loop(a, b)
            r_adj = adj_zip_loop(a)
            r_eadj = enum_adj_zip_loop(a)
            r_slc = slice_loop(a)
            r_enum = plain_enum_loop(a)

        entries = {
            "zip2": len(t.trace_entries(zip2_loop.__code__)),
            "adj_zip": len(t.trace_entries(adj_zip_loop.__code__)),
            "enum_adj_zip": len(t.trace_entries(enum_adj_zip_loop.__code__)),
            "slice": len(t.trace_entries(slice_loop.__code__)),
            "enum_compiled": any(e[5] for e in t.trace_entries(plain_enum_loop.__code__)),
        }
        print(repr(((r_zip, r_adj, r_eadj, r_slc, r_enum), entries)))
        """
        want_vals, _ = run_child(body, jit="off", trace="off")
        got_vals, _ = run_child(body, jit="on", trace="on")
        self.assertEqual(got_vals[0], want_vals[0])
        entries = got_vals[1]
        self.assertEqual(entries["zip2"], 0)
        self.assertEqual(entries["adj_zip"], 0)
        self.assertEqual(entries["enum_adj_zip"], 0)
        self.assertEqual(entries["slice"], 0)
        self.assertTrue(entries["enum_compiled"])

        # Under PYTHON_TRACE=always, virtual iterators defer so all loops are
        # traceable.
        always_vals, _ = run_child(body, jit="on", trace="always")
        self.assertEqual(always_vals[0], want_vals[0])
        a_entries = always_vals[1]
        self.assertGreater(a_entries["zip2"], 0)
        self.assertGreater(a_entries["adj_zip"], 0)
        self.assertGreater(a_entries["enum_adj_zip"], 0)
        self.assertGreater(a_entries["slice"], 0)
        self.assertTrue(a_entries["enum_compiled"])


@cpython_only
class TraceAdmissionAndThrashPolicyTests(unittest.TestCase):

    def test_inner_loop_unroll_blacklists_on_first_decline(self):
        # An outer loop whose inner loop runs >1 iteration must decline and
        # blacklist immediately on its first observation (declined == 1),
        # instead of re-entering the observing evaluator 4 times.
        body = """
        def outer_with_inner(rows):
            total = 0
            for row in rows:
                s = 0
                for x in row:
                    s += x
                total += s
            return total

        rows = [[1, 2, 3, 4] for _ in range(120)]
        out = 0
        for _ in range(100):
            out = outer_with_inner(rows)
        print(repr(out))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got, want)
        # Exactly 1 declined abort for the outer loop (not 4x retries).
        self.assertIn("declined=1", err, err)

    def test_large_loop_body_pre_admission_and_healthy_side_trace_preserved(self):
        # 1. A >128-word branchy loop body is declined pre-admission (0 roots).
        # 2. A compact hot loop with 1 warm branch (mako pattern) compiles its
        #    root + side trace and stays healthy (0 thrash retirements).
        lines = ["def big_loop(records):", "    acc = 0", "    for r in records:"]
        for k in range(36):
            lines.append(f"        v{k} = r['k{k % 6}'] + {k}")
            lines.append(f"        acc += v{k}")
        lines.append("    return acc")
        big_fn = "\n".join(lines)

        body = big_fn + "\n" + textwrap.dedent("""
        def compact_with_side(n):
            acc = 0
            for i in range(n):
                if i & 1:
                    acc += i * 3
                else:
                    acc += i * 2 + 1
            return acc

        recs = [{f'k{j}': j + i for j in range(6)} for i in range(400)]
        r_big = 0
        for _ in range(40):
            r_big = big_loop(recs)
        r_cmp = 0
        for _ in range(40):
            r_cmp = compact_with_side(500)

        big_compiled = any(e[5] for e in t.trace_entries(big_loop.__code__))
        cmp_compiled = any(e[5] for e in t.trace_entries(compact_with_side.__code__))
        print(repr((r_big, r_cmp, big_compiled, cmp_compiled)))
        """)
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[:2], want[:2])
        self.assertFalse(got[2], f"expected big_loop (>128 words) declined:\n{err}")
        self.assertTrue(got[3], f"expected compact_with_side compiled:\n{err}")

    def test_early_thrash_retires_before_full_window(self):
        # A short-trip / multi-branch thrashing loop averaging ~2 iters/exit
        # retires at the 64-exit early-thrash window instead of burning 128-256
        # unlinked exits.
        body = """
        def branchy_short(n, vals):
            acc = 0
            i = 0
            while i < n:
                x = vals[i]
                if x == 0:
                    acc += 1
                elif x == 1:
                    acc += 2
                elif x == 2:
                    acc += 3
                elif x == 3:
                    acc += 4
                elif x == 4:
                    acc += 5
                else:
                    acc += x
                i += 1
            return acc

        vals = [i % 6 for i in range(40)]
        out = 0
        for _ in range(200):
            out = branchy_short(40, vals)
        compiled = any(e[5] for e in t.trace_entries(branchy_short.__code__))
        print(repr((out, compiled)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        self.assertFalse(got[1], f"expected thrashing loop retired:\n{err}")
        # If it compiled at all, exits_to_copy must stay <= 64 (early retirement).
        for line in err.splitlines():
            if line.startswith("exits_to_copy="):
                exits = int(line.split()[0].split("=")[1])
                self.assertLessEqual(exits, 64, err)

    def test_2d_buffer_loop_blacklisted_at_unit_publish(self):
        # A 2D memoryview loop uses Tier-2 buffer fast paths and must not
        # compile a trace under default PYTHON_TRACE=on.
        body = """
        def dp_2d(mv, rows, cols):
            for r in range(1, rows):
                for c in range(1, cols):
                    mv[r, c] = mv[r - 1, c] + mv[r, c - 1]
            return mv[rows - 1, cols - 1]

        rows, cols = 24, 24
        buf = bytearray(rows * cols * 8)
        mv = memoryview(buf).cast('d', shape=(rows, cols))
        for c in range(cols):
            mv[0, c] = 1.0
        for r in range(rows):
            mv[r, 0] = 1.0

        out = 0
        for _ in range(60):
            out = dp_2d(mv, rows, cols)
        compiled = any(e[5] for e in t.trace_entries(dp_2d.__code__))
        print(repr((out, compiled)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        self.assertFalse(got[1], f"expected 2D buffer loop blacklisted:\n{err}")


if __name__ == "__main__":
    unittest.main()
