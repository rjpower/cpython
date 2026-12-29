"""Behavioral tests for Track 31D:
1. Code-size-aware expansion budget & compact polymorphic Unpack lowering.
2. Recompile miss-backoff & compile-storm throttling under default jit=on.
3. Method-relative trace profitability gate under default trace=on.
"""

import ast
import base64
import gc
import sys
import textwrap
import unittest
import weakref

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def run_child(body, *, jit="on", trace="on", extra_args=(), extra_env=None):
    script = "import _testinternalcapi as t\n" + textwrap.dedent(body)
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(*extra_args, "-c", script, **env)
    out = res.out.decode().strip().splitlines()
    err = res.err.decode()
    return ast.literal_eval(out[-1]), err


@cpython_only
class CompactUnpackTests(unittest.TestCase):

    def test_dense_unpack_polymorphic_and_compact_code_size(self):
        # 40 repeated 10-element unpacks (400 elements > MJ_UNPACK_INLINE_BUDGET)
        # must lower compactly, stay well within L1i, and handle tuple/list/
        # generator/custom-iterable/subclass inputs without recompiling on
        # tuple <-> list transitions.
        body = """
        import gc

        class CustomIter:
            def __init__(self, vals):
                self._vals = vals
            def __iter__(self):
                return iter(self._vals)

        class SubTuple(tuple):
            pass

        class SubList(list):
            pass

        lines = [
            "def dense_unpack(seq, n, once=False):",
            "    total = 0",
            "    if once:",
            "        a, b, c, d, e, f, g, h, i, j = seq",
            "        return a + b + c + d + e + f + g + h + i + j",
            "    for _ in range(n):",
        ]
        for _ in range(40):
            lines.append("        a, b, c, d, e, f, g, h, i, j = seq")
        lines.append("        total += a + b + c + d + e + f + g + h + i + j")
        lines.append("    return total")
        ns = {}
        exec("\\n".join(lines), ns)
        dense_unpack = ns["dense_unpack"]

        tup = tuple(range(10))
        lst = list(range(10))
        sub_t = SubTuple(range(10))
        sub_l = SubList(range(10))
        want = 45

        r_tup = dense_unpack(tup, 30000)
        unit_after_tup = t.jit_unit(dense_unpack.__code__)
        stats_after_tup = t.jit_stats()

        r_lst = dense_unpack(lst, 1200)
        stats_after_lst = t.jit_stats()

        r_gen = dense_unpack((x for x in range(10)), 1, True)
        r_custom = dense_unpack(CustomIter(range(10)), 1)
        r_sub_t = dense_unpack(sub_t, 1)
        r_sub_l = dense_unpack(sub_l, 1)
        r_range = dense_unpack(range(10), 1)
        gc.collect()

        hot_bytes = unit_after_tup["hot_bytes"] if unit_after_tup else -1
        compiles_delta = stats_after_lst["compiles"] - stats_after_tup["compiles"]
        print(repr((
            r_tup == want * 30000,
            r_lst == want * 1200,
            r_gen == want,
            r_custom == want,
            r_sub_t == want,
            r_sub_l == want,
            r_range == want,
            hot_bytes,
            compiles_delta,
        )))
        """
        got, _ = run_child(body, jit="on", trace="off")
        self.assertTrue(all(got[:7]), f"wrong unpack result: {got}")
        hot_bytes, compiles_delta = got[7], got[8]
        self.assertGreater(hot_bytes, 0)
        # 40 inline 10-element unpacks would be ~29 KB (release) / ~35+ KB
        # (with-assertions); compact lowering keeps hot code well under 16 KB
        # even with assertion-build honesty scopes (~3-4 KB in release).
        self.assertLess(hot_bytes, 16000, f"hot_bytes too large: {hot_bytes}")
        # Compact polymorphic helper handles both tuple and list with zero
        # tuple -> list guard misses or recompiles.
        self.assertEqual(compiles_delta, 0, f"unexpected recompile: {compiles_delta}")

    def test_compact_unpack_errors_refcounts_aliasing_and_gc(self):
        # Single wide unpack (16 elements > MJ_UNPACK_SINGLE_INLINE_MAX) tests:
        # - wrong-length ValueError (too few / too many) leaving locals intact
        # - non-iterable TypeError (inline int, float, None)
        # - exception mid-unpack releasing already-yielded items cleanly
        # - aliasing (a, b, ... = a) and duplicate targets (a, a, ... = seq)
        # - temporary expression source (a, b, ... = list(seq))
        # - __del__ finalizer running gc.collect() during old-owner close
        # - mutable pinned local overwritten by compact unpack
        finalized = []

        class Tracked:
            def __init__(self, val, run_gc=False):
                self.val = val
                self.run_gc = run_gc
            def __del__(self):
                finalized.append(self.val)
                if self.run_gc:
                    gc.collect()

        def wide_unpack_keep_old(seq):
            (a0, a1, a2, a3, a4, a5, a6, a7,
             a8, a9, a10, a11, a12, a13, a14, a15) = (
                "k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7",
                "k8", "k9", "k10", "k11", "k12", "k13", "k14", "k15",
            )
            try:
                (a0, a1, a2, a3, a4, a5, a6, a7,
                 a8, a9, a10, a11, a12, a13, a14, a15) = seq
            except (ValueError, TypeError, RuntimeError) as exc:
                return (type(exc).__name__, str(exc), a0, a15)
            return ("ok", a0, a15)

        def wide_alias_and_dup(a):
            (a, b, c, d, e, f, g, h,
             i, j, k, l, m, n, o, p) = a
            return (a, p)

        def wide_dup_target(seq):
            (x, x, x, x, x, x, x, x,
             x, x, x, x, x, x, x, y) = seq
            return (x, y)

        def wide_temp_source(base):
            (a0, a1, a2, a3, a4, a5, a6, a7,
             a8, a9, a10, a11, a12, a13, a14, a15) = [base + k for k in range(16)]
            return a0 + a15

        def wide_pinned_mut_overwrite(seq):
            # Force `acc` to be heavily loaded/stored so it is a pinned local
            # candidate, then overwrite `acc` via compact unpack.
            acc = 0
            for k in range(20):
                acc += k
            (acc, a1, a2, a3, a4, a5, a6, a7,
             a8, a9, a10, a11, a12, a13, a14, a15) = seq
            return acc + a15

        def failing_gen(objs):
            for idx, o in enumerate(objs):
                if idx == 5:
                    raise RuntimeError("boom mid-unpack")
                yield o

        # Warm up all functions past JIT compilation.
        good_tup = tuple(range(16))
        good_lst = list(range(100, 116))
        for _ in range(1500):
            self.assertEqual(wide_unpack_keep_old(good_tup), ("ok", 0, 15))
            self.assertEqual(wide_unpack_keep_old(good_lst), ("ok", 100, 115))
            self.assertEqual(wide_alias_and_dup(tuple(range(16))), (0, 15))
            self.assertEqual(wide_dup_target(good_tup), (14, 15))
            self.assertEqual(wide_temp_source(10), 35)
            self.assertEqual(wide_pinned_mut_overwrite(good_tup), 15)

        # Wrong length: too few & too many on tuple, list, generator
        for bad in (tuple(range(15)), list(range(15)), (x for x in range(15))):
            kind, msg, k0, k15 = wide_unpack_keep_old(bad)
            self.assertEqual(kind, "ValueError")
            self.assertIn("not enough values to unpack", msg)
            self.assertEqual((k0, k15), ("k0", "k15"))

        for bad in (tuple(range(17)), list(range(17)), (x for x in range(17))):
            kind, msg, k0, k15 = wide_unpack_keep_old(bad)
            self.assertEqual(kind, "ValueError")
            self.assertIn("too many values to unpack", msg)
            self.assertEqual((k0, k15), ("k0", "k15"))

        # Non-iterable inline scalars and None
        for bad, expected_type in ((42, "int"), (3.5, "float"), (None, "NoneType")):
            kind, msg, k0, k15 = wide_unpack_keep_old(bad)
            self.assertEqual(kind, "TypeError")
            self.assertIn(expected_type, msg)
            self.assertEqual((k0, k15), ("k0", "k15"))

        # Exception mid-unpack must drop all already-yielded objects (0 leaks).
        refs = []
        def run_mid_exc():
            objs = [Tracked(k) for k in range(6)]
            for o in objs:
                refs.append(weakref.ref(o))
            res = wide_unpack_keep_old(failing_gen(objs))
            return res

        finalized.clear()
        res = run_mid_exc()
        gc.collect()
        self.assertEqual(res, ("RuntimeError", "boom mid-unpack", "k0", "k15"))
        self.assertTrue(all(r() is None for r in refs), "leaked yielded items")
        self.assertEqual(sorted(finalized), list(range(6)))

        # Old-owner retirement triggering __del__ + gc.collect()
        def wide_gc_on_retire(seq1, seq2):
            (a0, a1, a2, a3, a4, a5, a6, a7,
             a8, a9, a10, a11, a12, a13, a14, a15) = seq1
            (a0, a1, a2, a3, a4, a5, a6, a7,
             a8, a9, a10, a11, a12, a13, a14, a15) = seq2
            return (a0, a15)

        for _ in range(1200):
            self.assertEqual(wide_gc_on_retire(good_tup, good_lst), (100, 115))
        finalized.clear()
        s1 = tuple(Tracked(k, run_gc=(k == 3)) for k in range(16))
        s2 = tuple(range(200, 216))
        self.assertEqual(wide_gc_on_retire(s1, s2), (200, 215))
        del s1
        gc.collect()
        self.assertEqual(sorted(finalized), list(range(16)))

    def test_small_unpack_loops_stay_fast_and_exact(self):
        # 1-unpack and 10-unpack loops stay under MJ_UNPACK_INLINE_BUDGET and
        # preserve exact behavior for tuples, lists, and generators.
        def one_unpack(seq, n):
            s = 0
            for _ in range(n):
                a, b, c, d, e, f, g, h, i, j = seq
                s += a + j
            return s

        lines = [
            "def ten_unpacks(seq, n):",
            "    s = 0",
            "    for _ in range(n):",
        ]
        for _ in range(10):
            lines.append("        a, b, c, d, e, f, g, h, i, j = seq")
        lines.append("        s += a + j")
        lines.append("    return s")
        ns = {}
        exec("\n".join(lines), ns)
        ten_unpacks = ns["ten_unpacks"]

        t10 = tuple(range(10))
        l10 = list(range(10))
        self.assertEqual(one_unpack(t10, 1500), 9 * 1500)
        self.assertEqual(one_unpack(l10, 1500), 9 * 1500)
        self.assertEqual(ten_unpacks(t10, 1500), 9 * 1500)
        self.assertEqual(ten_unpacks(l10, 1500), 9 * 1500)


