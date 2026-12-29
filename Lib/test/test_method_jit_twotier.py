"""Tests for direct Tier-2 Method-JIT compilation and legacy tier1 CLI validation.

Tier-1 baseline promotion policy was removed in the Method-JIT policy overhaul;
Method-JIT now compiles hot code directly to Tier-2 with calibrated linear
payback admission. These tests verify direct Tier-2 compilation across loops,
generators, recursion, and polymorphic deopt recovery, as well as CLI/env
validation of the retained tier1 config knobs.
"""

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

    def test_direct_tier2_compilation_and_manual_compile(self):
        direct_script = """
            import _testinternalcapi as t

            def tt_default_fn(x):
                return x * 5 + 7

            def main():
                res1 = list(map(tt_default_fn, range(15000)))
                assert res1[-1] == 14999 * 5 + 7
                u1 = t.jit_unit(tt_default_fn.__code__)
                assert u1 is not None and u1["published"], u1
                assert u1["compiles"] == 1 and u1["deopts"] == 0, u1

                res2 = list(map(tt_default_fn, range(5000)))
                assert res2[-1] == 4999 * 5 + 7
                u2 = t.jit_unit(tt_default_fn.__code__)
                assert u2 is not None and u2["published"], u2
                assert u2["compiles"] == 1 and u2["deopts"] == 0, u2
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

    def test_direct_tier2_loop_generator_recursion_and_deopt_recovery(self):
        script = """
            import _testinternalcapi as t

            def tt_loop(n):
                s = 0
                for i in range(n):
                    s += i
                return s

            def tt_gen(n):
                for i in range(n):
                    yield i * 2 + 1

            def tt_rec(n):
                if n <= 1:
                    return 1
                return n + tt_rec(n - 1)

            def tt_poly(x, y):
                return x + y

            assert tt_loop(20000) == 20000 * 19999 // 2
            assert t.jit_unit(tt_loop.__code__) is not None

            assert sum(tt_gen(20000)) == sum(i * 2 + 1 for i in range(20000))
            assert t.jit_unit(tt_gen.__code__) is not None

            for _ in range(1500):
                assert tt_rec(15) == 120
            assert t.jit_unit(tt_rec.__code__) is not None

            for i in range(15000):
                assert tt_poly(i, 1) == i + 1
            for i in range(100):
                assert tt_poly(float(i), 0.5) == i + 0.5
                assert tt_poly("a", "b") == "ab"
            for i in range(5000):
                assert tt_poly(i, 2) == i + 2
                assert tt_poly(1.5, 2.5) == 4.0
            u = t.jit_unit(tt_poly.__code__)
            assert u is not None and u["published"], u
            print("OK")
        """
        res = run_twotier(script, extra_args=["-X", "method_dump=summary"])
        self.assertEqual(res.out.decode().strip(), "OK")
        for fn in ("tt_loop", "tt_gen", "tt_rec", "tt_poly"):
            entries = parse_summary_lines(res.err.decode(), fn)
            self.assertTrue(entries, f"expected summary for {fn}")
            self.assertTrue(all(e["tier"] == 2 for e in entries), (fn, entries))

    def test_tier1_disabled_and_config_validation(self):
        script = """
            import _testinternalcapi as t

            def tt_disabled(x):
                return x + 1

            for i in range(400):
                assert tt_disabled(i) == i + 1
            assert t.jit_unit(tt_disabled.__code__) is None
            for i in range(15000):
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


if __name__ == "__main__":
    unittest.main()
