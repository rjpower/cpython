"""Tests for Track 43E: Trace Profitability Attribution & Window-Local Exit Accounting.

Covers:
1. Window-local exit delta accounting:
   - Early warmup unlinked exits (e.g. before side traces link or early guard
     misses) do not poison steady-state profitability in later windows once the
     tree stabilizes on fast method-linked loop completions.
   - Conversely, a long history of cheap method-linked completions does not
     hide a later phase change into genuine speculative guard-failure thrash.
2. Productive finite-trip method-linked loop completions:
   - Both top-level and enclosed/nested finite-trip loops (e.g. 9-10 iters/trip
     with fast method-linked terminal exits) are not misclassified as thrash at
     the 128-exit mean-trip checkpoint or at steady-state 256-exit windows.
3. Unstable loop backoff, retirement-count preservation, and OSR gate bypass:
   - First thrash retirement enters exponential-backoff cooldown (allowing
     phase-change recovery); repeated thrash without sustained steady-state
     profitability preserves `retired` across cooldown and graduates to a
     permanent blacklist that bypasses the OSR gate.
4. Structured per-tree retirement diagnostics in `-X trace_dump=summary`:
   - Verifies machine-parseable `Retirements (N):` rows with `win=`, `reason=`,
     `window_iters=`, `window_unlinked=`, `(method=... terminal=... expensive=...)`,
     `window_linked=`, `mat_frames=`, `min_iters=`, `dom_word=`, `retired=`,
     and `trace=`.
"""

import ast
import re
import textwrap
import unittest

from test.support import cpython_only, import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_entries"):
    raise unittest.SkipTest("tracing is compiled out")


RETIREMENT_RE = re.compile(
    r"^\s*win=(?P<win>\d+)\s+"
    r"reason=(?P<reason>[a-z_]+)\s+"
    r"window_iters=(?P<window_iters>\d+)\s+"
    r"window_unlinked=(?P<window_unlinked>\d+)\s+"
    r"\(method=(?P<method>\d+)\s+terminal=(?P<terminal>\d+)\s+"
    r"expensive=(?P<expensive>\d+)\)\s+"
    r"window_linked=(?P<window_linked>\d+)\s+"
    r"(?:switch_exits=(?P<switch_exits>\d+)\s+)?"
    r"mat_frames=(?P<mat_frames>\d+)\s+"
    r"min_iters=(?P<min_iters>\d+)\s+"
    r"dom_word=(?P<dom_word>\d+)\((?P<dom_count>\d+)\)\s+"
    r"total_iters=(?P<total_iters>\d+)\s+"
    r"sides=(?P<sides>\d+)\s+"
    r"bytes=(?P<bytes>\d+)\s+"
    r"retired=(?P<retired>\d+)\s+"
    r"trace=(?P<trace>.+)$"
)


def run_child(body, *, jit="on", trace="on", extra_args=()):
    script = "import _testinternalcapi as t\n" + textwrap.dedent(body)
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if jit == "on":
        env["PYTHON_JIT_WARMUP"] = "512"
    res = script_helper.assert_python_ok(*extra_args, "-c", script, **env)
    out = res.out.decode().strip().splitlines()
    err = res.err.decode()
    return ast.literal_eval(out[-1]), err


def parse_retirements(stderr_text):
    rows = []
    for line in stderr_text.splitlines():
        m = RETIREMENT_RE.match(line)
        if m:
            row = m.groupdict()
            for k in (
                "win", "window_iters", "window_unlinked", "method",
                "terminal", "expensive", "window_linked", "mat_frames",
                "min_iters", "dom_word", "dom_count", "total_iters",
                "sides", "bytes", "retired",
            ):
                row[k] = int(row[k])
            rows.append(row)
    return rows


