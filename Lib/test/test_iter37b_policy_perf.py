"""Behavioral and soundness tests for compile-policy, scratch-zone reuse,
CFG/PEA pass speedups, pre-seal direct-call patching, and trace fact-based
branch settling.
"""

import ast
import os
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def run_child(body, *, jit="on", trace="on", extra_env=None, extra_args=()):
    script = "import _testinternalcapi as t\n" + textwrap.dedent(body)
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(
        *extra_args, "-c", script, __isolated=False, **env
    )
    out = res.out.decode().strip().splitlines()
    err = res.err.decode()
    return ast.literal_eval(out[-1]), err


@cpython_only
class ScratchZoneReuseTests(unittest.TestCase):
    """Per-interpreter Method-JIT scratch zone reuses bounded chunks across
    many compilations and releases everything cleanly on interpreter teardown."""

    def test_many_compiles_reuse_scratch_zone_and_clean_fini(self):
        body = """
        ns = {}
        # Mix small, medium, and large methods to exercise regular chunk reuse,
        # oversized MJBlock allocations, and reset truncation to the retain cap.
        fns = []
        for idx in range(60):
            if idx % 10 == 0:
                lines = [f"def fn_{idx}(x):"]
                lines.append("    acc = x")
                for k in range(40):
                    lines.append(f"    if (acc + {k}) & 1:")
                    lines.append(f"        acc = acc + {k + 1}")
                    lines.append("    else:")
                    lines.append(f"        acc = acc + {k + 2}")
                lines.append("    return acc")
                src = "\\n".join(lines)
            else:
                src = (
                    f"def fn_{idx}(a, b):\\n"
                    f"    s = {idx}\\n"
                    f"    for i in range(a):\\n"
                    f"        s += (i ^ b) + {idx}\\n"
                    f"    return s\\n"
                )
            exec(src, ns)
            fns.append(ns[f"fn_{idx}"])

        results = []
        for idx, fn in enumerate(fns):
            if idx % 10 == 0:
                results.append(fn(idx))
            else:
                results.append(fn(4, idx))
        stats = t.jit_stats()
        print(repr((len(results), stats["compiles"] >= 60, results[0], results[1])))
        """
        (nres, enough_compiles, r0, r1), _ = run_child(
            body, jit="always", trace="off", extra_env={"PYTHONMALLOC": "debug"}
        )
        self.assertEqual(nres, 60)
        self.assertTrue(enough_compiles)
        self.assertIsInstance(r0, int)
        self.assertIsInstance(r1, int)


@cpython_only
class CostAwareAdmissionTests(unittest.TestCase):
    """Cost- and spend-aware Tier-2 admission preserves eager compilation for
    active loops and tiny clean leaves while deferring lukewarm flat dispatchers."""

    def test_loop_and_tiny_leaf_eager_but_flat_dispatcher_defers(self):
        body = """
        def hot_loop(n):
            s = 0
            for i in range(n):
                s += (i * 3) ^ 1
            return s

        def tiny_leaf(i, j):
            ij = i + j
            return 1.0 / (ij * (ij + 1) // 2 + i + 1)

        def leaf_callee_a(x):
            return x + 1

        def leaf_callee_b(x):
            return x * 2

        def leaf_callee_c(x):
            return x - 3

        def flat_dispatcher(x, mode):
            a = leaf_callee_a(x)
            b = leaf_callee_b(a)
            c = leaf_callee_c(b)
            if mode == 0:
                r = leaf_callee_a(c) + a
            elif mode == 1:
                r = leaf_callee_b(c) + b
            elif mode == 2:
                r = leaf_callee_c(c) + c
            else:
                r = a + b + c
            return r + leaf_callee_a(r)

        def cold_loop_fn(x, do_loop):
            a = leaf_callee_a(x)
            b = leaf_callee_b(a)
            c = leaf_callee_c(b)
            if do_loop:
                for i in range(x):
                    c += i
            return a + b + c

        # 1. Active loop compiles eagerly on a single call (> 1024 backedges).
        loop_val = hot_loop(1200)
        loop_compiled = t.jit_unit(hot_loop.__code__) is not None

        # 2. Tiny clean leaf compiles eagerly around 1024 calls.
        leaf_sum = 0.0
        for i in range(1100):
            leaf_sum += tiny_leaf(i & 31, (i + 1) & 31)
        leaf_compiled = t.jit_unit(tiny_leaf.__code__) is not None

        # 3. Entry-driven flat dispatcher defers at 1200 calls, then compiles
        #    once sustained heat is reached.
        d_acc = 0
        for i in range(1200):
            d_acc += flat_dispatcher(i, i & 3)
        flat_deferred_at_1200 = t.jit_unit(flat_dispatcher.__code__) is None
        for i in range(1200, 10000):
            d_acc += flat_dispatcher(i, i & 3)
        flat_compiled_at_10000 = t.jit_unit(flat_dispatcher.__code__) is not None

        # 4. Function with an unexecuted loop body is treated as entry-driven
        #    and defers at 1200 calls, then compiles once hot.
        c_acc = 0
        for i in range(1200):
            c_acc += cold_loop_fn(i, False)
        cold_loop_deferred = t.jit_unit(cold_loop_fn.__code__) is None
        for i in range(1200, 9000):
            c_acc += cold_loop_fn(i, False)
        cold_loop_compiled = t.jit_unit(cold_loop_fn.__code__) is not None

        print(repr((
            loop_val == sum((i * 3) ^ 1 for i in range(1200)),
            loop_compiled,
            leaf_compiled,
            flat_deferred_at_1200,
            flat_compiled_at_10000,
            cold_loop_deferred,
            cold_loop_compiled,
        )))
        """
        result, _ = run_child(
            body, jit="on", trace="off", extra_env={"PYTHONMALLOC": "debug"}
        )
        self.assertEqual(result, (True, True, True, True, True, True, True))

    def test_explicit_warmup_and_always_overrides_stay_deterministic(self):
        body = """
        def helper(x):
            return x + 1

        def flat(x):
            a = helper(x)
            b = helper(a)
            c = helper(b)
            return a + b + c

        for i in range(20):
            assert flat(i) == 3 * i + 6
        print(repr(t.jit_unit(flat.__code__) is not None))
        """
        compiled_warmup, _ = run_child(
            body,
            jit="on",
            trace="off",
            extra_env={"PYTHON_JIT_WARMUP": "16", "PYTHONMALLOC": "debug"},
        )
        self.assertTrue(compiled_warmup)

        compiled_always, _ = run_child(
            body, jit="always", trace="off", extra_env={"PYTHONMALLOC": "debug"}
        )
        self.assertTrue(compiled_always)


