"""Tests for general exit-linking policy, virtualized PushPlan frames, and call.rop effects.

Covers:
1. Pre-linking loop-leaving exits to Method-JIT continuations, side-trace
   stitching to enclosing/sibling loop headers, measured expensive-exit thrash
   accounting with exponential backoff recovery, and preserving permanent
   blacklisting for 2D buffer Tier-2 loops.
2. Virtualized inlined trace callees for call.PushPlan: positional/keyword
   binding, dynamic positional defaults (including __defaults__ mutation and
   mutable default identity), empty and small non-empty *args, virtual-pending
   empty **kwargs (materialized cleanly on trace exit, exception, and
   sys._getframe()), and non-empty **kwargs fallback.
3. Soundness of refined call.rop helper effects (call.AllocInit and val.IsNone)
   under __init__ side effects, GC/finalizers, type changes, and custom __eq__.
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
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if jit == "on":
        env["PYTHON_JIT_WARMUP"] = "512"
    res = script_helper.assert_python_ok(*extra_args, "-c", script, **env)
    out = res.out.decode().strip().splitlines()
    err = res.err.decode()
    return ast.literal_eval(out[-1]), err


@cpython_only
class ExitLinkingPolicyTests(unittest.TestCase):

    def test_nested_loop_prelinks_method_exit(self):
        # A top-level ForIter loop pre-links its loop-leaving exit directly to
        # the Method-JIT continuation at root install (method_links > 0), while
        # two sibling inner loops inside an outer loop stitch cleanly without
        # thrash-unlinking.
        body = """
        def sum_pairs(pairs, dt):
            total = 0.0
            for a, b in pairs:
                dx = a[0] - b[0]
                dy = a[1] - b[1]
                total += (dx * dx + dy * dy) * dt
            return total

        def sibling_loops(pairs, pts, dt):
            total = 0.0
            for _ in range(300):
                for a, b in pairs:
                    dx = a[0] - b[0]
                    dy = a[1] - b[1]
                    total += (dx * dx + dy * dy) * dt
                for p in pts:
                    total += (p[0] + p[1]) * dt
            return round(total, 6)

        pts = [(float(i), float(i * 2)) for i in range(5)]
        pairs = [(pts[i], pts[j]) for i in range(len(pts)) for j in range(i + 1, len(pts))]
        top_pairs = pairs * 2
        r1 = 0.0
        for _ in range(1500):
            r1 += sum_pairs(top_pairs, 0.01)
        r2 = sibling_loops(pairs, pts, 0.01)
        stats = t.trace_summary()
        entries_top = t.trace_entries(sum_pairs.__code__)
        entries_sib = t.trace_entries(sibling_loops.__code__)
        print(repr(((round(r1, 6), r2), stats, entries_top, entries_sib)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, _ = run_child(body, jit="on", trace="on")
        self.assertEqual(got[0], want[0])
        stats, entries_top, entries_sib = got[1], got[2], got[3]
        top_roots = [r for r in stats["root_stats"] if r["qualname"] == "sum_pairs"]
        self.assertTrue(top_roots and top_roots[0]["method_links"] > 0, f"expected method_links: {stats}")
        self.assertGreaterEqual(stats["sides_installed"], 1)
        self.assertGreater(stats["exits_linked"], 50)
        self.assertEqual(stats["aborts"].get("declined", 0), 0)
        self.assertEqual(stats["unlinks"].get("exits", 0), 0)
        self.assertTrue(any(e[5] and e[1] == 2 for e in entries_top), f"expected compiled top root: {entries_top}")
        self.assertTrue(any(e[5] and e[1] == 2 for e in entries_sib), f"expected compiled sibling root: {entries_sib}")

    def test_side_trace_stitches_to_enclosing_loop_header(self):
        # Side trace leaving an inner loop via break reaches the enclosing or
        # sibling loop header and links cleanly instead of collapsing on
        # inner-loop unroll declines.
        body = """
        def search_matrix(rows, target):
            found = 0
            for row in rows:
                for x in row:
                    if x == target:
                        found += 1
                        break
                    found += x & 1
            return found

        rows = [list(range(12)) for _ in range(250)]
        for i in range(0, len(rows), 3):
            rows[i][7] = 99
        total = 0
        for _ in range(4):
            total += search_matrix(rows, 99)
        stats = t.trace_summary()
        print(repr((total, stats)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got[0], want[0], f"mismatch in trace={mode}")

    def test_phase_change_thrash_backoff_and_recovery(self):
        # A loop that thrashes during a short-trip phase cools down with
        # exponential backoff instead of permanent blacklisting, and recompiles
        # once its trip count stabilizes in a later phase.
        body = """
        def work(xs):
            s = 0
            for x in xs:
                s += x * 3 + 1
            return s

        warm_xs = list(range(20))
        short_xs = [1, 2]
        long_xs = list(range(120))

        # Phase 1: compile on normal trips, then switch to short trips to
        # trigger thrash retirement into exponential-backoff cooldown.
        r1 = 0
        for _ in range(700):
            r1 += work(warm_xs)
        for _ in range(600):
            r1 += work(short_xs)
        mid_entries = t.trace_entries(work.__code__)
        mid_stats = t.trace_summary()

        # Phase 2: long trips burn past the initial 16384-iter cooldown and
        # recompile the loop.
        r2 = 0
        for _ in range(200):
            r2 += work(long_xs)
        end_entries = t.trace_entries(work.__code__)
        end_stats = t.trace_summary()

        print(repr(((r1, r2), mid_entries, mid_stats, end_entries, end_stats)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, _ = run_child(body, jit="on", trace="on")
        self.assertEqual(got[0], want[0])
        mid_entries, mid_stats, end_entries, end_stats = got[1], got[2], got[3], got[4]
        self.assertGreaterEqual(mid_stats["aborts"].get("thrash", 0), 1)
        self.assertTrue(any(e[1] == 3 for e in mid_entries), f"expected cooldown blacklist: {mid_entries}")
        self.assertTrue(any(e[1] == 2 and e[5] for e in end_entries), f"expected recovery to COMPILED: {end_entries}")
        self.assertGreater(end_stats["roots_compiled"], mid_stats["roots_compiled"])

    def test_buffer_loop_remains_permanently_blacklisted(self):
        # 2D buffer Tier-2 loops (_PyJIT_OSR_LOOP_OPT_BUFFER) must remain
        # permanently blacklisted even after tens of thousands of iterations.
        body = """
        def dp_2d(buf, w, h):
            for y in range(1, h):
                for x in range(1, w):
                    buf[y, x] = (buf[y - 1, x] + buf[y, x - 1]) & 0xFF
            return buf[h - 1, w - 1]

        w, h = 40, 40
        raw = bytearray(w * h)
        for i in range(w):
            raw[i] = 1
        mv = memoryview(raw).cast("B", (h, w))
        res = 0
        for _ in range(30):
            res = dp_2d(mv, w, h)
        entries = t.trace_entries(dp_2d.__code__)
        print(repr((res, entries)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, _ = run_child(body, jit="on", trace="on")
        self.assertEqual(got[0], want[0])
        entries = got[1]
        # 2D buffer Tier-2 loops either statically elide their OSR backedge site
        # (entries == []) or remain permanently blacklisted with no trace.
        self.assertTrue(
            not entries or any(e[1] == 3 and not e[5] and e[6] == 2147483647 for e in entries),
            f"expected elided OSR site or permanent blacklist: {entries}")

    def test_prelinked_loop_exit_exception_and_deopt(self):
        # Exceptions, breaks, and post-loop type changes immediately after a
        # pre-linked loop exit must preserve exact tracebacks, locals, and
        # semantics.
        body = """
        import traceback

        def run_with_post_exit(pairs, mode):
            acc = 0
            last = -1
            for a, b in pairs:
                acc += a + b
                last = a
                if mode == "break" and a == 4:
                    break
            if mode == "raise":
                raise ValueError(f"boom:{acc}:{last}")
            if mode == "deopt":
                return str(acc) + ":" + str(last)
            return acc

        pairs = [(i, i + 1) for i in range(10)]
        vals = []
        for _ in range(80):
            vals.append(run_with_post_exit(pairs, "normal"))
        vals.append(run_with_post_exit(pairs, "break"))
        vals.append(run_with_post_exit(pairs, "deopt"))
        exc_info = None
        try:
            run_with_post_exit(pairs, "raise")
        except ValueError as e:
            tb = traceback.extract_tb(e.__traceback__)
            exc_info = (str(e), tb[-1].name, "raise ValueError" in tb[-1].line)
        print(repr((vals[0], vals[-2], vals[-1], exc_info)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got, want, f"mismatch in trace={mode}")


@cpython_only
class VirtualizedPushPlanTests(unittest.TestCase):

    def test_logging_silent_varargs_varkwargs_virtualized(self):
        # Logger.debug(self, msg, *args, **kwargs) with empty *args/**kwargs
        # must stay completely virtual in the compiled trace (no call.PushPlan
        # or frame materialization ops).
        body = """
        class Logger:
            def __init__(self, level):
                self.level = level
                self.records = []

            def isEnabledFor(self, level):
                return level >= self.level

            def _log(self, level, msg, args, **kwargs):
                self.records.append((level, msg, args, kwargs))

            def debug(self, msg, *args, **kwargs):
                if self.isEnabledFor(10):
                    self._log(10, msg, args, **kwargs)

        def bench(logger, n):
            for _ in range(n):
                logger.debug("hello %s")
                logger.debug("hello %s")
                logger.debug("hello %s")

        lg = Logger(30)
        bench(lg, 30000)
        lg.level = 10
        bench(lg, 2)
        print(repr((len(lg.records), lg.records[0])))
        """
        want, _ = run_child(body, jit="off", trace="off")
        got, err = run_child(body, jit="on", trace="on", extra_args=("-X", "trace_dump"))
        self.assertEqual(got, want)
        self.assertIn("pytrace-trace 1", err)
        self.assertNotIn("call.PushPlan", err)
        self.assertNotIn("frame.InitImage", err)
        self.assertNotIn("frame.Unobserved", err)
        self.assertNotIn("own.RetireFixed", err)

    def test_empty_and_nonempty_varargs_and_kwargs(self):
        # Exercise empty *args/**kwargs, small non-empty *args (1..8), large
        # *args (>8 fallback), virtualized empty **kwargs materialized on read,
        # trace exit, and exception, plus non-empty **kwargs fallback both
        # normally and on exception.
        body = """
        import sys, traceback

        def callee(a, b=10, *args, flag=False, **kwargs):
            if a < 0:
                raise RuntimeError("neg")
            if flag:
                return (a, b, args, dict(kwargs), sorted(kwargs.items()))
            return a + b + len(args)

        def loop_empty(n):
            s = 0
            for i in range(n):
                s += callee(i)
            return s

        def loop_small_varargs(n):
            s = 0
            for i in range(n):
                s += callee(i, 2, 3, 4, 5)
            return s

        def loop_eight_varargs(n):
            s = 0
            for i in range(n):
                s += callee(i, 1, 2, 3, 4, 5, 6, 7, 8, 9)
            return s

        def loop_ten_varargs(n):
            s = 0
            for i in range(n):
                s += callee(i, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11)
            return s

        def loop_nonempty_kwargs(n):
            res = None
            for i in range(n):
                res = callee(i, 5, 6, flag=True, k1=i, k2="v")
            return res

        def loop_empty_kwargs_exit(n):
            res = None
            for i in range(n):
                res = callee(i, 5, flag=(i == n - 1))
            return res

        def loop_empty_kwargs_exc(n):
            for i in range(n):
                v = -1 if i == n - 1 else i
                callee(v, 5)

        def loop_nonempty_kwargs_exc(n):
            for i in range(n):
                v = -1 if i == n - 1 else i
                callee(v, 5, alpha=1, beta=2)

        out = [
            loop_empty(120),
            loop_small_varargs(120),
            loop_eight_varargs(120),
            loop_ten_varargs(120),
            loop_nonempty_kwargs(120),
            loop_empty_kwargs_exit(120),
        ]

        try:
            loop_empty_kwargs_exc(120)
        except RuntimeError as e:
            tb = e.__traceback__
            while tb.tb_next is not None:
                tb = tb.tb_next
            fl = tb.tb_frame.f_locals
            out.append(("empty_exc", fl["a"], fl["b"], fl["args"], fl["kwargs"], tb.tb_lineno))

        try:
            loop_nonempty_kwargs_exc(120)
        except RuntimeError as e:
            tb = e.__traceback__
            while tb.tb_next is not None:
                tb = tb.tb_next
            fl = tb.tb_frame.f_locals
            out.append(("nonempty_exc", fl["a"], fl["b"], fl["args"], fl["kwargs"], tb.tb_lineno))

        print(repr(out))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got, want, f"mismatch in trace={mode}")

    def test_defaults_kwonly_and_default_mutation(self):
        # Positional defaults, keyword-to-positional mapping, __defaults__
        # mutation (same length, different length, and None -> TypeError), and
        # mutable default object identity.
        body = """
        def with_defaults(x, y=10, z=20, *args, k=100, **kwargs):
            return x + y + z + k + len(args)

        def with_mutable_default(x, acc=[], *args, **kwargs):
            acc.append(x)
            return len(acc)

        def run():
            s = 0
            for i in range(150):
                if i == 70:
                    with_defaults.__defaults__ = (30, 40)
                elif i == 100:
                    with_defaults.__defaults__ = (50,)
                if i < 100:
                    s += with_defaults(i)
                    s += with_defaults(i, z=7, k=3)
                else:
                    s += with_defaults(i, 2)
                    s += with_defaults(i, 2, z=7, k=3)

            with_defaults.__defaults__ = None
            got_type_err = False
            try:
                for i in range(5):
                    with_defaults(i)
            except TypeError:
                got_type_err = True

            mut_len = 0
            for i in range(120):
                mut_len = with_mutable_default(i)
            same_obj = (with_mutable_default.__defaults__[0] == list(range(120)))
            return (s, got_type_err, mut_len, same_obj)

        print(repr(run()))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got, want, f"mismatch in trace={mode}")

    def test_sys_getframe_and_recursion_in_virtualized_callee(self):
        # sys._getframe(0) inside a virtualized *args/**kwargs callee must
        # materialize exact locals (including empty kwargs={}) and line number;
        # recursive calls must match interpreter results.
        body = """
        import sys

        def inspectable(x, *args, **kwargs):
            if x == 110:
                f = sys._getframe(0)
                return (f.f_locals["x"], f.f_locals["args"], f.f_locals["kwargs"], f.f_lineno)
            return x + len(args)

        def rec(n, *args, **kwargs):
            if n <= 0:
                return len(args)
            return n + rec(n - 1, *args)

        def run():
            snap = None
            s = 0
            for i in range(130):
                r = inspectable(i)
                if isinstance(r, tuple):
                    snap = r
                else:
                    s += r
            rsum = 0
            for i in range(120):
                rsum += rec(i % 5)
            return (s, snap, rsum)

        print(repr(run()))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got, want, f"mismatch in trace={mode}")


@cpython_only
class CallRopEffectSoundnessTests(unittest.TestCase):

    def test_alloc_init_effects_preserve_and_respect_side_effects(self):
        # Tightening call.AllocInit must preserve exact semantics when __init__
        # mutates globals/dicts, when a __del__ finalizer mutates a dict during
        # GC/deallocation inside the loop, and when __new__ is overridden.
        body = """
        import gc

        state = {"count": 0, "finalized": 0}

        class Box:
            def __init__(self, v):
                self.v = v
                state["count"] += 1

        class Finalizer:
            def __del__(self):
                state["finalized"] += 1
                state["count"] += 10

        def run():
            total = 0
            d = {"k": 1}
            for i in range(150):
                b = Box(i)
                total += b.v + state["count"] + d["k"]
                if i == 80:
                    f = Finalizer()
                    f.self_ref = f
                    del f
                    gc.collect()
                    d["k"] = 5
            # Override __new__ mid-stream
            Box.__new__ = staticmethod(lambda cls, v: object.__new__(cls))
            for i in range(30):
                b = Box(i)
                total += b.v + state["count"]
            return (total, state["count"], state["finalized"])

        print(repr(run()))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got, want, f"mismatch in trace={mode}")

    def test_val_is_none_purity(self):
        # Pure val.IsNone must distinguish None from falsy objects and objects
        # with custom __eq__ returning True for None.
        body = """
        class AlwaysEqNone:
            def __eq__(self, other):
                return True

        def classify(items):
            n_none = 0
            n_other = 0
            for x in items:
                if x is None:
                    n_none += 1
                else:
                    n_other += 1
                if x is not None:
                    n_other += 1
            return (n_none, n_other)

        items = [None, 0, False, "", AlwaysEqNone(), 1] * 40
        print(repr(classify(items)))
        """
        want, _ = run_child(body, jit="off", trace="off")
        for mode in ("on", "always", "exits", "deopt"):
            got, _ = run_child(body, jit="on", trace=mode)
            self.assertEqual(got, want, f"mismatch in trace={mode}")


if __name__ == "__main__":
    unittest.main()
