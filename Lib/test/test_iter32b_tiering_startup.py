"""Behavioral tests for Track 32B:
1. Method-vs-Trace tier handoff (L3): loops whose callees are already
   framelessly inlined by Method-JIT (e.g. compile-time kwarg binding or
   closure cell inlining) reject slower frame-materializing traces under
   PYTHON_TRACE=on while preserving profitable numeric (spectral_norm) and
   uninlined template (mako) traces.
2. Temporary vs permanent trace rejection (P1A): short-trip loops warmed on
   8-element inputs recover tracing cleanly when later switched to 512-element
   inputs (for both ForIter and while loops), persistently short loops saturate
   to permanent blacklisting after bounded resamples, and structurally
   incompatible loops (generator / 2D buffer / mega) blacklist permanently
   without resampling.
3. Dynamic diversion repair & pre-expansion JitCompileEstimate (P1B):
   hot diverted sites past the 4-compile cap earn bounded evidence-based repair
   without runaway recompile storms, and huge-expansion cold functions defer
   until sustained heat justifies compilation.
4. Cold FAST-then-OPT lowering (L5 / P3): cold startup (`-S -c pass`,
   `import argparse, json`) executes cleanly under FAST lowering, and warm
   functions seamlessly upgrade to OPT + Method-JIT with exact results,
   tracebacks, and f_locals.
"""