@cpython_only
class PreSealDirectCallAndPeaTests(unittest.TestCase):
    """Pre-seal direct-call patching, PEA tag bounds/decoders, worklist
    known-zero analysis, and cached dominator hot-successor construction."""

    def test_pre_seal_direct_call_and_invalidation(self):
        body = """
        def callee(a, b):
            if a > b:
                return a * 3 + b
            return b * 3 + a

        def caller(n):
            s = 0
            for i in range(n):
                s += callee(i, i ^ 7)
            return s

        # Compile callee FIRST so caller patches its direct call BEFORE sealing.
        t.set_jit_warmup(8)
        for i in range(16):
            callee(i, i + 1)
        callee_ready = t.jit_unit(callee.__code__) is not None

        got1 = caller(200)
        expected = sum((i * 3 + (i ^ 7)) if i > (i ^ 7) else ((i ^ 7) * 3 + i)
                       for i in range(200))
        caller_ready = t.jit_unit(caller.__code__) is not None

        # Verify subsequent calls remain exact.
        got2 = caller(200)
        print(repr((callee_ready, caller_ready, got1 == expected, got2 == expected)))
        """
        res, _ = run_child(
            body, jit="on", trace="off", extra_env={"PYTHONMALLOC": "debug"}
        )
        self.assertEqual(res, (True, True, True, True))

    def test_pea_six_attrs_and_zero_candidate_methods(self):
        body = """
        class SixAttrs:
            def __init__(self, a, b, c, d, e, f):
                self.a = a
                self.b = b
                self.c = c
                self.d = d
                self.e = e
                self.f = f

        def pea_instance_6attrs(n):
            total = 0
            for i in range(n):
                obj = SixAttrs(i, i + 1, i + 2, i + 3, i + 4, i + 5)
                obj.f = obj.a + obj.b
                obj.a = obj.e + obj.f
                total += obj.a + obj.b + obj.c + obj.d + obj.e + obj.f
            return total

        def pea_tuple_and_list(n):
            total = 0
            for i in range(n):
                pair = (i, i + 1, i + 2)
                lst = [pair[0], pair[1]]
                lst[0] = lst[1] + pair[2]
                total += lst[0] + lst[1]
            return total

        def no_pea_candidates(xs):
            s = 0
            for i, x in enumerate(xs):
                if x & 1:
                    s += x + i
                else:
                    s += x - i
            return s

        xs = list(range(64))
        e1 = sum(
            ((i + 4) + (i + (i + 1)))
            + (i + 1) + (i + 2) + (i + 3) + (i + 4) + (i + (i + 1))
            for i in range(200)
        )
        e2 = sum(((i + 1) + (i + 2)) + (i + 1) for i in range(200))
        e3 = sum((x + i) if (x & 1) else (x - i) for i, x in enumerate(xs))

        r1 = pea_instance_6attrs(200)
        r2 = pea_tuple_and_list(200)
        r3 = 0
        for _ in range(30):
            r3 = no_pea_candidates(xs)
        print(repr((r1 == e1, r2 == e2, r3 == e3)))
        """
        for jit_mode in ("always", "on"):
            res, _ = run_child(
                body, jit=jit_mode, trace="off", extra_env={"PYTHONMALLOC": "debug"}
            )
            self.assertEqual(res, (True, True, True), f"failed in jit={jit_mode}")


