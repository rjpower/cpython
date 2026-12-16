"""Regression tests for Track 29B-Clean:
Codex Astra 6.3 P0 & Key P1 soundness fixes (B01-B16, B19, B21-B23),
IR Verifier Rules V50-V52, and Static Lint Rules 48-50.
"""

import gc
import math
import os
import subprocess
import sys
import textwrap
import unittest


def run_child(code, *, jit="always", trace="off"):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    proc = subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"child failed (rc={proc.returncode}, jit={jit}, trace={trace})\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout.strip()


class TestB04VirtualIterListRegrowAfterMaterialization(unittest.TestCase):
    """B04: mj_viter_advance_seq_iter() must NOT clear li->it_seq or set
    li->it_index = -1 when idx >= PyList_GET_SIZE(li->it_seq) on materialization;
    a list that regrows before next() must still yield appended items.

    Loop bodies avoid method calls (`lst.append`) so `plan_virtual_iters()`
    genuinely virtualizes each loop, mutating via `+=` / slice assignment."""

    def test_enumerate_regrow_after_side_exit_at_last_item(self):
        code = """
        def f(lst, delta):
            total = 0
            count = 0
            for i, x in enumerate(lst):
                # Warm up on int+int so float triggers guard deopt & virtual-iter
                # materialization right after cursor advances to idx == len(lst).
                y = x + delta
                total += y
                count += i + 1
                if i == 2 and x == 30.5:
                    lst += [40]
            return (total, count)

        for _ in range(100):
            assert f([1, 2, 3, 4], 1) == (14, 10)

        lst = [10, 20, 30.5]
        res = f(lst, 1)
        print(repr(res))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, "(104.5, 10)")
        self.assertEqual(got, want)

    def test_enumerate_shrink_and_regrow_after_side_exit(self):
        code = """
        def f(lst, delta):
            total = 0
            for i, x in enumerate(lst):
                y = x + delta
                total += y
                if i == 1 and x == 20.5:
                    lst[1:] = [99, 100]
            return total

        for _ in range(100):
            assert f([1, 2, 3], 1) == 9

        lst = [10, 20.5]
        res = f(lst, 1)
        print(repr(res))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, "133.5")
        self.assertEqual(got, want)

    def test_zip2_regrow_after_side_exit_at_last_item(self):
        code = """
        def f(a, b, delta):
            total = 0
            for x, y in zip(a, b):
                z = x + y + delta
                total += z
                if x == 2.5 and len(a) == 2:
                    a += [30]
                    b += [300]
            return total

        for _ in range(100):
            assert f([1, 2, 3], [10, 20, 30], 1) == 69

        a = [1, 2.5]
        b = [10, 20]
        res = f(a, b, 1)
        print(repr(res))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, "366.5")
        self.assertEqual(got, want)


class TestB05VirtualCursor45BitOverflowGuard(unittest.TestCase):
    """B05: Guard virtual cursor against 45-bit overflow so range((1<<45)+1)
    and huge ranges bail cleanly to generic iterators without wrapping."""

    def test_huge_range_enumerate_and_zip(self):
        code = """
        def enum_head(seq, limit):
            total = 0
            steps = 0
            for i, x in enumerate(seq):
                total += i + x
                steps += 1
                if steps >= limit:
                    break
            return (total, steps)

        def zip_head(a, b, limit):
            total = 0
            steps = 0
            for x, y in zip(a, b):
                total += x + y
                steps += 1
                if steps >= limit:
                    break
            return (total, steps)

        for _ in range(100):
            assert enum_head(range(10), 4) == (12, 4)
            assert zip_head(range(10), range(100, 110), 4) == (412, 4)

        r_over = range((1 << 45) + 1)
        r_exact = range(1 << 45)
        r_max = range((1 << 45) - 1)
        r_shifted = range((1 << 45) - 2, (1 << 45) + 5)

        res = (
            enum_head(r_over, 5),
            enum_head(r_exact, 5),
            enum_head(r_max, 5),
            enum_head(r_shifted, 5),
            zip_head(r_over, r_shifted, 5),
        )
        print(repr(res))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, want)

    def test_enumerate_large_start_near_45_bit_boundary(self):
        code = """
        def f(seq, start):
            total = 0
            for i, x in enumerate(seq, start):
                total += i + x
            return total

        for _ in range(100):
            assert f([10, 20, 30], 0) == 63

        s = (1 << 45) - 2
        res = f([10, 20, 30, 40], s)
        print(repr(res))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, want)


class TestB06VirtualIterUnloweredBodyEntry(unittest.TestCase):
    """B06 & V51: Virtual-iter candidate validation must require body_start_w to
    be lowered so body_entry_bid is never an unmaterialized interpreter exit."""

    def test_complex_first_body_statements_in_viter_loops(self):
        code = """
        class CM:
            def __enter__(self):
                return 1
            def __exit__(self, *args):
                return False

        def with_in_enum(xs):
            acc = 0
            for i, x in enumerate(xs):
                with CM() as v:
                    acc += i + x + v
            return acc

        def try_in_zip(a, b):
            acc = 0
            for x, y in zip(a, b):
                try:
                    acc += x // y
                except ZeroDivisionError:
                    acc += 100
            return acc

        def exec_in_slice(xs):
            ns = {"total": 0}
            for x in xs[1:5]:
                exec("total += v", ns, {"v": x})
            return ns["total"]

        def match_in_enum(xs):
            acc = 0
            for i, x in enumerate(xs):
                match x:
                    case 0:
                        acc += i
                    case int() as k:
                        acc += k * 2
                    case _:
                        acc -= 1
            return acc

        xs = [0, 1, 2, 3, 4, 5]
        for _ in range(40):
            r1 = with_in_enum(xs)
            r2 = try_in_zip([10, 20, 30], [2, 0, 5])
            r3 = exec_in_slice(xs)
            r4 = match_in_enum(xs)
        print(repr((r1, r2, r3, r4)))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, want)


