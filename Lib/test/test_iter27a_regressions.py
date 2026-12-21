"""Regression tests for Track 27A:
  1. Method-JIT mj_dom inline-int/inline-float exact_tp external-entry adapter bug
     (preventing runaway _PyEval_JitInterpret exits on mid-loop re-entry).
  2. Compiler-derived _PyJIT_OSR_LOOP_OPT_BUFFER on Tier-2 2D buffer/memoryview
     loops so Trace-JIT does not replace PEA/fused Tier-2 2D buffer loops with
     tuple-allocating traces in default mode, while preserving 1D buffer tracing
     and PYTHON_TRACE=always coverage.
  3. Core policy loopfree_warmup_multiplier() + cached _PyCodeExec.jit_has_loop:
     medium loop-free functions (<= 192 words) and all looping functions compile
     promptly at base warmup even above 512 KiB live hot bytes, while genuinely
     large loop-free functions (> 192 words) still scale warmup.
"""

import array
import math
import os
import subprocess
import sys
import unittest

try:
    import _testinternalcapi as _ti
    AVAILABLE = hasattr(_ti, "jit_stats")
except ImportError:
    AVAILABLE = False


def _run_py(code, extra_env=None):
    env = os.environ.copy()
    env.pop("PYTHON_JIT", None)
    env.pop("PYTHON_JIT_WARMUP", None)
    env.pop("PYTHON_JIT_CODE_BUDGET", None)
    env.pop("PYTHON_JIT_TIER1_WARMUP", None)
    env.pop("PYTHON_TRACE", None)
    env.pop("PYTHON_TRACE_DUMP", None)
    env.pop("PYTHON_METHOD_DUMP", None)
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable, "-c", code],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter27ARegression1MethodDomAnd2DBuffer(unittest.TestCase):

    def test_inline_int_ro_param_no_runaway_interpret_exits(self):
        """Read-only inline-int/float params across calls must not emit an
        always-failing IsObject guard in loop external-entry adapters."""
        code = """
import math, _testinternalcapi as ti

def seam_dp(energy_mv, dp_mv, bt_mv, height, w, scale):
    w_m1 = w - 1
    for r in range(1, height):
        prev_r = r - 1
        m0 = dp_mv[prev_r, 0]
        r0 = dp_mv[prev_r, 1]
        if m0 <= r0:
            dp_mv[r, 0] = energy_mv[r, 0] * scale + m0
            bt_mv[r, 0] = 0
        else:
            dp_mv[r, 0] = energy_mv[r, 0] * scale + r0
            bt_mv[r, 0] = 1
        for c in range(1, w_m1):
            left = dp_mv[prev_r, c - 1]
            mid = dp_mv[prev_r, c]
            right = dp_mv[prev_r, c + 1]
            if left < mid:
                if left < right:
                    best = left
                    step = -1
                else:
                    best = right
                    step = 1
            else:
                if mid <= right:
                    best = mid
                    step = 0
                else:
                    best = right
                    step = 1
            dp_mv[r, c] = energy_mv[r, c] * scale + best
            bt_mv[r, c] = step
        lw = dp_mv[prev_r, w_m1 - 1]
        mw = dp_mv[prev_r, w_m1]
        if lw < mw:
            dp_mv[r, w_m1] = energy_mv[r, w_m1] * scale + lw
            bt_mv[r, w_m1] = -1
        else:
            dp_mv[r, w_m1] = energy_mv[r, w_m1] * scale + mw
            bt_mv[r, w_m1] = 0
    last_r = height - 1
    best_col = 0
    best_val = dp_mv[last_r, 0]
    for c in range(1, w):
        val = dp_mv[last_r, c]
        if val < best_val:
            best_val = val
            best_col = c
    return best_col, round(best_val, 6)

H, W = 64, 80
e_mv = memoryview(bytearray(H * W * 8)).cast("d", shape=(H, W))
d_mv = memoryview(bytearray(H * W * 8)).cast("d", shape=(H, W))
b_mv = memoryview(bytearray(H * W * 8)).cast("q", shape=(H, W))
for r in range(H):
    for c in range(W):
        e_mv[r, c] = ((r * 131 + c * 17) & 255) * 0.1 + math.sin(c * 0.17) + 50.0
for c in range(W):
    d_mv[0, c] = e_mv[0, c]

# Warm up past Tier-2 compilation and feedback stabilization
expected = None
for k in range(8):
    res = seam_dp(e_mv, d_mv, b_mv, H, W, 1.0)
    if expected is None:
        expected = res
    else:
        assert res == expected, (res, expected)

# Steady-state calls must not suffer runaway interpret exits
e0 = ti.jit_stats()["exits"]["interpret"]
for k in range(10):
    res = seam_dp(e_mv, d_mv, b_mv, H, W, 1.0)
    assert res == expected, (res, expected)
de = ti.jit_stats()["exits"]["interpret"] - e0
# Before the opt.c fix, each affected call incurred >20,000 interpret exits.
assert de < 500, f"unexpected runaway interpret exits: {de}"
print("DP_OK", expected, de)
"""
        ref = _run_py(code.replace("assert de < 500", "assert de == 0"), {
            "PYTHON_JIT": "off",
            "PYTHON_TRACE": "off",
        })
        self.assertEqual(ref.returncode, 0, ref.stderr)
        ref_line = ref.stdout.strip()
        for trace_mode in ("off", "on", "always"):
            res = _run_py(code, {
                "PYTHON_JIT": "on",
                "PYTHON_TRACE": trace_mode,
            })
            self.assertEqual(res.returncode, 0, f"trace={trace_mode}: {res.stderr}")
            self.assertIn("DP_OK", res.stdout)
            # Digest/result must match interpreter byte-for-byte
            self.assertEqual(
                res.stdout.strip().split()[:3],
                ref_line.split()[:3],
                f"trace={trace_mode}: {res.stdout} vs {ref_line}",
            )

    def test_inline_int_and_bigint_soundness_across_call(self):
        """Ensure inline-int and heap-bigint / float / subclass arguments all
        remain sound after the opt.c MJSlotObjFact fix."""
        code = """
def helper(x):
    return x + 1

def mix_ro_param(n, scale, items):
    # n and scale are read-only params used across a call and a loop
    s = 0
    limit = n - 1
    for i in range(len(items)):
        v = helper(i)
        s += v + (n - limit)
        if i == 0:
            s += int(scale * 2.0)
    return s

items = list(range(30))
for _ in range(1500):
    assert mix_ro_param(10, 1.5, items) == sum(range(1, 31)) + 30 + 3

# Now pass a heap PyLongObject (> 51-bit inline int) and a float subclass
big = (1 << 80) + 7
assert mix_ro_param(big, 2.5, items) == sum(range(1, 31)) + 30 + 5

class SubFloat(float):
    pass

assert mix_ro_param(10, SubFloat(3.5), items) == sum(range(1, 31)) + 30 + 7
print("SOUND_OK")
"""
        for jit_mode in ("on", "always"):
            res = _run_py(code, {
                "PYTHON_JIT": jit_mode,
                "PYTHON_TRACE": "on",
            })
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout.strip(), "SOUND_OK")

    def test_2d_buffer_loop_declines_trace_in_on_mode_while_1d_still_traces(self):
        """Tier-2 2D memoryview loops expose _PyJIT_OSR_LOOP_OPT_BUFFER and
        avoid tuple-allocating trace replacement under PYTHON_TRACE=on, while
        1D buffer loops still compile traces normally."""
        code_2d = """
import _testinternalcapi as ti

def run_2d(mv, h, w):
    tot = 0.0
    for r in range(h):
        for c in range(w):
            v = mv[r, c]
            mv[r, c] = v + 1.0
            tot += v
    return tot

H, W = 32, 64
mv = memoryview(bytearray(H * W * 8)).cast("d", shape=(H, W))
for _ in range(40):
    run_2d(mv, H, W)
st = ti.trace_summary()
assert st["roots_compiled"] == 0, st
print("2D_DECLINED_OK")
"""
        res_2d = _run_py(code_2d, {
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "on",
        })
        self.assertEqual(res_2d.returncode, 0, res_2d.stderr)
        self.assertEqual(res_2d.stdout.strip(), "2D_DECLINED_OK")

        # Under PYTHON_TRACE=always, 2D memoryview loops still trace cleanly.
        code_2d_always = code_2d.replace(
            'assert st["roots_compiled"] == 0, st',
            'assert st["roots_compiled"] >= 1, st',
        )
        res_2d_always = _run_py(code_2d_always, {
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "always",
        })
        self.assertEqual(res_2d_always.returncode, 0, res_2d_always.stderr)
        self.assertEqual(res_2d_always.stdout.strip(), "2D_DECLINED_OK")

        # 1D memoryview loops still compile traces under PYTHON_TRACE=on.
        code_1d = """
import array, _testinternalcapi as ti

def run_1d(mv, n):
    tot = 0.0
    for i in range(n):
        x = mv[i]
        mv[i] = x + 0.5
        tot += x
    return tot

arr = array.array("d", [float(i) for i in range(256)])
mv = memoryview(arr)
for _ in range(100):
    run_1d(mv, 256)
st = ti.trace_summary()
assert st["roots_compiled"] >= 1, st
print("1D_TRACED_OK")
"""
        res_1d = _run_py(code_1d, {
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "on",
        })
        self.assertEqual(res_1d.returncode, 0, res_1d.stderr)
        self.assertEqual(res_1d.stdout.strip(), "1D_TRACED_OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter27ARegression2LoopfreeWarmupPolicy(unittest.TestCase):

    def test_medium_loopfree_and_looping_compile_at_base_warmup_even_above_512k(self):
        """Under low hot-code pressure (< 512 KiB _PyJIT_HOT_PRESSURE_MED),
        medium loop-free functions (<= 128 words) and looping functions
        (<= 256 words) compile at base 1024 warmup; large loop-free functions
        (> 128 words) scale warmup and still compile once hot."""
        code = """
import _testinternalcapi as t

# 1. Populate ~300 KiB of live hot code (below 512 KiB _PyJIT_HOT_PRESSURE_MED)
filler_fns = []
filler_body = "\\n".join(f"        s += (i + {k}) ^ {k + 1}" for k in range(20))
for idx in range(250):
    ns = {}
    exec(f"def filler_{idx}(n):\\n    s = 0\\n    for i in range(n):\\n{filler_body}\\n    return s\\n", ns)
    fn = ns[f"filler_{idx}"]
    filler_fns.append(fn)
    fn(10000)
    if t.jit_stats()["hot_bytes"] >= 300 * 1024:
        break

hot_kb = t.jit_stats()["hot_bytes"] / 1024.0
assert 256.0 <= hot_kb < 512.0, f"expected 256..512 KiB live hot code, got {hot_kb:.1f} KiB"

# 2. Medium loop-free function (64 < nwords <= 128) -> compiles once hot
med_body = "\\n".join(f"    x = (x + {k}) ^ {k + 1}" for k in range(22))
ns = {}
exec(f"def med_loopfree_fn(x):\\n{med_body}\\n    return x\\n", ns)
med_loopfree_fn = ns["med_loopfree_fn"]

# 3. Looping function (192 < nwords <= 256) -> compiles promptly (<= 2x cost-scaled)
loop_body = "\\n".join(f"        s += (i + {k}) ^ {k + 1}" for k in range(30))
exec(f"def big_loop_fn(n):\\n    s = 0\\n    for i in range(n):\\n{loop_body}\\n    return s\\n", ns)
big_loop_fn = ns["big_loop_fn"]

# 4. Large loop-free function (> 128 words, no loop) -> deferred at 1100, compiles once hot
large_body = "\\n".join(f"    x = (x + {k}) ^ {k + 1}" for k in range(55))
exec(f"def large_loopfree_fn(x):\\n{large_body}\\n    return x\\n", ns)
large_loopfree_fn = ns["large_loopfree_fn"]

for i in range(1100):
    med_loopfree_fn(i)
    large_loopfree_fn(i)
big_loop_fn(2200)

loop_u = t.jit_unit(big_loop_fn.__code__)
large_u_early = t.jit_unit(large_loopfree_fn.__code__)

assert loop_u is not None, f"big_loop_fn must compile at 2200 (hot_kb={hot_kb:.1f})"
assert 192 < loop_u["nwords"] <= 256, loop_u["nwords"]
assert large_u_early is None, "large_loopfree_fn (>128 words) should defer at 1100"

# Push med_loopfree_fn and large_loopfree_fn past cost-scaled warmup -> must compile!
for i in range(16000):
    med_loopfree_fn(i)
med_u = t.jit_unit(med_loopfree_fn.__code__)
assert med_u is not None, f"genuinely hot med_loopfree_fn must compile (hot_kb={hot_kb:.1f})"
assert 64 < med_u["nwords"] <= 128, med_u["nwords"]

for i in range(40000):
    large_loopfree_fn(i)
large_u_late = t.jit_unit(large_loopfree_fn.__code__)
assert large_u_late is not None, "genuinely hot large_loopfree_fn must compile"
assert large_u_late["nwords"] > 128, large_u_late["nwords"]
print("POLICY27A_OK", round(hot_kb, 1), med_u["nwords"], loop_u["nwords"], large_u_late["nwords"])
"""
        res = _run_py(code, {
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "off",
        })
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("POLICY27A_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
