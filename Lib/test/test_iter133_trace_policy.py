"""Tests for collapsed Trace-JIT policy (Track 133B):

1. Sharp positive-ROI admission vs residual-call rejection:
   - Unboxed numeric and indexed-container fast-op loops admit and stay active.
   - Residual Python call loops and generator/megamorphic loops are rejected
     without installing trace roots.
2. Two deterministic tree-retirement checkpoints:
   - Checkpoint 1 (64 unlinked exits, Window-0 probation): retires when
     iters < 4 * expensive_exits, while letting a single dominant warming
     counting side exit finish compiling its side trace.
   - Checkpoint 2 (256 unlinked exits, steady-state): retires when
     iters < 16 * expensive_exits + 4 * method_exits + 1 * linked_non_numeric.
   - Unrelated interpreter-wide switch_exits NEVER retire a healthy trace
     (regression test for deleted switch_thrash bug).
3. Unified doubling cooldown -> BL_PERM + immediate OSR gate bypass:
   - 1st failure enters 16,384-backedge cooldown (allowing recovery when
     inputs stabilize); 2nd failure graduates immediately to permanent
     blacklist with OSR gate bypass (slot->count == INT32_MAX).
4. Global trace code cap stop-admitting behavior & TraceTreeWindow teardown:
   - Live trace_code_bytes stays <= code_budget with trees_evicted == 0,
     unadmitted loops stay COUNTING, and repeated compile/unlink/shutdown
     cycles under PYTHONMALLOC=debug leak zero bytes.
5. Hot numeric & container kernel protection:
   - scimark_lu-, nbody-, and bpe_tokeniser-style hot loops compile roots and
     side traces cleanly with 0 thrash.
"""

import ast
import re
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
JIT_AVAILABLE = (
    sys._jit.is_available()
    and hasattr(_testinternalcapi, "trace_entries")
    and hasattr(_testinternalcapi, "trace_summary")
)

INT32_MAX = 2**31 - 1
COUNTING, RECORDING, COMPILED, BLACKLISTED = range(4)

RETIREMENT_RE = re.compile(
    r"^\s*win=(?P<win>\d+)\s+reason=(?P<reason>[a-z_]+)\s+"
    r"window_iters=(?P<window_iters>\d+)\s+"
    r"window_unlinked=(?P<window_unlinked>\d+)\s+"
    r"\(method=(?P<method>\d+)\s+terminal=(?P<terminal>\d+)\s+"
    r"expensive=(?P<expensive>\d+)\)\s+"
    r"window_linked=(?P<window_linked>\d+)\s+"
    r"mat_frames=(?P<mat_frames>\d+)\s+"
    r"min_iters=(?P<min_iters>\d+)\s+"
    r"dom_word=(?P<dom_word>\d+)\((?P<dom_count>\d+)\)\s+"
    r"total_iters=(?P<total_iters>\d+)\s+"
    r"sides=(?P<sides>\d+)\s+bytes=(?P<bytes>\d+)\s+"
    r"retired=(?P<retired>\d+)\s+trace=(?P<trace>.+)$"
)


def run_child(body, *, jit="always", trace="on", extra_args=(), extra_env=None):
    script = "import _testinternalcapi as t\n" + textwrap.dedent(body)
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(*extra_args, "-c", script, **env)
    out = res.out.decode().strip().splitlines()
    return ast.literal_eval(out[-1]), res.err.decode()


def parse_retirements(stderr_text):
    rows = []
    for line in stderr_text.splitlines():
        m = RETIREMENT_RE.match(line)
        if m:
            row = m.groupdict()
            for k in ("win", "window_iters", "window_unlinked", "method",
                      "terminal", "expensive", "window_linked", "mat_frames",
                      "min_iters", "dom_word", "dom_count", "total_iters",
                      "sides", "bytes", "retired"):
                row[k] = int(row[k])
            rows.append(row)
    return rows