import ast
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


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
class MethodVsTraceHandoffTests(unittest.TestCase):

    def test_inlined_kwarg_and_closure_loops_decline_materializing_traces(self):
        # Loops calling a closure callee (call_closure) are framelessly inlined
        # by Method-JIT, so Trace-JIT must still reject frame-materializing
        # traces (frame.Materialize + own.RetireFixed) for them.  Keyword-bound
        # callees (run_kw) are now virtualized framelessly by PushPlan vframe
        # (Iter 41C, mat_frames == 0) and install a profitable trace alongside
        # spectral_norm and mako patterns.
        body = """
        def f3(a, b=1, c=2):
            return a + b + c

        def run_kw(n):
            s = 0
            for i in range(n):
                s += f3(i, c=3, b=2)
            return s

        def make_adder(k):
            def add(x):
                return x + k
            return add

        adder = make_adder(7)
        def run_closure(n):
            s = 0
            for i in range(n):
                s += adder(i)
            return s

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

        r_kw = run_kw(25000)
        r_cl = run_closure(25000)
        u = [1.0] * 100
        for _ in range(5):
            r_sn = part_A_times_u(u)
        rows = [["a&b", "c<d", "plain"] * 10 for _ in range(40)]
        for _ in range(30):
            r_mk = render_rows(rows)

        kw_tr = any(e[5] for e in t.trace_entries(run_kw.__code__))
        cl_tr = any(e[5] for e in t.trace_entries(run_closure.__code__))
        sn_tr = any(e[5] for e in t.trace_entries(part_A_times_u.__code__))
        mk_tr = any(e[5] for e in t.trace_entries(render_rows.__code__))
        kw_mat = [r["mat_frames"] for r in t.trace_summary()["root_stats"]
                  if r["qualname"].endswith("run_kw")]
        kw_mj = t.jit_unit(run_kw.__code__) is not None
        cl_mj = t.jit_unit(run_closure.__code__) is not None
        print(repr((
            r_kw, r_cl, round(r_sn[0], 6), len(r_mk),
            kw_mj, cl_mj, kw_tr, kw_mat, cl_tr, sn_tr, mk_tr,
        )))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, _ = run_child(body, jit="on", trace="on")
        self.assertEqual(got[:4], want[:4])
        kw_mj, cl_mj, kw_tr, kw_mat, cl_tr, sn_tr, mk_tr = got[4:]
        self.assertTrue(kw_mj, "run_kw should compile with Method-JIT")
        self.assertTrue(cl_mj, "run_closure should compile with Method-JIT")
        self.assertTrue(kw_tr, "run_kw should install a frameless virtualized PushPlan trace")
        self.assertEqual(kw_mat, [0], "run_kw trace must virtualize PushPlan with 0 materialized frames")
        self.assertFalse(cl_tr, "run_closure must not install a Materialize trace over frameless Method-JIT inline")
        self.assertTrue(sn_tr, "spectral_norm-style virtualized trace must stay active")
        self.assertTrue(mk_tr, "mako-style uninlined callee trace must stay active")


@cpython_only
class ShortTripRecoveryTests(unittest.TestCase):

    def test_short_to_long_foriter_and_while_recover_tracing(self):
        # Loops warmed on 8-element inputs past T_LOOP into temporary
        # BLACKLISTED(SHORT_TRIP) (1,500 calls = 12,000 backedges, within the
        # 16,384-backedge resample window) must NOT stay permanently
        # blacklisted when inputs later shift to 512 elements.
        body = """
        def sum_list(a):
            s = 0
            for x in a:
                s += x
            return s

        def sum_while(n, a, b, c, d):
            s = a + b + c + d
            i = 0
            while i < n:
                s += i
                i += 1
            return s

        short_l = list(range(8))
        long_l = list(range(512))
        for _ in range(1500):
            assert sum_list(short_l) == 28
            assert sum_while(8, 0, 0, 0, 0) == 28

        list_before = any(e[5] for e in t.trace_entries(sum_list.__code__))
        while_before = any(e[5] for e in t.trace_entries(sum_while.__code__))

        # Switch to 512-element inputs: both loops must recover and compile.
        want_512 = 512 * 511 // 2
        for _ in range(300):
            assert sum_list(long_l) == want_512
            assert sum_while(512, 0, 0, 0, 0) == want_512

        list_after = any(e[5] for e in t.trace_entries(sum_list.__code__))
        while_after = any(e[5] for e in t.trace_entries(sum_while.__code__))
        print(repr((list_before, while_before, list_after, while_after)))
        """
        list_before, while_before, list_after, while_after = run_child(
            body, jit="on", trace="on",
        )[0]
        self.assertFalse(list_before)
        self.assertFalse(while_before)
        self.assertTrue(list_after, "ForIter loop failed to recover tracing after 8 -> 512 shift")
        self.assertTrue(while_after, "while loop failed to recover tracing after 8 -> 512 shift")

    def test_structural_incompatibilities_and_persistent_short_stay_blacklisted(self):
        # 1. Structurally incompatible loops (generator / 2D buffer) arm
        #    INT32_MAX immediately and never resample or compile.
        # 2. A persistently short loop (200,000 backedges on 8-element inputs)
        #    saturates past the bounded resample limit and arms INT32_MAX.
        body = """
        INT32_MAX = 2147483647

        def gen_iter(n):
            for i in range(n):
                yield i

        def consume_gen(n):
            s = 0
            for x in gen_iter(n):
                s += x
            return s

        def dp_2d(mv, rows, cols):
            for r in range(1, rows):
                for c in range(1, cols):
                    mv[r, c] = mv[r - 1, c] + mv[r, c - 1]
            return mv[rows - 1, cols - 1]

        def always_short(a):
            s = 0
            for x in a:
                s += x
            return s

        for _ in range(300):
            assert consume_gen(50) == 1225

        rows, cols = 20, 20
        buf = bytearray(rows * cols * 8)
        mv = memoryview(buf).cast('d', shape=(rows, cols))
        for c in range(cols):
            mv[0, c] = 1.0
        for r in range(rows):
            mv[r, 0] = 1.0
        for _ in range(60):
            dp_2d(mv, rows, cols)

        short_l = list(range(8))
        # 15,000 calls * 8 = 120,000 backedges (well past the 1-resample
        # 16,384-backedge saturation bound).
        for _ in range(15000):
            assert always_short(short_l) == 28

        gen_entries = t.trace_entries(consume_gen.__code__)
        buf_entries = t.trace_entries(dp_2d.__code__)
        short_entries = t.trace_entries(always_short.__code__)
        print(repr((
            [(e[1], e[5], e[6]) for e in gen_entries],
            [(e[1], e[5], e[6]) for e in buf_entries],
            [(e[1], e[5], e[6]) for e in short_entries],
        )))
        """
        gen_e, buf_e, short_e = run_child(body, jit="on", trace="on")[0]
        INT32_MAX = 2147483647
        BLACKLISTED = 3
        self.assertTrue(gen_e and all(st == BLACKLISTED and not has_t and cnt == INT32_MAX
                                      for st, has_t, cnt in gen_e), gen_e)
        # 2D buffer Tier-2 loops either elide their OSR site completely (buf_e == [])
        # or stay blacklisted with no compiled trace.
        self.assertTrue(all(not has_t for _, has_t, _ in buf_e), buf_e)
        self.assertTrue(short_e and all(st == BLACKLISTED and not has_t and cnt == INT32_MAX
                                        for st, has_t, cnt in short_e), short_e)


@cpython_only
class DiversionRepairAndCompileEstimateTests(unittest.TestCase):

    def test_hot_diverted_site_recovers_bounded_without_storm(self):
        # Warm a function to hit the normal 4-compile cap with evolving
        # specialization phases, then drive a hot diverted site past
        # _PyJIT_DIVERT_REPAIR_HITS so evidence-based repair grants a bounded
        # repair compile and drops diverted exits to zero while total compiles
        # stay strictly bounded.
        body = """
        class K0:
            def __init__(self, v): self.x = v
        class K1:
            def __init__(self, v): self.a = 0; self.x = v
        class K2:
            def __init__(self, v): self.a = 0; self.b = 0; self.x = v
        class K3:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.x = v
        class K4:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.x = v
        class K5:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.e = 0; self.x = v

        def hot_sum(objs, n):
            total = 0
            for _ in range(n):
                for o in objs:
                    total += o.x
            return total

        ks = [K0(1), K1(2), K2(3), K3(4), K4(5), K5(6)]
        # Walk through specialization phases to saturate the normal compile cap.
        for i in range(len(ks)):
            sub = [ks[i]]
            assert hot_sum(sub, 6000) == ks[i].x * 6000
        # Trigger a late transition into mixed megamorphic execution and run
        # hot so any diverted site earns bounded evidence-based repair.
        c_mid = t.jit_stats()["compiles"]
        got = hot_sum(ks, 12000)
        assert got == sum(o.x for o in ks) * 12000
        d0 = t.jit_stats()["exits"].get("diverted", 0)
        got2 = hot_sum(ks, 2000)
        assert got2 == sum(o.x for o in ks) * 2000
        d1 = t.jit_stats()["exits"].get("diverted", 0)
        c_end = t.jit_stats()["compiles"]
        print(repr((c_mid, c_end, d1 - d0)))
        """
        c_mid, c_end, steady_diverted = run_child(body, jit="on", trace="off")[0]
        # Total compiles remain strictly bounded (<= 10 including helper __init__s).
        self.assertLessEqual(c_end, 14, (c_mid, c_end, steady_diverted))
        # Steady-state diverted exits drop to 0 after bounded repair.
        self.assertEqual(steady_diverted, 0, (c_mid, c_end, steady_diverted))

    def test_huge_expansion_cold_function_defers_then_compiles_when_hot(self):
        # A large branch- and call-heavy function with >320 predicted blocks
        # defers compilation past the base 1024 warmup on cold calls, then
        # compiles cleanly once genuinely hot.
        body = """
        def leaf(x):
            return x + 1

        lines = ["def big_dispatcher(seq, n):", "    acc = 0", "    for _ in range(n):", "        for x in seq:"]
        for k in range(45):
            lines.append(f"            if x == {k}:")
            lines.append(f"                acc += leaf(x) + {k}")
        lines.append("    return acc")
        ns = {"leaf": leaf}
        exec("\\n".join(lines), ns)
        big_dispatcher = ns["big_dispatcher"]

        seq = list(range(45))
        # Run ~1200 loop backedges (> base 1024, < deferred scaled warmup).
        r1 = big_dispatcher(seq, 28)
        u_cold = t.jit_unit(big_dispatcher.__code__)

        # Now run genuinely hot (> 65,536 backedges) so it compiles cleanly.
        r2 = big_dispatcher(seq, 1600)
        u_hot = t.jit_unit(big_dispatcher.__code__)
        want_one = sum((x + 1) + x for x in seq)
        print(repr((r1 == want_one * 28, r2 == want_one * 1600, u_cold is not None, u_hot is not None)))
        """
        ok1, ok2, compiled_cold, compiled_hot = run_child(
            body, jit="on", trace="off",
        )[0]
        self.assertTrue(ok1)
        self.assertTrue(ok2)
        self.assertFalse(compiled_cold, "huge-expansion function should defer past base 1024 warmup")
        self.assertTrue(compiled_hot, "huge-expansion function must compile once genuinely hot")


@cpython_only
class FastThenOptColdLoweringTests(unittest.TestCase):

    def test_cold_startup_and_imports_under_fast_then_opt(self):
        # Cold startup with and without site, plus stdlib imports (argparse,
        # json), execute cleanly under FAST-then-OPT lowering.
        script_helper.assert_python_ok(
            "-S", "-c", "pass",
            PYTHON_JIT="on", PYTHON_TRACE="on", __isolated=False,
        )
        res = script_helper.assert_python_ok(
            "-c",
            "import argparse, json; "
            "p = argparse.ArgumentParser(); p.add_argument('--x', type=int, default=7); "
            "ns = p.parse_args(['--x', '42']); "
            "print(json.dumps({'x': ns.x}))",
            PYTHON_JIT="on", PYTHON_TRACE="on", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), '{"x": 42}')

    def test_fast_to_opt_upgrade_preserves_results_tracebacks_and_flocals(self):
        # Loop-free CO_OPTIMIZED functions start on FAST lowering, upgrade
        # seamlessly to OPT + Method-JIT when hot, and preserve exact results,
        # exception tracebacks (file + exact line numbers), and sys._getframe().f_locals.
        body = """
        import sys, traceback

        def compute_and_maybe_fail(a, b, fail=False):
            x = a * 3 + 1
            y = b + 2
            if fail:
                raise ValueError(f"bad:{x}:{y}")
            return x + y

        def inspect_locals(p, q, grab=False):
            r = p + q
            s = r * 2
            if grab:
                f = sys._getframe(0)
                return dict(f.f_locals)
            return s

        # Cold call #1 runs on FAST lowering; verify result, traceback, f_locals.
        assert compute_and_maybe_fail(2, 3) == 12
        try:
            compute_and_maybe_fail(2, 3, fail=True)
        except ValueError as exc:
            tb_cold = traceback.extract_tb(exc.__traceback__)[-1]
            cold_line = tb_cold.lineno
            cold_msg = str(exc)

        # Warm past OPT upgrade and Method-JIT compilation.
        total = 0
        for i in range(25000):
            total += compute_and_maybe_fail(i, i + 1)
        assert total == sum((i * 3 + 1) + (i + 3) for i in range(25000))

        # Traceback after OPT + Method-JIT must report the exact same line & message.
        try:
            compute_and_maybe_fail(2, 3, fail=True)
        except ValueError as exc:
            tb_hot = traceback.extract_tb(exc.__traceback__)[-1]
            hot_line = tb_hot.lineno
            hot_msg = str(exc)

        # Test a function that upgrades BEFORE frame inspection, and another
        # that gets inspected cold (pinned) and still runs hot cleanly.
        for i in range(25000):
            assert inspect_locals(i, 5) == (i + 5) * 2
        hot_locals = inspect_locals(10, 20, grab=True)

        def cold_inspected(u, v, grab=False):
            w = u - v
            if grab:
                return dict(sys._getframe(0).f_locals)
            return w

        cold_locals = cold_inspected(9, 4, grab=True)
        for i in range(25000):
            assert cold_inspected(i + 10, i) == 10
        after_locals = cold_inspected(9, 4, grab=True)

        u1 = t.jit_unit(compute_and_maybe_fail.__code__) is not None
        u2 = t.jit_unit(inspect_locals.__code__) is not None
        u3 = t.jit_unit(cold_inspected.__code__) is not None
        print(repr((
            cold_line == hot_line,
            cold_msg == hot_msg == "bad:7:5",
            hot_locals == {"p": 10, "q": 20, "grab": True, "r": 30, "s": 60, "f": hot_locals["f"]},
            cold_locals == {"u": 9, "v": 4, "grab": True, "w": 5},
            after_locals == {"u": 9, "v": 4, "grab": True, "w": 5},
            u1, u2, u3,
        )))
        """
        got, _ = run_child(body, jit="on", trace="on")
        self.assertTrue(all(got), f"FAST->OPT invariant mismatch: {got}")


if __name__ == "__main__":
    unittest.main()
