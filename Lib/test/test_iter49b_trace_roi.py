"""Behavioral tests for positive-signal Trace-JIT admission, pre-emission
Tier-ROI gating, and switch/dispatch-aware retirement.

Covers:
- Pure C-call and residual-Python-call wrapper loops (such as base64/binascii
  encode/decode loops) stay on Method JIT under PYTHON_TRACE=on with zero
  installed roots and zero native trace emission.
- Call-heavy header-parsing / raw-memory-only loops without unboxed arithmetic
  or genuine container fast paths are declined BEFORE native emission (zero
  emitted trace code bytes).
- Positive-signal kernels (unboxed numeric/array loops, genuine container/
  buffer loops, and tiny frameless inlined pure-Python loops) still compile
  and stay active under PYTHON_TRACE=on.
- ForIter bookkeeping alone does not grant positive pre-admission credit.
- Low-trip indirect/polymorphic dispatchers retire promptly even when linked
  side traces are attached.
- Explicit forcing/stress modes (PYTHON_TRACE=always, exits, deopt) remain
  unaffected and preserve exact Python semantics.
"""

import ast
import sys
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_summary"):
    raise unittest.SkipTest("tracing is compiled out")

JIT = unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")


def run_eval(source, *extra_args, jit="always", trace="on", extra_env=None):
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(
        *extra_args, "-c", textwrap.dedent(source), **env)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