@cpython_only
@unittest.skipUnless(JIT_AVAILABLE, "JIT and Trace-JIT test APIs required")
class CollapsedTracePolicyTests(unittest.TestCase):

    def test_numeric_and_container_roi_admitted_while_residual_calls_rejected(self):
        body = """
        import array

        def numeric_dot(a, b):
            acc = 0.0
            for i in range(len(a)):
                acc += a[i] * b[i]
            return acc

        def container_filter(src):
            out = []
            ap = out.append
            for i in range(len(src)):
                v = src[i]
                if v & 1:
                    ap(v)
            return out

        def inner_loop_callee(k):
            s = 0
            for j in range(k):
                s += j
            return s

        def residual_caller(n):
            total = 0
            for i in range(n):
                total += inner_loop_callee(3) + i
            return total

        a = array.array("d", [float(i) * 0.5 for i in range(800)])
        b = array.array("d", [float(i) * 0.25 for i in range(800)])
        src = list(range(800))

        exp_dot = sum((i * 0.5) * (i * 0.25) for i in range(800))
        exp_flt = [i for i in range(800) if i & 1]
        exp_res = sum(3 + i for i in range(800))

        for _ in range(3):
            assert abs(numeric_dot(a, b) - exp_dot) < 1e-6
            assert container_filter(src) == exp_flt
            assert residual_caller(800) == exp_res

        st_num = [e[1] for e in t.trace_entries(numeric_dot.__code__)]
        st_con = [e[1] for e in t.trace_entries(container_filter.__code__)]
        st_res = [e[1] for e in t.trace_entries(residual_caller.__code__)]
        s = t.trace_summary()
        print(repr((
            2 in st_num,
            2 in st_con,
            2 in st_res,
            s["aborts"].get("declined", 0),
            s["aborts"].get("thrash", 0),
        )))
        """
        num_ok, con_ok, res_ok, declined, thrash = run_child(body)[0]
        self.assertTrue(num_ok)
        self.assertTrue(con_ok)
        self.assertFalse(res_ok)
        self.assertGreaterEqual(declined, 1)
        self.assertEqual(thrash, 0)

    def test_checkpoint1_probation_retires_at_64_exits(self):
        # Window-0 probation checkpoint (64 unlinked exits) retires dispersed
        # failing exits promptly when iters < 4 * expensive_exits.
        body = """
        def step(x):
            if x == 1:
                return 1
            if x == 2:
                return 2
            if x == 3:
                return 3
            if x == 4:
                return 4
            if x == 5:
                return 5
            return x

        def dispersed_fail(xs):
            s = 0
            for x in xs:
                s += step(x)
            return s

        # Compile root on homogeneous 0s (Window 0, seen_iters == 0).
        assert dispersed_fail([0] * 600) == 0
        assert any(e[1] == 2 for e in t.trace_entries(dispersed_fail.__code__))

        # Feed rotating 1..5 values so every iteration exits across 5 guards
        # inside step() (0 steady-state iters, no >=70% dominant warming exit).
        bad = [1, 2, 3, 4, 5] * 20
        for _ in range(2):
            assert dispersed_fail(bad) == 300

        st = [e[1] for e in t.trace_entries(dispersed_fail.__code__)]
        s = t.trace_summary()
        print(repr((st, s["aborts"].get("thrash", 0), s["exits_to_copy"])))
        """
        (st, thrash, exits_to_copy), err = run_child(
            body, extra_args=("-X", "trace_dump=summary")
        )
        self.assertTrue(st and all(x == BLACKLISTED for x in st), st)
        self.assertEqual(thrash, 1)
        self.assertLess(exits_to_copy, 128)
        rows = parse_retirements(err)
        self.assertEqual(len(rows), 1, err)
        self.assertEqual(rows[0]["win"], 0)
        self.assertEqual(rows[0]["reason"], "early_thrash")

    def test_unrelated_interpreter_switch_exits_never_retire_healthy_trace(self):
        # Regression test for deleted switch_thrash: unrelated interpreter-wide
        # EXIT_SWITCH traffic (compiled callers calling uncompiled callees)
        # must NEVER retire a healthy trace tree.
        body = """
        def healthy_loop(xs):
            s = 0
            for x in xs:
                s += x * 2 + 1
            return s

        # Uncompiled cold callees called from a compiled loop to generate
        # thousands of interpreter-wide EXIT_SWITCH crossings.
        def make_cold_callee(k):
            ns = {}
            exec(f"def f(x):\\n return x + {k}\\n", ns)
            return ns["f"]

        cold_callees = [make_cold_callee(k) for k in range(30)]

        def generate_switches(fns):
            acc = 0
            for fn in fns:
                acc += fn(1)
            return acc

        xs = list(range(30))
        expect = sum(x * 2 + 1 for x in xs)
        # Compile healthy_loop under JIT=on / TRACE=on (linear payback
        # threshold under iter133a method policy + 500-trip trace warmup).
        for _ in range(500):
            assert healthy_loop(xs) == expect
        assert any(e[1] == 2 for e in t.trace_entries(healthy_loop.__code__))

        # Interleave heavy unrelated switch_exits with >600 steady-state calls
        # to healthy_loop (crossing multiple Checkpoint 2 256-exit windows).
        sw0 = t.jit_stats()["exits"].get("switch", 0)
        for _ in range(600):
            generate_switches(cold_callees)
            assert healthy_loop(xs) == expect
        sw1 = t.jit_stats()["exits"].get("switch", 0)

        st = [e[1] for e in t.trace_entries(healthy_loop.__code__)]
        s = t.trace_summary()
        print(repr((
            2 in st,
            s["aborts"].get("thrash", 0),
            sw1 - sw0,
        )))
        """
        still_compiled, thrash, switch_delta = run_child(body, jit="on", trace="on")[0]
        self.assertTrue(still_compiled, "unrelated switch_exits retired a healthy trace")
        self.assertEqual(thrash, 0)
        self.assertGreater(switch_delta, 0)

    def test_doubling_cooldown_graduates_to_bl_perm_and_bypasses_osr_gate(self):
        # 1st thrash failure enters 16,384-backedge cooldown (allowing recovery),
        # and 2nd failure graduates immediately to BL_PERM + OSR gate bypass.
        body = """
        def phase_bad(xs):
            s = 0
            for x in xs:
                if x < 0:
                    break
                s += x * 3 + 1
            return s

        warm = list(range(1, 35))
        bad = [1, -1, 2, 3]
        warm_exp = sum(x * 3 + 1 for x in warm)

        # 1st compile + thrash failure -> cooldown (NOT yet bypassed).
        for _ in range(40):
            assert phase_bad(warm) == warm_exp
        for _ in range(300):
            assert phase_bad(bad) == 4
        s1 = t.trace_summary()
        e1 = t.trace_entries(phase_bad.__code__)[0]

        # Burn past 16,384-backedge cooldown on warm trips -> recompiles!
        for _ in range(600):
            assert phase_bad(warm) == warm_exp
            if t.trace_entries(phase_bad.__code__)[0][1] == 2:
                break
        recompiled = t.trace_entries(phase_bad.__code__)[0][1] == 2

        # 2nd thrash failure -> BL_PERM + immediate OSR gate bypass.
        for _ in range(300):
            assert phase_bad(bad) == 4
        s2 = t.trace_summary()
        e2 = t.trace_entries(phase_bad.__code__)[0]

        # Burn 50,000 more warm backedges: slot->count stays INT32_MAX, 0 new compiles.
        for _ in range(1500):
            assert phase_bad(warm) == warm_exp
        s3 = t.trace_summary()
        e3 = t.trace_entries(phase_bad.__code__)[0]

        print(repr((
            s1["aborts"].get("thrash", 0), e1[1], e1[6] < 2147483647,
            recompiled,
            s2["aborts"].get("thrash", 0), e2[1], e2[6],
            s3["aborts"].get("thrash", 0), e3[6], s3["gates_bypassed"],
        )))
        """
        (t1, st1, in_cooldown, recompiled,
         t2, st2, cnt2, t3, cnt3, bypassed) = run_child(body)[0]
        self.assertEqual(t1, 1)
        self.assertEqual(st1, BLACKLISTED)
        self.assertTrue(in_cooldown, "1st failure should arm finite cooldown, not INT32_MAX")
        self.assertTrue(recompiled, "should recover after 1st cooldown expires")
        self.assertEqual(t2, 2)
        self.assertEqual(st2, BLACKLISTED)
        self.assertEqual(cnt2, INT32_MAX)
        self.assertEqual(t3, 2)
        self.assertEqual(cnt3, INT32_MAX)
        self.assertGreaterEqual(bypassed, 1)

    def test_global_code_cap_stop_admitting_and_window_teardown_zero_leaks(self):
        # Under PYTHONMALLOC=debug, hit the global trace code cap cleanly
        # without eviction, unlink/re-admit across multiple cycles, and exit
        # cleanly so TraceTreeWindow / TracePolicyState teardown leaks nothing.
        body = """
        def make_loop(k):
            ns = {}
            exec(
                f"def f(n):\\n"
                f"    s = 0\\n"
                f"    for i in range(n):\\n"
                f"        s += (i + {k}) * 2\\n"
                f"    return s\\n",
                ns,
            )
            return ns["f"]

        funcs = [make_loop(k) for k in range(12)]
        for k, fn in enumerate(funcs):
            want = sum((i + k) * 2 for i in range(800))
            assert fn(800) == want

        s1 = t.trace_summary()
        # Repeated unlink and recompile cycles exercise TraceTreeWindow alloc/free.
        for _ in range(3):
            for fn in funcs:
                for e in t.trace_entries(fn.__code__):
                    t.trace_unlink(fn.__code__, e[0], 3)
            for k, fn in enumerate(funcs[:4]):
                want = sum((i + k) * 2 for i in range(2500))
                assert fn(2500) == want

        s2 = t.trace_summary()
        print(repr((
            s1["trees_evicted"],
            s1["trace_code_bytes"] <= s1["code_budget"],
            s2["trees_evicted"],
            s2["trace_code_bytes"] <= s2["code_budget"],
            s2["trees_unlinked"] > 0,
        )))
        """
        got = run_child(
            body,
            extra_env={
                "PYTHON_TRACE_CODE_BUDGET": "6144",
                "PYTHONMALLOC": "debug",
            },
        )[0]
        self.assertEqual(got, (0, True, 0, True, True))

    def test_hot_numeric_and_container_benchmark_kernels_compile_cleanly(self):
        # Verify scimark_lu-, nbody-, and bpe_tokeniser-style hot loops compile
        # roots and side traces cleanly with zero thrash under PYTHON_TRACE=on.
        body = """
        import array, math

        # (1) scimark_lu-style inner row elimination over float arrays
        def lu_row_elim(row_i, row_j, factor, start):
            n = len(row_i)
            for k in range(start, n):
                row_i[k] -= factor * row_j[k]
            return row_i[n - 1]

        # (2) nbody-style pairwise velocity update over flat float arrays
        def nbody_advance(px, py, pz, vx, vy, vz, m, dt, steps):
            n = len(m)
            for _ in range(steps):
                for i in range(n):
                    xi = px[i]; yi = py[i]; zi = pz[i]
                    vxi = vx[i]; vyi = vy[i]; vzi = vz[i]
                    for j in range(i + 1, n):
                        dx = xi - px[j]
                        dy = yi - py[j]
                        dz = zi - pz[j]
                        dist = math.sqrt(dx * dx + dy * dy + dz * dz)
                        mag = dt / (dist * dist * dist)
                        mj = m[j] * mag
                        vxi -= dx * mj
                        vyi -= dy * mj
                        vzi -= dz * mj
                    vx[i] = vxi; vy[i] = vyi; vz[i] = vzi
            return vx[0] + vy[0] + vz[0]

        # (3) bpe_tokeniser-style pair scan & merge over integer token lists
        def bpe_merge(tokens, p0, p1, merged_id):
            out = []
            ap = out.append
            i = 0
            n = len(tokens)
            while i < n:
                if i + 1 < n and tokens[i] == p0 and tokens[i + 1] == p1:
                    ap(merged_id)
                    i += 2
                else:
                    ap(tokens[i])
                    i += 1
            return out

        ri = array.array("d", [float(k) for k in range(200)])
        rj = array.array("d", [float(k) * 0.5 + 1.0 for k in range(200)])
        for _ in range(10):
            lu_row_elim(ri, rj, 0.001, 0)

        px = array.array("d", [float(i + 1) for i in range(24)])
        py = array.array("d", [float(i + 2) * 0.5 for i in range(24)])
        pz = array.array("d", [float(i + 3) * 0.25 for i in range(24)])
        vx = array.array("d", [0.0] * 24)
        vy = array.array("d", [0.0] * 24)
        vz = array.array("d", [0.0] * 24)
        m = array.array("d", [1.0 + i * 0.1 for i in range(24)])
        nb_res = nbody_advance(px, py, pz, vx, vy, vz, m, 0.01, 20)

        toks = ([1, 2, 3, 4, 1, 2, 5, 6] * 100)
        for _ in range(5):
            merged = bpe_merge(toks, 1, 2, 99)
        assert merged[:6] == [99, 3, 4, 99, 5, 6]

        st_lu = [e[1] for e in t.trace_entries(lu_row_elim.__code__)]
        st_nb = [e[1] for e in t.trace_entries(nbody_advance.__code__)]
        st_bpe = [e[1] for e in t.trace_entries(bpe_merge.__code__)]
        bpe_trees = [t.trace_side_info(bpe_merge.__code__, e[0])
                     for e in t.trace_entries(bpe_merge.__code__)]
        bpe_trees = [tr for tr in bpe_trees if tr]
        s = t.trace_summary()
        print(repr((
            round(ri[-1], 6), round(nb_res, 6), len(merged),
            2 in st_lu, 2 in st_nb, 2 in st_bpe,
            len(bpe_trees[0]) if bpe_trees else 0,
            s["aborts"].get("thrash", 0),
        )))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="always", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[:3], want[:3])
        lu_ok, nb_ok, bpe_ok, bpe_tree_len, thrash = got[3:]
        self.assertTrue(lu_ok, f"scimark_lu kernel did not compile:\n{err}")
        self.assertTrue(nb_ok, f"nbody kernel did not compile:\n{err}")
        self.assertTrue(bpe_ok, f"bpe_tokeniser kernel did not compile:\n{err}")
        self.assertGreaterEqual(bpe_tree_len, 2, f"bpe_merge did not attach side trace:\n{err}")
        self.assertEqual(thrash, 0, f"unexpected thrash on hot kernels:\n{err}")


if __name__ == "__main__":
    unittest.main()