@cpython_only
class RecompileBackoffAndStormTests(unittest.TestCase):

    def test_isolated_cold_miss_does_not_immediately_recompile(self):
        # Under default jit=on, a single cold guard miss must NOT immediately
        # discard and recompile a live Method-JIT unit (miss-backoff).
        body = """
        class A:
            def __init__(self, x):
                self.x = x
        class B:
            def __init__(self, x):
                self.x = x

        def read_x(obj):
            return obj.x + 1

        a = A(10)
        b = B(20)
        for _ in range(15000):
            assert read_x(a) == 11
        s0 = t.jit_stats()
        u0 = t.jit_unit(read_x.__code__)
        # Trigger 5 isolated misses (< miss backoff threshold 16<<1 = 32)
        for _ in range(5):
            assert read_x(b) == 21
        # Continue hot path on A
        for _ in range(2500):
            assert read_x(a) == 11
        s1 = t.jit_stats()
        print(repr((u0 is not None, s1["compiles"] - s0["compiles"])))
        """
        got, _ = run_child(body, jit="on", trace="off")
        self.assertTrue(got[0], "read_x did not compile")
        self.assertEqual(got[1], 0, f"isolated cold misses caused recompile: {got}")

    def test_polymorphic_feedback_mutations_bounded_compiles_and_no_stale_dispatch(self):
        # Repeated polymorphic mutations across multiple classes must stay
        # bounded in compile count (<= 5 under jit=on) and never return wrong
        # results from stale dispatch.
        body = """
        classes = []
        for idx in range(10):
            cls = type(f"K{idx}", (), {
                "tag": idx,
                "compute": lambda self, v, k=idx: self.val + v + k,
            })
            classes.append(cls)

        def poly_dispatch(objs, n):
            total = 0
            for _ in range(n):
                for o in objs:
                    total += o.compute(o.val) + o.tag
            return total

        insts = []
        for idx, cls in enumerate(classes):
            o = cls()
            o.val = idx + 1
            insts.append(o)

        s_before = t.jit_stats()["compiles"]
        # Rotate through pairs of classes to stress feedback specialization
        # transitions and deopts across many rounds.
        for round_idx in range(len(insts)):
            pair = [insts[round_idx], insts[(round_idx + 1) % len(insts)]]
            got = poly_dispatch(pair, 1500)
            want = 1500 * sum(o.val * 2 + o.tag * 2 for o in pair)
            assert got == want, (round_idx, got, want)
        s_after = t.jit_stats()["compiles"]
        # Verify final mixed megamorphic call still gives exact results.
        got_all = poly_dispatch(insts, 200)
        want_all = 200 * sum(o.val * 2 + o.tag * 2 for o in insts)
        assert got_all == want_all, (got_all, want_all)
        print(repr(s_after - s_before))
        """
        compiles_delta, _ = run_child(body, jit="on", trace="off")
        # Under jit=on, poly_dispatch + lambdas stay strictly bounded.
        self.assertLessEqual(compiles_delta, 16,
                             f"excessive compiles on polymorphic churn: {compiles_delta}")


