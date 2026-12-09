"""Tests for Zero-Save Fast Native call/ret Python Call ABI (fast_entry)
and 2-Register Tuple-Return Unpacking (fast_entry_tuple2)."""

import gc
import sys
import traceback
import unittest
import weakref

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None
WARM = 1200


def _compile_all(*funcs):
    if _testinternalcapi is not None:
        for fn in funcs:
            _testinternalcapi.jit_compile(fn.__code__)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitDirectCall(unittest.TestCase):

    def test_fast_call_exact_and_bound_exact_nested_chains(self):
        # Medium-sized functions (> small-callee inline budget) so Call.Exact
        # and Call.BoundExact cross the native fast_entry ABI.
        def leaf(a, b, c, d):
            x = a + b
            y = c - d
            if x > 100000:
                return x * 2 + y
            z = x * 3 + y * 2
            w = z + (a ^ b) + (c & 7)
            if w < -999999:
                return 0
            u = w + d * 5 - a
            v = u + b * 2 - c
            return v + (a + b + c + d)

        def mid(a, b, c):
            s = 0
            for k in range(3):
                s += leaf(a + k, b, c, k + 1)
            return s + a * 2 - b

        class Acc:
            def __init__(self, bias):
                self.bias = bias

            def step(self, x, y):
                r = mid(x, y, self.bias)
                if r < -999999:
                    return -1
                return r + self.bias * 3 + x - y

            def run(self, n):
                acc = self.bias
                for i in range(n):
                    acc += self.step(i, i + 1)
                return acc

        obj = Acc(7)
        expected_one = obj.step(5, 6)
        for i in range(WARM):
            leaf(i & 15, 2, 3, 4)
            mid(i & 15, 2, 3)
            obj.step(i & 15, 6)
        _compile_all(leaf, mid, Acc.step, Acc.run)

        self.assertEqual(obj.step(5, 6), expected_one)
        self.assertEqual(obj.run(20), sum(obj.step(i, i + 1) for i in range(20)) + 7)

    def test_fast_call_depth_limit_and_recursion_error(self):
        def rec(n):
            a = n + 1
            b = n + 2
            c = a + b
            if n <= 0:
                return c - 3
            if n == -999:
                return 1
            return 1 + rec(n - 1)

        for _ in range(WARM):
            rec(2)
        _compile_all(rec)

        # Cross MJ_FAST_CALL_MAX_DEPTH (64) cleanly in both directions.
        for depth in (0, 1, 10, 62, 63, 64, 65, 80, 140):
            self.assertEqual(rec(depth), depth)

        # Trigger RecursionError across nested fast_entry + tail fallback.
        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(120)
            with self.assertRaises(RecursionError):
                rec(500)
            # Recovery after RecursionError must stay intact.
            self.assertEqual(rec(25), 25)
            self.assertEqual(rec(70), 70)
        finally:
            sys.setrecursionlimit(old_limit)

    def test_fast_call_exceptions_and_tracebacks(self):
        def f4(x, mode):
            a = x + 1
            b = a * 2
            if mode == 1:
                raise ValueError(f"boom:{b}")
            if mode == 2:
                return 100 // x
            if mode == 3:
                return a + b + 1
            return a + b

        def f3(x, mode):
            v = f4(x, mode)
            return v + 10

        def f2(x, mode):
            try:
                return f3(x, mode) + 1
            except ZeroDivisionError:
                return -42

        def f1(x, mode):
            return f2(x, mode) + 5

        for _ in range(WARM):
            self.assertEqual(f1(3, 0), ((3 + 1) + (3 + 1) * 2) + 10 + 1 + 5)
        _compile_all(f4, f3, f2, f1)

        # Caught mid-chain
        self.assertEqual(f1(0, 2), -42 + 5)
        # Normal call after caught exception
        self.assertEqual(f1(4, 0), ((4 + 1) + (4 + 1) * 2) + 10 + 1 + 5)

        # Uncaught across full 4-deep fast_entry chain: verify exact traceback.
        try:
            f1(5, 1)
            self.fail("expected ValueError")
        except ValueError as exc:
            self.assertEqual(str(exc), "boom:12")
            frames = traceback.extract_tb(exc.__traceback__)
            names = [fr.name for fr in frames]
            self.assertEqual(names[-4:], ["f1", "f2", "f3", "f4"])

    def test_fast_entry_tuple2_unpack_mixed_and_refcounts(self):
        class Token:
            def __init__(self, kind, val):
                self.kind = kind
                self.val = val

        def parse_step(buf, pos, flag):
            if pos >= len(buf):
                return (0, None)  # Case 2: constant 2-tuple return
            ch = buf[pos]
            if ch == "E":
                raise KeyError(pos)
            nxt = pos + 1
            if flag == 1:
                tok = Token("dup", ch)
                return tok, tok  # Duplicate local element
            if flag == 2:
                # Local + fresh temp
                return nxt, Token("item", ch)
            # Two locals
            tok = Token("std", ch)
            return nxt, tok

        def parse_all(buf, flag):
            pos = 0
            out = []
            while pos < len(buf):
                pos, tok = parse_step(buf, pos, flag)
                if tok is None:
                    break
                out.append(tok)
            return out

        def call_without_unpack(buf, pos, flag):
            res = parse_step(buf, pos, flag)
            return res

        for _ in range(WARM):
            parse_all("abcd", 0)
            parse_all("ab", 2)
            call_without_unpack("xy", 0, 0)
            parse_step("x", 1, 0)
        _compile_all(parse_step, parse_all, call_without_unpack)

        refs = []
        for flag in (0, 2):
            toks = parse_all("hello", flag)
            self.assertEqual([t.val for t in toks], list("hello"))
            refs.extend(weakref.ref(t) for t in toks)
            del toks

        # Duplicate local return (tok, tok)
        t1, t2 = parse_step("z", 0, 1)
        self.assertIs(t1, t2)
        self.assertEqual(t1.val, "z")
        refs.append(weakref.ref(t1))
        del t1, t2

        # Constant 2-tuple return path
        p, v = parse_step("", 0, 0)
        self.assertEqual((p, v), (0, None))

        # Non-unpacking caller calling the exact same tuple2 callee
        tup = call_without_unpack("q", 0, 0)
        self.assertIsInstance(tup, tuple)
        self.assertEqual(len(tup), 2)
        self.assertEqual(tup[0], 1)
        self.assertEqual(tup[1].val, "q")
        refs.append(weakref.ref(tup[1]))
        del tup

        # Exception mid-callee called from unpacking caller
        with self.assertRaises(KeyError):
            parse_all("abE", 0)

        gc.collect()
        self.assertTrue(all(r() is None for r in refs), "leaked Token references")

    def test_fast_entry_tuple2_cold_bail_resumes_at_unpack(self):
        # Cold branch in tuple2 callee bails out to interpreter and returns a
        # real 2-tuple; caller must seamlessly resume at Unpack.Tuple(2).
        def producer(x, slow):
            a = x + 1
            b = x + 2
            if slow:
                # Dynamically evaluate in cold branch (triggers interpreter bail)
                vals = eval("(%d, %d)" % (a * 10, b * 10))
                return vals[0], vals[1]
            return a, b

        def consumer(x, slow):
            u, v = producer(x, slow)
            return u + v

        for i in range(WARM):
            self.assertEqual(consumer(i, False), 2 * i + 3)
        _compile_all(producer, consumer)

        self.assertEqual(consumer(5, False), 13)
        self.assertEqual(consumer(5, True), 130)
        self.assertEqual(consumer(6, False), 15)

    def test_frame_f_locals_mutation_reloads_pinned_caller_local(self):
        def mutator(flag):
            x = 1 + 2
            y = x + 3
            if flag:
                f = sys._getframe(1)
                f.f_locals["pinned"] = 999
            return y

        def caller(pinned, flag):
            # Read `pinned` heavily across loop/blocks so it gets pinned in a GPR.
            s = pinned
            for i in range(4):
                s += pinned + i
            r = mutator(flag)
            return s + pinned + r

        for _ in range(WARM):
            self.assertEqual(caller(10, False), 10 + 40 + 6 + 10 + 6)
        _compile_all(mutator, caller)

        self.assertEqual(caller(10, False), 10 + 40 + 6 + 10 + 6)
        self.assertEqual(caller(10, True), 10 + 40 + 6 + 999 + 6)

    def test_finalizers_and_settrace_inside_del(self):
        events = []

        class TracerOnDel:
            def __init__(self, arm):
                self.arm = arm

            def __del__(self):
                if self.arm:
                    sys.settrace(trace_fn)
                    sys._getframe(1).f_trace = trace_fn

        def trace_fn(frame, event, arg):
            if frame.f_code.co_name in ("driver", "finish"):
                events.append((frame.f_code.co_name, event))
            return trace_fn

        def finish(x, y):
            return x + y

        def make_pair(arm):
            dead = TracerOnDel(arm)
            a = 10 + (1 if arm else 0)
            b = 20 + (1 if arm else 0)
            # `dead` is retired during Return.Empty, queueing its __del__!
            return a, b

        def driver(arm):
            x, y = make_pair(arm)
            z = finish(x, y)
            return z

        for _ in range(WARM):
            self.assertEqual(driver(False), 30)
        _compile_all(finish, make_pair, driver)

        try:
            self.assertEqual(driver(True), 32)
        finally:
            sys.settrace(None)
        # Finalizer ran during post-fast_call drain and activated tracing in driver.
        self.assertIn(("finish", "call"), events)
        self.assertIn(("finish", "return"), events)

    def test_sys_monitoring_diverts_live_fast_entry_tuple2(self):
        mon = sys.monitoring
        tool_id = 3
        mon_returns = []

        def on_py_return(code, off, retval):
            if code.co_name == "mon_callee":
                mon_returns.append(retval)

        def maybe_arm(arm):
            if arm:
                mon.use_tool_id(tool_id, "test_direct_call")
                mon.register_callback(tool_id, mon.events.PY_RETURN, on_py_return)
                mon.set_local_events(tool_id, mon_callee.__code__, mon.events.PY_RETURN)
            return 1

        def mon_callee(x, arm):
            k = maybe_arm(arm)
            a = x + k
            b = x + k + 1
            return a, b

        def mon_caller(x, arm):
            p, q = mon_callee(x, arm)
            return p * 10 + q

        for i in range(WARM):
            self.assertEqual(mon_caller(i & 7, False), (i & 7) * 11 + 12)
        _compile_all(maybe_arm, mon_callee, mon_caller)

        try:
            # Arm PY_RETURN *while* mon_callee is already live on the C stack
            # inside fast_entry_tuple2!
            self.assertEqual(mon_caller(4, True), 5 * 10 + 6)
            self.assertEqual(mon_caller(5, False), 6 * 10 + 7)
        finally:
            mon.set_local_events(tool_id, mon_callee.__code__, 0)
            mon.register_callback(tool_id, mon.events.PY_RETURN, None)
            try:
                mon.free_tool_id(tool_id)
            except ValueError:
                pass
        self.assertEqual(mon_returns, [(5, 6), (6, 7)])

    def test_supersede_while_caller_on_c_stack(self):
        global _SUP_GLOBAL
        _SUP_GLOBAL = 1

        def sup_fn(n):
            g = _SUP_GLOBAL
            if n <= 0:
                return g
            if n == 5:
                # Mutate baked global while sup_fn is sitting 5 frames deep on C stack.
                globals()["_SUP_GLOBAL"] = 2
            return g + sup_fn(n - 1)

        for _ in range(WARM):
            self.assertEqual(sup_fn(2), 3)
        _compile_all(sup_fn)

        # Depth 10: frames 10..5 saw g=1 (6 frames), frames 4..0 see g=2 (5 frames) -> 16
        _testinternalcapi.trace_reclaim()
        dead_before = _testinternalcapi.jit_stats()["dead"]
        self.assertEqual(sup_fn(10), 16)
        _testinternalcapi.trace_reclaim()
        self.assertLessEqual(_testinternalcapi.jit_stats()["dead"], dead_before)

    def test_osr_loop_inside_fast_entry(self):
        def sum_loop(n):
            s = 0
            i = 0
            while i < n:
                s += i
                i += 1
            return s

        def outer(n):
            return sum_loop(n) + 1

        for _ in range(WARM):
            self.assertEqual(outer(5), 11)
        _compile_all(sum_loop, outer)

        # Large trip count exercises Jump.Warm inside a fast_entry callee.
        self.assertEqual(outer(5000), 5000 * 4999 // 2 + 1)
        self.assertEqual(outer(10), 46)

    def test_tail_tuple2_chain_kw_plan_and_dynamic_unpack(self):
        mon = sys.monitoring
        tool_id = 4
        mon_returns = []

        def on_py_return(code, off, retval):
            if code.co_name == "mid_dispatch":
                mon_returns.append(retval)

        def leaf_pair(pos, scale=1, arm=False):
            if arm:
                mon.use_tool_id(tool_id, "test_tail_tuple2")
                mon.register_callback(tool_id, mon.events.PY_RETURN, on_py_return)
                mon.set_local_events(tool_id, mid_dispatch.__code__, mon.events.PY_RETURN)
            return pos + 1, [pos * scale]

        def kw_wrapper(pos, arm):
            return leaf_pair(pos, scale=3, arm=arm)

        def mid_dispatch(mode, pos, extra, arm):
            if mode == 0:
                return kw_wrapper(pos, arm)
            if mode == 1:
                return pos + 2, "lit"
            # Dynamic return (may be a 2-tuple or non-2-tuple).
            return extra

        def top_unpack(mode, pos, extra, arm):
            p, v = mid_dispatch(mode, pos, extra, arm)
            return p, v

        for i in range(WARM):
            self.assertEqual(top_unpack(0, i & 7, (0, 0), False), ((i & 7) + 1, [(i & 7) * 3]))
            self.assertEqual(top_unpack(1, i & 7, (0, 0), False), ((i & 7) + 2, "lit"))
            self.assertEqual(top_unpack(2, 0, (9, 10), False), (9, 10))
        _compile_all(leaf_pair, kw_wrapper, mid_dispatch, top_unpack)

        # Hot 3-level tail_tuple2 chain through CallKw.Plan
        self.assertEqual(top_unpack(0, 5, None, False), (6, [15]))
        # Dynamic 2-tuple unpack path
        self.assertEqual(top_unpack(2, 0, ("a", "b"), False), ("a", "b"))
        # Dynamic non-2-tuple must bail cleanly to interpreter and raise TypeError/ValueError
        with self.assertRaises(TypeError):
            top_unpack(2, 0, 123, False)
        with self.assertRaises(ValueError):
            top_unpack(2, 0, (1, 2, 3), False)

        # Mid-call PY_RETURN diversion while mid_dispatch is live in tail_tuple2
        try:
            self.assertEqual(top_unpack(0, 4, None, True), (5, [12]))
            self.assertEqual(top_unpack(0, 6, None, False), (7, [18]))
        finally:
            mon.set_local_events(tool_id, mid_dispatch.__code__, 0)
            mon.register_callback(tool_id, mon.events.PY_RETURN, None)
            try:
                mon.free_tool_id(tool_id)
            except ValueError:
                pass
        self.assertEqual(mon_returns, [(5, [12]), (7, [18])])

    def test_poly_exact_and_default_args_fast_call(self):
        def f_a(x, y=10):
            return x + y

        def f_b(x, y=20):
            return x * 2 + y

        class Helper:
            def __init__(self, base):
                self.base = base

            def add(self, x, y=5):
                return self.base + x + y

        def poly_caller(fn, x):
            return fn(x)

        def general_caller(h, x):
            a = f_a(x)
            b = f_a(x, y=3)
            c = h.add(x)
            d = h.add(x, y=7)
            return a + b + c + d

        h = Helper(100)
        for i in range(WARM):
            fn = f_a if (i & 1) == 0 else f_b
            self.assertEqual(poly_caller(fn, i & 7), fn(i & 7))
            self.assertEqual(general_caller(h, i & 7),
                             ((i & 7) + 10) + ((i & 7) + 3) +
                             (100 + (i & 7) + 5) + (100 + (i & 7) + 7))
        _compile_all(f_a, f_b, Helper.add, poly_caller, general_caller)

        self.assertEqual(poly_caller(f_a, 4), 14)
        self.assertEqual(poly_caller(f_b, 4), 28)
        self.assertEqual(general_caller(h, 4), 14 + 7 + 109 + 111)


if __name__ == "__main__":
    unittest.main()