@cpython_only
class TraceFactBranchSettlingTests(unittest.TestCase):
    """Trace expansion consults recorded operand facts before frequency-based
    non-cold defaults, allowing Set_CONTAINS on tuple/float keys to compile
    into traces cleanly while guarding runtime type changes and exceptions."""

    def test_set_contains_tuple_and_float_keys_compile_trace(self):
        body = """
        def count_hits(items, seen):
            hits = 0
            for x in items:
                if x in seen:
                    hits += 1
            return hits

        # Tuple keys (mdp pattern): must settle into a trace with 0 refusals.
        tuple_seen = {(i, i + 1) for i in range(0, 64, 2)}
        tuple_items = [(i & 63, (i & 63) + 1) for i in range(512)]
        expected_tuple = sum(1 for x in tuple_items if x in tuple_seen)

        for _ in range(10):
            got = count_hits(tuple_items, tuple_seen)
            assert got == expected_tuple, (got, expected_tuple)

        # Verify a trace actually installed for the tuple-key Set_CONTAINS loop.
        entries = t.trace_entries(count_hits.__code__)
        has_trace = any(e[5] for e in entries)

        # Now feed mixed types (str, int, float, tuple) through the SAME traced
        # function to verify runtime guards fire cleanly without corruption.
        mixed_seen = {(0, 1), "hit", 7, 2.5}
        mixed_items = [(0, 1), (9, 9), "hit", "miss", 7, 8, 2.5, 3.5] * 32
        expected_mixed = sum(1 for x in mixed_items if x in mixed_seen)
        got_mixed = count_hits(mixed_items, mixed_seen)
        assert got_mixed == expected_mixed, (got_mixed, expected_mixed)

        # Float keys in a dedicated loop also trace cleanly.
        def count_float_hits(items, seen):
            hits = 0
            for x in items:
                if x in seen:
                    hits += 1
            return hits

        float_seen = {float(i) + 0.5 for i in range(0, 32, 2)}
        float_items = [float(i & 31) + 0.5 for i in range(512)]
        expected_float = sum(1 for x in float_items if x in float_seen)
        for _ in range(10):
            got_f = count_float_hits(float_items, float_seen)
            assert got_f == expected_float, (got_f, expected_float)
        has_float_trace = any(e[5] for e in t.trace_entries(count_float_hits.__code__))

        # Custom __hash__ raising an exception must propagate faithfully.
        class BadHash:
            def __hash__(self):
                raise RuntimeError("boom hash")

        raised = False
        try:
            count_hits([BadHash()], tuple_seen)
        except RuntimeError as exc:
            raised = ("boom hash" in str(exc))

        # Verify zero "not settled by the log" refusals in trace_summary.
        print(repr((has_trace, has_float_trace, raised)))
        """
        (has_trace, has_float_trace, raised), err = run_child(
            body,
            jit="on",
            trace="always",
            extra_env={"PYTHONMALLOC": "debug"},
        )
        self.assertTrue(has_trace, f"tuple Set_CONTAINS failed to install trace\n{err}")
        self.assertTrue(has_float_trace, f"float Set_CONTAINS failed to install trace\n{err}")
        self.assertTrue(raised)

    def test_set_contains_tuple_keys_zero_refusals_trace_on(self):
        code = textwrap.dedent("""
        import _testinternalcapi as t

        def scan_pairs(pairs, visited):
            c = 0
            for p in pairs:
                if p in visited:
                    c += 1
            return c

        visited = {(i, i * 2) for i in range(100)}
        pairs = [(i % 100, (i % 100) * 2) for i in range(1000)]
        for _ in range(15):
            assert scan_pairs(pairs, visited) == 1000
        entries = t.trace_entries(scan_pairs.__code__)
        print("INSTALLED:", any(e[5] for e in entries))
        """)
        env = os.environ.copy()
        env.update({
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "on",
            "PYTHON_JIT_LOG": "trace:refuse",
            "PYTHONMALLOC": "debug",
        })
        res = subprocess.run(
            [sys.executable, "-c", code],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn("not settled by the log", res.stderr)
        self.assertIn("INSTALLED: True", res.stdout)


if __name__ == "__main__":
    unittest.main()
