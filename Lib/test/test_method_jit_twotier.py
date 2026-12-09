"""Tests for the two-tier Method JIT (Tier-1 baseline -> Tier-2 optimized)."""

import re
import subprocess
import sys
import textwrap
import unittest
from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


def run_twotier(code, *, extra_args=(), env_extra=None):
    env = {"PYTHON_JIT": "on", "PYTHON_TRACE": "off", "__isolated": False}
    if env_extra:
        env.update(env_extra)
    return script_helper.assert_python_ok(
        *extra_args, "-c", textwrap.dedent(code), **env
    )


def parse_summary_lines(stderr_text, func_name):
    """Extract summary dicts from method_dump=summary output."""
    pat = re.compile(
        rf"\[method-jit\] {re.escape(func_name)}(?: \([^)]*\))? "
        rf"words=(\d+) lowered=(\d+)/(\d+) blocks=\d+\(\d+/\d+\) "
        rf"hot=(\d+) cold=(\d+) miss_copies=(\d+) sites=(\d+) "
        rf"pea_tuples=(\d+) tier=(\d+)"
    )
    out = []
    for line in stderr_text.splitlines():
        m = pat.search(line)
        if m:
            out.append({
                "words": int(m.group(1)),
                "hot": int(m.group(4)),
                "cold": int(m.group(5)),
                "miss_copies": int(m.group(6)),
                "sites": int(m.group(7)),
                "pea_tuples": int(m.group(8)),
                "tier": int(m.group(9)),
            })
    return out


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitTwoTier(unittest.TestCase):

    def test_entry_promotion_and_immediate_reclaim(self):
        script = """
            import _testinternalcapi as t

            def leaf_callee(x):
                return x * 3 + 1

            def tt_entry_fn(x, y):
                return leaf_callee(x) + leaf_callee(y)

            def main():
                # Warm past Tier-1 (64) but below Tier-2 promotion (64 + 128)
                for i in range(90):
                    assert tt_entry_fn(i, i + 1) == 6 * i + 5
                u1 = t.jit_unit(tt_entry_fn.__code__)
                assert u1 is not None and u1["published"], u1
                assert u1["compiles"] == 1, u1
                assert u1["deopts"] == 0, u1

                # Push past Tier-2 promotion (128 more calls)
                for i in range(200):
                    assert tt_entry_fn(i, i + 1) == 6 * i + 5
                u2 = t.jit_unit(tt_entry_fn.__code__)
                assert u2 is not None and u2["published"], u2
                assert u2["compiles"] == 2, u2
                assert u2["deopts"] == 0, u2
                # Non-recursive promotion reclaims Tier-1 synchronously
                assert t.jit_stats()["dead"] == 0
                print("OK")

            main()
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={
                "PYTHON_METHOD_FILTER": "tt_entry_fn",
                "PYTHON_JIT_TIER1_WARMUP": "64",
                "PYTHON_JIT_TIER2_PROMOTE": "128",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        entries = parse_summary_lines(res.err.decode(), "tt_entry_fn")
        self.assertEqual([e["tier"] for e in entries], [1, 2], entries)

    def test_backedge_promotion_and_osr_trace(self):
        script = """
            import _testinternalcapi as t

            def tt_loop_fn(n):
                s = 0
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            # 100 iterations: enters Tier-1 at 64, still in Tier-1 (promote=400, 36*8=288<400)
            assert tt_loop_fn(100) == 4950
            u1 = t.jit_unit(tt_loop_fn.__code__)
            assert u1 is not None and u1["published"]
            assert u1["compiles"] == 1
            assert u1["deopts"] == 0
            # Tier-1 does not attach OSR trace sites
            assert len(t.trace_entries(tt_loop_fn.__code__)) == 0

            # Single long call promotes mid-loop via Jump.Warm and attaches OSR trace
            assert tt_loop_fn(2000) == 1999000
            u2 = t.jit_unit(tt_loop_fn.__code__)
            assert u2 is not None and u2["published"]
            assert u2["compiles"] == 2
            assert u2["deopts"] == 0
            assert t.jit_stats()["dead"] == 0
            entries = t.trace_entries(tt_loop_fn.__code__)
            assert len(entries) == 1 and entries[0][4] and entries[0][5], entries
            print("OK")
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={
                "PYTHON_TRACE": "on",
                "PYTHON_METHOD_FILTER": "tt_loop_fn",
                "PYTHON_JIT_TIER1_WARMUP": "64",
                "PYTHON_JIT_TIER2_PROMOTE": "400",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        entries = parse_summary_lines(res.err.decode(), "tt_loop_fn")
        self.assertEqual([e["tier"] for e in entries], [1, 2], entries)
        self.assertEqual(entries[0]["sites"], 0)
        self.assertEqual(entries[1]["sites"], 1)

    def test_generator_resume_promotion_and_refcounts(self):
        script = """
            import gc, weakref, _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            def tt_gen_inner(items):
                for x in items:
                    yield x.v + 1

            def tt_gen_deleg(items):
                yield from tt_gen_inner(items)

            def main():
                refs = []
                for _ in range(220):
                    objs = [Box(i) for i in range(6)]
                    refs.extend(weakref.ref(o) for o in objs)
                    assert list(tt_gen_deleg(objs)) == [1, 2, 3, 4, 5, 6]
                    del objs

                u = t.jit_unit(tt_gen_deleg.__code__)
                assert u is not None and u["published"], u
                assert u["compiles"] == 2 and u["deopts"] == 0, u
                gc.collect()
                assert all(r() is None for r in refs)
                print("OK")

            main()
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={
                "PYTHON_METHOD_FILTER": "tt_gen_deleg",
                "PYTHON_JIT_TIER1_WARMUP": "64",
                "PYTHON_JIT_TIER2_PROMOTE": "100",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        entries = parse_summary_lines(res.err.decode(), "tt_gen_deleg")
        self.assertEqual([e["tier"] for e in entries], [1, 2], entries)

    def test_recursive_promotion_safe_reclaim(self):
        script = """
            import _testinternalcapi as t

            def tt_recurse(n):
                if n <= 0:
                    return 0
                return 1 + tt_recurse(n - 1)

            def main():
                # Short warm calls so return/add sites specialize before Tier-1
                for _ in range(10):
                    assert tt_recurse(4) == 4
                for _ in range(4):
                    assert tt_recurse(80) == 80

                u = t.jit_unit(tt_recurse.__code__)
                assert u is not None and u["published"], u
                assert u["compiles"] == 2, u
                assert u["deopts"] == 0, u
                t.trace_reclaim()
                assert t.jit_stats()["dead"] == 0
                print("OK")

            main()
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={
                "PYTHON_METHOD_FILTER": "tt_recurse",
                "PYTHON_JIT_TIER1_WARMUP": "64",
                "PYTHON_JIT_TIER2_PROMOTE": "64",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        entries = parse_summary_lines(res.err.decode(), "tt_recurse")
        self.assertEqual([e["tier"] for e in entries], [1, 2], entries)

    def test_tier1_miss_and_deopt_recovery(self):
        script = """
            import _testinternalcapi as t

            def tt_poly(x, y):
                return x + y

            # Compile at Tier-1 specialized for int
            for i in range(60):
                assert tt_poly(i, 1) == i + 1
            u1 = t.jit_unit(tt_poly.__code__)
            assert u1 is not None and u1["compiles"] == 1

            # Trigger misses with floats and strings during Tier-1
            for i in range(30):
                assert tt_poly(float(i), 0.5) == i + 0.5
                assert tt_poly("a", "b") == "ab"

            # Re-warm into Tier-2
            for i in range(1100):
                assert tt_poly(i, 2) == i + 2
                assert tt_poly(1.5, 2.5) == 4.0
            u2 = t.jit_unit(tt_poly.__code__)
            assert u2 is not None and u2["published"]
            print("OK")
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={
                "PYTHON_METHOD_FILTER": "tt_poly",
                "PYTHON_JIT_TIER1_WARMUP": "32",
                "PYTHON_JIT_TIER2_PROMOTE": "5000",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        entries = parse_summary_lines(res.err.decode(), "tt_poly")
        self.assertEqual(entries[0]["tier"], 1, entries)
        self.assertEqual(entries[-1]["tier"], 2, entries)

    def test_tier1_budget_cap_and_large_function_bypass(self):
        script = """
            import _testinternalcapi as t

            # 1. Small Tier-1 budget: functions compile at Tier-1 until the
            #    budget is saturated, then later functions bypass Tier-1.
            fns = []
            for k in range(30):
                ns = {}
                exec(f"def tt_cap_{k}(x):\\n    return x + {k} + 1 + 2 + 3 + 4\\n", ns)
                fn = ns[f"tt_cap_{k}"]
                for i in range(80):
                    fn(i)
                fns.append(fn)
            compiled_t1 = [f for f in fns if t.jit_unit(f.__code__) is not None]
            bypassed = [f for f in fns if t.jit_unit(f.__code__) is None]
            assert len(compiled_t1) >= 1, len(compiled_t1)
            assert len(bypassed) >= 1, len(bypassed)
            # A bypassed function still compiles at Tier-2 once it hits 1024
            target = bypassed[0]
            for i in range(1050):
                target(i)
            assert t.jit_unit(target.__code__) is not None

            # 2. Large function (>512 words) bypasses Tier-1 directly
            body = "\\n".join(f"    s += x + {k}" for k in range(320))
            ns = {}
            exec(f"def tt_big(x):\\n    s = 0\\n{body}\\n    return s\\n", ns)
            tt_big = ns["tt_big"]
            for i in range(80):
                tt_big(1)
            assert t.jit_unit(tt_big.__code__) is None
            for i in range(1050):
                tt_big(1)
            assert t.jit_unit(tt_big.__code__) is not None
            print("OK")
        """
        res = run_twotier(
            script,
            extra_args=["-S", "-X", "method_dump=summary"],
            env_extra={
                "PYTHON_METHOD_FILTER": "tt_",
                "PYTHON_JIT_TIER1_WARMUP": "64",
                "PYTHON_JIT_TIER2_PROMOTE": "5000",
                "PYTHON_JIT_TIER1_CODE_BUDGET": "12288",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertEqual([e["tier"] for e in parse_summary_lines(err, "tt_big")], [2])
        self.assertIn("tier=1", err)

    def test_always_and_manual_compile_use_tier2(self):
        script = """
            import _testinternalcapi as t

            def tt_direct(x):
                return x * 2 + 3

            assert tt_direct(10) == 23
            assert t.jit_unit(tt_direct.__code__) is not None
            print("OK")
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={
                "PYTHON_JIT": "always",
                "PYTHON_METHOD_FILTER": "tt_direct",
            },
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        self.assertEqual(
            [e["tier"] for e in parse_summary_lines(res.err.decode(), "tt_direct")],
            [2],
        )

        manual = """
            import _testinternalcapi as t

            def tt_manual(x):
                return x * 2 + 3

            assert t.jit_compile(tt_manual.__code__)
            assert tt_manual(10) == 23
            print("OK")
        """
        res2 = run_twotier(
            manual,
            extra_args=["-X", "method_dump=summary"],
            env_extra={"PYTHON_METHOD_FILTER": "tt_manual"},
        )
        self.assertEqual(res2.out.decode().strip(), "OK")
        self.assertEqual(
            [e["tier"] for e in parse_summary_lines(res2.err.decode(), "tt_manual")],
            [2],
        )

    def test_tier1_disabled_and_config_validation(self):
        script = """
            import _testinternalcapi as t

            def tt_disabled(x):
                return x + 1

            for i in range(400):
                assert tt_disabled(i) == i + 1
            assert t.jit_unit(tt_disabled.__code__) is None
            for i in range(700):
                assert tt_disabled(i) == i + 1
            assert t.jit_unit(tt_disabled.__code__) is not None
            print("OK")
        """
        res = run_twotier(
            script,
            extra_args=["-X", "method_dump=summary", "-X", "jit_tier1_warmup=0"],
            env_extra={"PYTHON_METHOD_FILTER": "tt_disabled"},
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        self.assertEqual(
            [e["tier"] for e in parse_summary_lines(res.err.decode(), "tt_disabled")],
            [2],
        )

        for bad_args, bad_env, expected in [
            (["-X", "jit_tier1_warmup=abc"], {}, b"jit_tier1_warmup"),
            (["-X", "jit_tier1_warmup=999999999999"], {}, b"jit_tier1_warmup"),
            (["-X", "jit_tier2_promote=0"], {}, b"jit_tier2_promote"),
            (["-X", "jit_tier1_code_budget=-1"], {}, b"jit_tier1_code_budget"),
            ([], {"PYTHON_JIT_TIER1_WARMUP": "-5"}, b"PYTHON_JIT_TIER1_WARMUP"),
            ([], {"PYTHON_JIT_TIER1_WARMUP": "999999999999"}, b"PYTHON_JIT_TIER1_WARMUP"),
            ([], {"PYTHON_JIT_TIER2_PROMOTE": "0"}, b"PYTHON_JIT_TIER2_PROMOTE"),
            ([], {"PYTHON_JIT_TIER1_CODE_BUDGET": "12x"}, b"PYTHON_JIT_TIER1_CODE_BUDGET"),
        ]:
            proc = subprocess.run(
                [sys.executable, "-X", "jit=on", *bad_args, "-c", "pass"],
                env={**bad_env, "PATH": ""},
                capture_output=True,
            )
            self.assertNotEqual(proc.returncode, 0, (bad_args, bad_env))
            self.assertIn(expected, proc.stderr)

    def test_default_direct_tier2_and_optin_twotier(self):
        # Default policy (jit_tier1_warmup=0): compiles directly to Tier-2 at 1024
        # with zero double-compiles.
        direct_script = """
            import _testinternalcapi as t

            def tt_default_fn(x):
                return x * 5 + 7

            def main():
                res1 = list(map(tt_default_fn, range(1100)))
                assert res1[-1] == 1099 * 5 + 7
                u1 = t.jit_unit(tt_default_fn.__code__)
                assert u1 is not None and u1["published"], u1
                assert u1["compiles"] == 1 and u1["deopts"] == 0, u1

                res2 = list(map(tt_default_fn, range(2100)))
                assert res2[-1] == 2099 * 5 + 7
                u2 = t.jit_unit(tt_default_fn.__code__)
                assert u2 is not None and u2["published"], u2
                assert u2["compiles"] == 1 and u2["deopts"] == 0, u2
                assert t.jit_stats()["dead"] == 0
                print("OK")

            main()
        """
        res = run_twotier(
            direct_script,
            extra_args=["-X", "method_dump=summary"],
            env_extra={"PYTHON_METHOD_FILTER": "tt_default_fn"},
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        entries = parse_summary_lines(res.err.decode(), "tt_default_fn")
        self.assertEqual([e["tier"] for e in entries], [2], entries)

        # Explicit opt-in two-tier (1024 -> 2048): compiles Tier-1 then promotes to Tier-2.
        optin_script = """
            import _testinternalcapi as t

            def tt_optin_fn(x):
                return x * 5 + 7

            def main():
                res1 = list(map(tt_optin_fn, range(1100)))
                assert res1[-1] == 1099 * 5 + 7
                u1 = t.jit_unit(tt_optin_fn.__code__)
                assert u1 is not None and u1["published"], u1
                assert u1["compiles"] == 1 and u1["deopts"] == 0, u1

                res2 = list(map(tt_optin_fn, range(2100)))
                assert res2[-1] == 2099 * 5 + 7
                u2 = t.jit_unit(tt_optin_fn.__code__)
                assert u2 is not None and u2["published"], u2
                assert u2["compiles"] == 2 and u2["deopts"] == 0, u2
                assert t.jit_stats()["dead"] == 0
                print("OK")

            main()
        """
        res2 = run_twotier(
            optin_script,
            extra_args=["-X", "method_dump=summary",
                        "-X", "jit_tier1_warmup=1024",
                        "-X", "jit_tier2_promote=2048"],
            env_extra={"PYTHON_METHOD_FILTER": "tt_optin_fn"},
        )
        self.assertEqual(res2.out.decode().strip(), "OK")
        entries2 = parse_summary_lines(res2.err.decode(), "tt_optin_fn")
        self.assertEqual([e["tier"] for e in entries2], [1, 2], entries2)


if __name__ == "__main__":
    unittest.main()