@JIT
class TraceROIGateTests(unittest.TestCase):

    def test_c_call_and_base64_wrapper_loops_stay_in_method_jit(self):
        # Pure C-extension wrappers (binascii) and residual-Python-call
        # wrappers (base64.b32encode/b32decode, b64encode/b64decode) must NOT
        # install or retain trace roots under PYTHON_TRACE=on.
        got = run_eval("""
            import base64, binascii
            import _testinternalcapi as t

            DATA = b"hello world! " * 3
            B32 = base64.b32encode(DATA)
            B64 = base64.b64encode(DATA)

            def binascii_loop(n):
                out = b""
                for _ in range(n):
                    out = binascii.b2a_base64(DATA)
                return out

            def base32_small_loop(n):
                ok = True
                for _ in range(n):
                    enc = base64.b32encode(DATA)
                    dec = base64.b32decode(B32)
                    ok = ok and (enc == B32) and (dec == DATA)
                return ok

            def base64_small_loop(n):
                ok = True
                for _ in range(n):
                    enc = base64.b64encode(DATA)
                    dec = base64.b64decode(B64)
                    ok = ok and (enc == B64) and (dec == DATA)
                return ok

            assert binascii_loop(1200) == binascii.b2a_base64(DATA)
            assert base32_small_loop(1200)
            assert base64_small_loop(1200)

            COMPILED = 2
            st_bin = [e[1] for e in t.trace_entries(binascii_loop.__code__)]
            st_b32 = [e[1] for e in t.trace_entries(base32_small_loop.__code__)]
            st_b64 = [e[1] for e in t.trace_entries(base64_small_loop.__code__)]
            s = t.trace_summary()
            print((
                COMPILED in st_bin,
                COMPILED in st_b32,
                COMPILED in st_b64,
                s["roots_compiled"],
                s["active_trees"],
                s["trace_code_bytes_peak"],
                s["aborts"].get("thrash", 0),
            ))
        """, jit="always", trace="on")
        c_bin, c_b32, c_b64, roots, active, peak_bytes, thrash = got
        self.assertFalse(c_bin)
        self.assertFalse(c_b32)
        self.assertFalse(c_b64)
        self.assertEqual(roots, 0)
        self.assertEqual(active, 0)
        self.assertEqual(peak_bytes, 0)
        self.assertEqual(thrash, 0)

    def test_call_heavy_header_parser_declined_before_native_emission(self):
        # A call-heavy header-parsing / tuple-unpacking loop with zero unboxed
        # numeric work and incidental raw-memory loads (refcounts/tuple unpack)
        # must be declined BEFORE native code emission (0 compiled roots,
        # 0 peak trace code bytes, declined >= 1).
        got = run_eval("""
            import _testinternalcapi as t

            def parse_header_line(raw):
                # Multi-step C-method string parsing that keeps calls opaque
                # when inlined or stays residual if non-trivial.
                head, _, tail = raw.partition(":")
                return head.strip().lower(), tail.strip()

            def parse_headers_loop(pairs):
                out = []
                for idx, line in pairs:
                    if not line:
                        continue
                    k, v = parse_header_line(line)
                    out.append((idx, k, v))
                return len(out)

            pairs = [(i, f"X-Header-{i & 7}: value-{i}") for i in range(1200)]
            assert parse_headers_loop(pairs) == 1200
            assert parse_headers_loop(pairs) == 1200

            COMPILED = 2
            st = [e[1] for e in t.trace_entries(parse_headers_loop.__code__)]
            s = t.trace_summary()
            print((
                COMPILED in st,
                s["roots_compiled"],
                s["trace_code_bytes_peak"],
                s["aborts"].get("declined", 0),
                s["aborts"].get("thrash", 0),
            ))
        """, jit="always", trace="on")
        is_comp, roots, peak_bytes, declined, thrash = got
        self.assertFalse(is_comp)
        self.assertEqual(roots, 0)
        self.assertEqual(peak_bytes, 0)
        self.assertGreaterEqual(declined, 1)
        self.assertEqual(thrash, 0)

    def test_positive_signal_kernels_compile_and_stay_active(self):
        # All three positive signals must still compile and stay active under
        # PYTHON_TRACE=on with zero thrash:
        #  (a) unboxed numeric/array kernel,
        #  (b) genuine indexed container/buffer fast-op loop,
        #  (c) frameless pure-Python inlined loop with zero residual/C calls.
        got = run_eval("""
            import array, collections
            import _testinternalcapi as t

            # (a) Unboxed numeric array kernel
            def dot_arrays(a, b):
                acc = 0.0
                for i in range(len(a)):
                    acc += a[i] * b[i]
                return acc

            # (b) Genuine container/buffer fast-op loop (bytes + list.append)
            def bwt_like(order, data):
                out = []
                ap = out.append
                idx = 0
                for _ in range(len(order)):
                    idx = order[idx]
                    ap(data[idx])
                return out

            # (c) Frameless pure-Python inlined loop (logging_silent-style)
            class MiniLogger:
                def __init__(self, level):
                    self.level = level
                    self.cache = {10: False, 20: True}
                def is_enabled(self, lvl):
                    return self.cache[lvl]
                def debug(self, msg):
                    if self.is_enabled(10):
                        return msg
                    return None

            def silent_log_loop(logger, n):
                for _ in range(n):
                    logger.debug("hello")
                    logger.debug("world")
                return n

            a = array.array("d", [float(i) * 0.25 for i in range(1000)])
            b = array.array("d", [float(i) * 0.5 for i in range(1000)])
            expect_dot = sum((i * 0.25) * (i * 0.5) for i in range(1000))
            assert abs(dot_arrays(a, b) - expect_dot) < 1e-6
            assert abs(dot_arrays(a, b) - expect_dot) < 1e-6

            order = [(i + 1) % 1000 for i in range(1000)]
            data = bytes(i & 255 for i in range(1000))
            res_bwt = bwt_like(order, data)
            assert len(res_bwt) == 1000 and res_bwt[0] == 1 and res_bwt[-1] == 0
            assert len(bwt_like(order, data)) == 1000

            lg = MiniLogger(20)
            assert silent_log_loop(lg, 1000) == 1000
            assert silent_log_loop(lg, 1000) == 1000

            COMPILED = 2
            st_dot = [e[1] for e in t.trace_entries(dot_arrays.__code__)]
            st_bwt = [e[1] for e in t.trace_entries(bwt_like.__code__)]
            st_log = [e[1] for e in t.trace_entries(silent_log_loop.__code__)]
            s = t.trace_summary()
            print((
                COMPILED in st_dot,
                COMPILED in st_bwt,
                COMPILED in st_log,
                s["active_trees"],
                s["aborts"].get("thrash", 0),
            ))
        """, jit="always", trace="on")
        dot_c, bwt_c, log_c, active, thrash = got
        self.assertTrue(dot_c, "unboxed numeric array kernel did not compile")
        self.assertTrue(bwt_c, "container/buffer fast-op loop did not compile")
        self.assertTrue(log_c, "frameless inlined pure-Python loop did not compile")
        self.assertGreaterEqual(active, 3)
        self.assertEqual(thrash, 0)

    def test_foriter_alone_without_body_work_does_not_admit(self):
        # ForIter.Range / ForIter.List iterator bookkeeping alone must not
        # grant positive pre-admission credit.
        got = run_eval("""
            import _testinternalcapi as t

            def empty_range(n):
                for _ in range(n):
                    pass
                return n

            def empty_list(xs):
                last = None
                for x in xs:
                    last = x
                return last

            xs = list(range(1200))
            assert empty_range(1200) == 1200
            assert empty_list(xs) == 1199
            BLACKLISTED = 3
            st_r = [e[1] for e in t.trace_entries(empty_range.__code__)]
            st_l = [e[1] for e in t.trace_entries(empty_list.__code__)]
            s = t.trace_summary()
            print((
                s["roots_compiled"],
                st_r,
                st_l,
                s["aborts"].get("declined", 0),
            ))
        """, jit="always", trace="on")
        roots, st_r, st_l, declined = got
        BLACKLISTED = 3
        self.assertEqual(roots, 0)
        self.assertTrue(st_r and all(x == BLACKLISTED for x in st_r))
        self.assertTrue(st_l and all(x == BLACKLISTED for x in st_l))
        # Rejected at pre-admission before even recording.
        self.assertEqual(declined, 0)

    def test_low_trip_indirect_dispatcher_retires_despite_linked_sides(self):
        # A polymorphic dispatcher loop that compiles on long batches and
        # attaches linked side traces must retire promptly once its workload
        # turns into a low-trip event-loop pattern (1-2 iters/call), rather
        # than letting linked side exits keep the root pinned forever.
        got = run_eval("""
            import _testinternalcapi as t

            class H0:
                def run(self, acc): return acc + 1
            class H1:
                def run(self, acc): return acc + 2
            class H2:
                def run(self, acc): return acc + 3

            def dispatch_batch(handles):
                acc = 0
                for h in handles:
                    acc = h.run(acc)
                return acc

            h0, h1, h2 = H0(), H1(), H2()
            # Phase 1: warm root on h0, then attach linked side traces on h1/h2
            # with long steady runs so side traces compile cleanly.
            assert dispatch_batch([h0] * 700) == 700
            phase1_batch = ([h0] * 12 + [h1] + [h0] * 12 + [h2]) * 30
            exp_p1 = (12 + 2 + 12 + 3) * 30
            for _ in range(3):
                assert dispatch_batch(phase1_batch) == exp_p1
            trees_before = [t.trace_side_info(dispatch_batch.__code__, e[0])
                            for e in t.trace_entries(dispatch_batch.__code__)]
            trees_before = [tr for tr in trees_before if tr]
            had_sides = bool(trees_before and len(trees_before[0]) >= 3)

            # Phase 2: switch to event-loop-like 1-2 item dispatches.
            small_batches = ([h0, h1], [h1, h2], [h2, h0], [h0], [h1], [h2])
            for r in range(500):
                b = small_batches[r % len(small_batches)]
                got_acc = dispatch_batch(b)
                exp_acc = sum((1 if x is h0 else (2 if x is h1 else 3)) for x in b)
                assert got_acc == exp_acc

            COMPILED = 2
            states_after = [e[1] for e in t.trace_entries(dispatch_batch.__code__)]
            s = t.trace_summary()
            print((had_sides, COMPILED in states_after,
                   s["aborts"].get("thrash", 0), s["trees_unlinked"]))
        """, jit="always", trace="on")
        had_sides, still_compiled, thrash, unlinked = got
        self.assertTrue(had_sides, "expected linked side traces before phase 2")
        self.assertFalse(still_compiled, "low-trip dispatcher stayed pinned")
        self.assertGreaterEqual(thrash, 1)
        self.assertGreaterEqual(unlinked, 1)

    def test_forcing_and_stress_modes_remain_clean(self):
        # PYTHON_TRACE=always, exits, and deopt must bypass production Tier-ROI
        # gating cleanly and preserve exact results on both wrappers and kernels.
        code = """
            import base64
            import _testinternalcapi as t

            DATA = b"forcing-mode-test"
            EXPECT = base64.b32encode(DATA)

            def wrap_b32(n):
                out = b""
                for _ in range(n):
                    out = base64.b32encode(DATA)
                return out

            def sum_sq(n):
                s = 0
                for i in range(n):
                    s += i * i
                return s

            assert wrap_b32(25) == EXPECT
            assert sum_sq(25) == sum(i * i for i in range(25))
            s = t.trace_summary()
            print((s["roots_compiled"] >= 1, s["aborts"].get("declined", 0)))
        """
        for mode in ("always", "exits", "deopt"):
            with self.subTest(trace_mode=mode):
                compiled_any, declined = run_eval(code, jit="always", trace=mode)
                self.assertTrue(compiled_any)
                self.assertEqual(declined, 0)


if __name__ == "__main__":
    unittest.main()