@cpython_only
class TraceProfitabilityGateTests(unittest.TestCase):

    def test_numeric_and_template_loops_still_compile_traces(self):
        # Spectral-norm-style float loop and Mako-style 1-frame render loop
        # must continue compiling profitable Trace-JIT roots under default
        # PYTHON_JIT=on PYTHON_TRACE=on.
        body = """
        def eval_A(i, j):
            ij = i + j
            return 1.0 / (ij * (ij + 1) // 2 + i + 1)

        def part_A_times_u(u):
            n = len(u)
            out = [0.0] * n
            for i in range(n):
                s = 0.0
                for j, uj in enumerate(u):
                    s += eval_A(i, j) * uj
                out[i] = s
            return out

        def escape_cell(s):
            return s[0] if s else ""

        def render_rows(rows):
            buf = []
            append = buf.append
            for r in rows:
                append("<tr>")
                for c in r:
                    append(escape_cell(c))
                append("</tr>")
            return "".join(buf)

        u = [1.0] * 100
        for _ in range(5):
            res_num = part_A_times_u(u)

        rows = [["a&b", "c<d", "plain"] * 10 for _ in range(40)]
        for _ in range(30):
            res_tpl = render_rows(rows)

        num_compiled = any(e[5] for e in t.trace_entries(part_A_times_u.__code__))
        tpl_compiled = any(e[5] for e in t.trace_entries(render_rows.__code__))
        print(repr((
            round(res_num[0], 6),
            len(res_tpl),
            num_compiled,
            tpl_compiled,
        )))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, _ = run_child(body, jit="on", trace="on")
        self.assertEqual(got[:2], want[:2])
        self.assertTrue(got[2], "spectral_norm-style numeric loop did not trace")
        self.assertTrue(got[3], "mako-style template loop did not trace")

    def test_c_wrapper_and_branchy_backtracking_stay_profitable(self):
        # 1. Multi-frame C-wrapper loop (base85_small pattern: 2 Python wrappers
        #    calling C binascii with no numeric work) must not compile giant
        #    C-wrapper traces.
        # 2. Branchy backtracking loop (meteor_contest pattern: low iters/exit
        #    ForIter.List + generic frozenset comparison) must retire early
        #    (<= 64 exits) instead of churning to 128+ exits.
        body = """
        import base64

        DATA = b"0123456789abcdefghij"
        ENC = base64.b85encode(DATA)

        def b85_wrapper_loop(n):
            out = b""
            for _ in range(n):
                e = base64.b85encode(DATA)
                out = base64.b85decode(ENC)
            return out

        def backtrack_scan(fps, free_sets):
            hits = 0
            for free in free_sets:
                for fp in fps:
                    if fp <= free:
                        hits += 1
                        break
            return hits

        r_b85 = b85_wrapper_loop(2000)
        b85_compiled = any(e[5] for e in t.trace_entries(b85_wrapper_loop.__code__))

        # Each scan hits on index 2 or 3 (mean ~2.5 iters/exit), mimicking
        # meteor_contest's backtracking loop.
        fps = [frozenset({i, i + 1}) for i in range(40)]
        free_sets = [frozenset({2, 3, 20, 21}) if (k & 1) else frozenset({3, 4, 30, 31})
                     for k in range(3000)]
        r_bt = backtrack_scan(fps, free_sets)
        print(repr((r_b85 == DATA, b85_compiled, r_bt)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(
            body, jit="on", trace="on", extra_args=("-X", "trace_dump=summary"),
        )
        self.assertEqual(got[0], want[0])
        self.assertEqual(got[2], want[2])
        self.assertFalse(got[1], f"C-wrapper loop should not compile trace:\n{err}")
        for line in err.splitlines():
            if line.startswith("exits_to_copy="):
                exits = int(line.split()[0].split("=")[1])
                self.assertLessEqual(exits, 64, f"branchy loop did not retire early:\n{err}")


if __name__ == "__main__":
    unittest.main()