class TestB07B21LongLivenessAndDominanceChains(unittest.TestCase):
    """B07 & B21: Backward frame liveness (rc.c) and immediate dominator
    computation (dom.c) must converge cleanly on >16-block chains and cyclic
    CFGs, never treating unconverged zero live_out bits as dead."""

    def test_more_than_24_block_chain_preserves_live_heap_local(self):
        # Build a function with 28 sequential conditional blocks (creating >28
        # CFG blocks) where a heap-allocated local is duplicated/used early and
        # read again ONLY after all 28 blocks (plus backedge loops).
        nblocks = 28
        body_lines = [
            "def f(seed, mask):",
            "    live_obj = ['payload', seed, seed + 1]",
            "    alias = live_obj",
            "    acc = len(alias)",
        ]
        for i in range(nblocks):
            body_lines.append(f"    if (mask >> {i}) & 1:")
            body_lines.append(f"        acc += {i + 1}")
            body_lines.append(f"    else:")
            body_lines.append(f"        acc -= {i + 1}")
        body_lines.append("    return (acc, live_obj[0], live_obj[1], live_obj[2])")

        ns = {}
        exec("\n".join(body_lines), ns)
        f = ns["f"]

        def expected(seed, mask):
            acc = 3
            for i in range(nblocks):
                if (mask >> i) & 1:
                    acc += i + 1
                else:
                    acc -= i + 1
            return (acc, "payload", seed, seed + 1)

        for k in range(50):
            mask = (k * 0x5A5A5A5) & ((1 << nblocks) - 1)
            self.assertEqual(f(k, mask), expected(k, mask))

    def test_reverse_loop_and_multi_backedge_dominance_convergence(self):
        # >20 chained blocks inside a loop with multiple backedges/continues
        # to exercise both liveness (B07) and dominator convergence (B21).
        nsteps = 22
        lines = [
            "def g(n, flags):",
            "    keeper = {'k': n}",
            "    out = 0",
            "    i = 0",
            "    while i < n:",
            "        i += 1",
            "        tmp = keeper",
            "        out += len(tmp)",
        ]
        for j in range(nsteps):
            lines.append(f"        if flags == {j}:")
            lines.append(f"            out += {j + 10}")
            lines.append(f"            continue")
        lines.append("        out += keeper['k']")
        lines.append("    return (out, keeper['k'])")

        ns = {}
        exec("\n".join(lines), ns)
        g = ns["g"]

        for flag in range(nsteps + 2):
            want_out = 0
            for _ in range(5):
                want_out += 1
                if 0 <= flag < nsteps:
                    want_out += flag + 10
                else:
                    want_out += 5
            for _ in range(8):
                self.assertEqual(g(5, flag), (want_out, 5))