@cpython_only
class TraceProfitabilityTests(unittest.TestCase):

    def test_early_warmup_exits_do_not_poison_steady_state(self):
        # During Window 0, a healthy loop takes a burst of unlinked warmup
        # exits (side-trace discovery + temporary type/branch misses) while
        # still completing enough iterations to survive Window 0.  Once sides
        # link and the loop enters steady-state ~10-iteration finite trips
        # exiting via its pre-linked method exit, later 256-exit windows must
        # evaluate only window-local deltas (method=256, expensive=0) and keep
        # the tree alive with zero thrash retirements.
        body = """
        def work(xs):
            s = 0
            for x in xs:
                if x % 10 == 0:
                    s += x * 2
                else:
                    s += x
            return s

        # Compile root trace on long homogeneous run (past Method + Trace warmup).
        long_plain = [i * 10 + 1 for i in range(60)]
        r = 0
        for _ in range(80):
            r += work(long_plain)

        # Window 0 warmup: attach a side trace for the 10% branch and also
        # incur ~60 slow type-guard exits (int followed by float so the trace
        # is entered on iter 1 and exits on the float guard) while keeping
        # Window 0 iterations high enough to survive Window 0.
        long_mix = list(range(60))
        for _ in range(60):
            r += work(long_mix)
        float_miss = [1, 2.5, 3.5]
        for _ in range(60):
            r += int(work(float_miss))
            r += work(long_plain)

        # Steady state across multiple full 256-exit windows: finite 10-item
        # int lists exiting strictly through the fast method-linked loop end
        # (with the 10% branch covered by the linked side trace).
        steady = list(range(1, 11))
        for _ in range(900):
            r += work(steady)

        entries = t.trace_entries(work.__code__)
        summary = t.trace_summary()
        print(repr((r, entries, summary)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        entries, summary = got[1], got[2]
        COMPILED = 2
        self.assertTrue(
            any(e[1] == COMPILED and e[5] for e in entries),
            f"expected steady-state tree to stay COMPILED: {entries}\n{err}",
        )
        self.assertEqual(summary["aborts"].get("thrash", 0), 0, err)
        self.assertEqual(parse_retirements(err), [])

    def test_finite_trip_nested_method_linked_loop_not_misclassified(self):
        # Productive finite-trip inner loop (~9 iterations per outer step,
        # modeled after nested numeric kernels) with a bridged side trace and
        # fast method-linked completion must not be retired as thrash and must
        # produce identical results across all trace stress modes.
        body = """
        def nested_kernel(pairs, nsteps):
            acc = 0.0
            for _ in range(nsteps):
                for a, b in pairs:
                    d = a - b
                    acc += d * d
            return acc

        pairs = [(float(i), float(i) * 0.5 + 1.0) for i in range(9)]
        # Warm past compilation and run across multiple 256-exit windows.
        total = nested_kernel(pairs, 1200)
        entries = t.trace_entries(nested_kernel.__code__)
        summary = t.trace_summary()
        print(repr((round(total, 6), entries, summary)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        entries, summary = got[1], got[2]
        COMPILED = 2
        self.assertTrue(
            any(e[1] == COMPILED and e[5] for e in entries),
            f"expected nested finite-trip tree to stay COMPILED: {entries}\n{err}",
        )
        self.assertEqual(summary["aborts"].get("thrash", 0), 0, err)

        for mode in ("always", "exits", "deopt"):
            m_got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(m_got[0], want[0], f"mismatch in trace={mode}")

    def test_mean_trip_checkpoint_respects_method_linked_completions(self):
        # A productive ~9-iteration loop that hits a few slow exits before
        # w == 128 must not be spuriously killed by an unweighted 12 * 128
        # threshold when the bulk of its 128 exits are fast method-linked
        # loop completions.
        body = """
        def nine_trip(xs):
            s = 0
            for x in xs:
                s += x * 3 + 1
            return s

        # Compile on a warm run (past Method + Trace warmup), then execute
        # 9-item lists with occasional float calls so _PyTrace_TreeExit is
        # entered around w == 128.
        long_xs = list(range(50))
        r = 0
        for _ in range(80):
            r += nine_trip(long_xs)

        short9 = list(range(9))
        float9 = [float(i) for i in range(9)]
        for k in range(400):
            if k % 31 == 0:
                r += int(nine_trip(float9))
            else:
                r += nine_trip(short9)

        entries = t.trace_entries(nine_trip.__code__)
        summary = t.trace_summary()
        print(repr((r, entries, summary)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        entries, summary = got[1], got[2]
        COMPILED = 2
        self.assertTrue(
            any(e[1] == COMPILED and e[5] for e in entries),
            f"expected 9-trip method-linked loop to survive: {entries}\n{err}",
        )
        self.assertEqual(summary["aborts"].get("thrash", 0), 0, err)

    def test_phase_change_to_speculative_thrash_caught_and_attributed(self):
        # A tree with a large history of healthy cheap method-linked windows
        # must NOT hide a sudden phase change into unlinked speculative guard
        # failures: window-local accounting detects the bad window promptly
        # and records structured retirement diagnostics in -X trace_dump=summary.
        body = """
        def phase_loop(xs):
            s = 0
            for x in xs:
                if x < 0:
                    break
                s += x + 1
            return s

        # Phase 1: build up multiple healthy 256-exit windows (> 800 cheap
        # method-linked completions with x >= 0).
        r = 0
        good = list(range(1, 31))
        for _ in range(900):
            r += phase_loop(good)
        mid_summary = t.trace_summary()

        # Phase 2: switch to inputs that enter the trace on iter 0 -> 1 and
        # fail the `x < 0` guard on iter 1, exiting via slow recovery and
        # breaking out with zero steady-state iterations.
        bad = [1, -1, 2]
        for _ in range(400):
            r += phase_loop(bad)
        end_summary = t.trace_summary()
        print(repr((r, mid_summary, end_summary)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        mid_summary, end_summary = got[1], got[2]
        self.assertEqual(mid_summary["aborts"].get("thrash", 0), 0)
        self.assertGreaterEqual(end_summary["aborts"].get("thrash", 0), 1)
        rows = parse_retirements(err)
        self.assertGreaterEqual(len(rows), 1, f"expected Retirements row:\n{err}")
        row = rows[0]
        self.assertGreater(row["win"], 0)
        self.assertEqual(row["reason"], "low_iters")
        self.assertGreater(row["expensive"], 0)
        self.assertEqual(row["window_unlinked"], row["method"] + row["expensive"])
        self.assertIn("phase_loop", row["trace"])

    def test_unstable_loop_backs_off_graduates_and_bypasses_osr_gate(self):
        # A genuinely unstable loop retires into cooldown on its first failure,
        # preserves its retirement counter across cooldown expiry, and
        # graduates to a permanent blacklist with bypassed OSR gate on a second
        # consecutive failure — avoiding unbounded compile/thrash cycles.
        body = """
        def unstable(xs):
            s = 0
            for x in xs:
                s += x * 2 + 1
            return s

        class OddInt:
            def __init__(self, v):
                self.v = v
            def __mul__(self, other):
                return self.v * other

        # 1st compile on long int list (past Method + Trace warmup), then
        # thrash on custom objects (iter 0 is int so Method JIT takes the OSR
        # backedge into the trace, iter 1 fails the int guard, and iter 2/3
        # reset x to an uncounted int so Method JIT rejoins before deopt).
        r = 0
        warm = list(range(30))
        bad = [1, OddInt(2), 3, 4]
        for _ in range(55):
            r += unstable(warm)
        for _ in range(300):
            r += unstable(bad)
        s1 = t.trace_summary()

        # Burn just past the 1st 16384-backedge cooldown with warm trips so it
        # recompiles a second time, then immediately thrash in win=0 again.
        warm_want = unstable(warm)
        for _ in range(600):
            assert unstable(warm) == warm_want
            if any(e[1] == 2 for e in t.trace_entries(unstable.__code__)):
                break
        for _ in range(300):
            r += unstable(bad)
        s2 = t.trace_summary()
        e2 = t.trace_entries(unstable.__code__)

        # Burn way past 65536 backedges: graduated entry must stay permanently
        # blacklisted with zero additional compiles or thrash unlinks.
        for _ in range(3000):
            r += unstable(warm)
        s3 = t.trace_summary()
        entries = t.trace_entries(unstable.__code__)
        print(repr((r, s1, s2, s3, e2, entries)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        s1, s2, s3, e2, entries = got[1], got[2], got[3], got[4], got[5]
        self.assertEqual(s1["aborts"].get("thrash", 0), 1)
        self.assertEqual(s2["aborts"].get("thrash", 0), 2)
        self.assertEqual(s3["aborts"].get("thrash", 0), 2)
        self.assertEqual([e[4] for e in entries], [e[4] for e in e2])
        self.assertGreaterEqual(s3["gates_bypassed"], 1)
        BLACKLISTED = 3
        self.assertTrue(all(e[1] == BLACKLISTED for e in entries), entries)

        rows = parse_retirements(err)
        self.assertEqual(len(rows), 2, f"expected 2 retirement rows:\n{err}")
        self.assertEqual(rows[0]["retired"], 1)
        self.assertEqual(rows[1]["retired"], 2)
        for row in rows:
            self.assertIn(row["reason"],
                          ("fast_thrash_zero", "fast_thrash_heavy",
                           "early_thrash", "mean_trip", "low_iters",
                           "low_trip_dispatch"))
            self.assertIn("unstable", row["trace"])

    def test_linked_churn_retires_with_structured_attribution(self):
        # A non-numeric trace tree whose linked side exits + method exits push
        # Checkpoint 2's weighted requirement (16 * expensive + 4 * method +
        # 1 * linked_non_numeric) above completed iterations retires cleanly
        # with reason=low_iters and exact window-local attribution.
        body = """
        def churn_loop(keys, table, out):
            ap = out.append
            for k in keys:
                v = table[k]
                if v == 1:
                    ap(10)
                else:
                    ap(20)
            return len(out)

        table = {"a": 1, "b": 2}
        out = []
        # Compile on homogeneous 'a' runs, attach side trace on 'b' at high
        # trip count, then switch to short alternating 3-item trips where
        # 4 * method + 1 * linked_non_numeric exceeds completed iterations.
        for _ in range(40):
            out.clear()
            churn_loop(["a"] * 60, table, out)
        for _ in range(10):
            out.clear()
            churn_loop((["a"] * 9 + ["b"]) * 8, table, out)
        total = 0
        for _ in range(1200):
            out.clear()
            total += churn_loop(["a", "a", "b"], table, out)
        summary = t.trace_summary()
        print(repr((total, summary)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on",
                             extra_args=("-X", "trace_dump=summary"))
        self.assertEqual(got[0], want[0])
        summary = got[1]
        self.assertGreaterEqual(summary["aborts"].get("thrash", 0), 1)
        rows = parse_retirements(err)
        self.assertGreaterEqual(len(rows), 1, f"expected retirement row:\n{err}")
        row = rows[0]
        self.assertEqual(row["reason"], "low_iters")
        self.assertGreater(row["min_iters"], row["window_iters"])
        self.assertIn("churn_loop", row["trace"])


if __name__ == "__main__":
    unittest.main()