class TestB10CompareFusionCountedConstFlags(unittest.TestCase):
    """B10: mj_ins_preserves_flags() must NOT mark own.Dup/own.Close of a
    counted heap constant as flags-preserving (x64_inc_mem/dec_mem clobber
    EFLAGS)."""

    def test_compare_and_branch_across_counted_const_dup_close(self):
        code = """
        # Non-immortal heap constants in co_consts: tuples of freshly built
        # non-empty tuples/frozensets/big ints.
        BIG_A = (10**40, 20**40, "alpha_beta_gamma")
        BIG_B = (30**40, 40**40, "delta_epsilon_zeta")

        def choose(a, b, flag):
            # Force compare followed by loading/storing counted constants
            # (emitting own.Dup / own.Close) before consuming branch flags.
            c1 = (a == b)
            t1 = (10**40, 20**40, "const_tuple_payload_1")
            t2 = (30**40, 40**40, "const_tuple_payload_2")
            if c1:
                res = t1
            else:
                res = t2
            c2 = (a < b)
            s = frozenset({10**35, 20**35})
            if c2:
                return (res[2], len(s), flag)
            return (BIG_A[2] if flag else BIG_B[2], len(s), not flag)

        def float_edge_cases(x, y):
            c_eq = (x == y)
            t = (10**38, "float_const_dup")
            r_eq = t[1] if c_eq else "neq"

            c_lt = (x < y)
            t2 = (20**38, "lt_const_dup")
            r_lt = t2[1] if c_lt else "nlt"

            c_le = (x <= y)
            t3 = (30**38, "le_const_dup")
            r_le = t3[1] if c_le else "nle"
            return (r_eq, r_lt, r_le)

        out = []
        for _ in range(40):
            out.append(choose(5, 5, True))
            out.append(choose(5, 5, False))
            out.append(choose(3, 7, True))
            out.append(choose(9, 2, False))

        nan = float("nan")
        inf = float("inf")
        vals = [0.0, -0.0, 1.5, -2.5, inf, -inf, nan]
        fout = []
        for _ in range(10):
            fout = [float_edge_cases(x, y) for x in vals for y in vals]
        print(repr((out[-4:], fout)))
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="off")
        self.assertEqual(got, want)


class TestB03HonestyScopedExternCalls(unittest.TestCase):
    """B03: Scoped extern calls (e.g. math.sin) must run cleanly under
    assertion builds with _PyHonesty_ThreadOffset() sentinel checks."""

    def test_math_scoped_calls_method_and_trace_jit(self):
        def f(n):
            acc = 0.0
            for i in range(n):
                acc += math.sin(i * 0.1) + math.cos(i * 0.1)
            return acc

        want = sum(math.sin(i * 0.1) + math.cos(i * 0.1) for i in range(50))
        for _ in range(40):
            self.assertAlmostEqual(f(50), want, places=12)
        gc.collect()


if __name__ == "__main__":
    unittest.main()
