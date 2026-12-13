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

    def test_tail_tuple2_global_settrace_and_monitoring(self):
        # P0-2 regression: arming global sys.settrace or global sys.monitoring
        # inside a MJ_T2_TAIL callee must not be bypassed on return to the
        # forwarding frame.
        trace_events = []

        def trace_fn(frame, event, arg):
            if frame.f_code.co_name in ("mid_fwd", "top_caller"):
                trace_events.append((frame.f_code.co_name, event, arg))
            return trace_fn

        def inner_trace(x, arm):
            if arm:
                sys.settrace(trace_fn)
                sys._getframe(1).f_trace = trace_fn
            return x + 1, x + 2

        def mid_fwd(x, arm):
            return inner_trace(x, arm)

        def top_caller(x, arm):
            a, b = mid_fwd(x, arm)
            return a * 10 + b

        for i in range(WARM):
            v = i & 7
            self.assertEqual(top_caller(v, False), (v + 1) * 10 + (v + 2))
        _compile_all(inner_trace, mid_fwd, top_caller)

        try:
            self.assertEqual(top_caller(4, True), 5 * 10 + 6)
        finally:
            sys.settrace(None)
        self.assertIn(("mid_fwd", "return", (5, 6)), trace_events)

        # Now test global sys.monitoring PY_RETURN armed inside a MJ_T2_TAIL callee.
        mon = sys.monitoring
        tool_id = 5
        mon_returns = []

        def on_py_return(code, off, retval):
            if code.co_name in ("mid_mon", "top_mon"):
                mon_returns.append((code.co_name, retval))

        def inner_mon(x, arm):
            if arm:
                mon.use_tool_id(tool_id, "test_tail_t2_global_mon")
                mon.register_callback(tool_id, mon.events.PY_RETURN, on_py_return)
                mon.set_events(tool_id, mon.events.PY_RETURN)
            return x + 3, x + 4

        def mid_mon(x, arm):
            return inner_mon(x, arm)

        def top_mon(x, arm):
            a, b = mid_mon(x, arm)
            return a + b

        for i in range(WARM):
            self.assertEqual(top_mon(i & 7, False), 2 * (i & 7) + 7)
        _compile_all(inner_mon, mid_mon, top_mon)

        try:
            self.assertEqual(top_mon(5, True), 17)
        finally:
            mon.set_events(tool_id, 0)
            mon.register_callback(tool_id, mon.events.PY_RETURN, None)
            try:
                mon.free_tool_id(tool_id)
            except ValueError:
                pass
        self.assertIn(("mid_mon", (8, 9)), mon_returns)

    def test_leaf_entry_non_recursive_and_bailouts(self):
        # Test non-recursive leaf_entry (0..4 args, bound method, attr/global
        # reads, loop with poll, consumed temp args, local aliasing, heap ref
        # lifetime, exceptions, and sys.settrace/monitoring diversion).
        box = _LeafBox(10, 20)
        bm = box.compute
        for i in range(WARM):
            self.assertEqual(_leaf_caller(box, bm, i & 7),
                             _leaf_expected(box, i & 7))
        _compile_all(_leaf_zero, _leaf_add4, _LeafBox.compute, _leaf_loop_sum,
                     _leaf_ret_obj, _leaf_caller)

        for v in range(8):
            self.assertEqual(_leaf_caller(box, bm, v), _leaf_expected(box, v))

        # Heap object return from leaf_entry: verify exact refcount / weakref
        class Payload:
            pass
        p = Payload()
        wr = weakref.ref(p)
        box.obj = p
        got = _leaf_ret_obj_caller(box)
        self.assertIs(got, p)
        del got, p
        box.obj = None
        gc.collect()
        self.assertIsNone(wr())

        # Type mismatch / ZeroDivisionError / AttributeError bailouts preserve
        # exact Python exceptions & tracebacks.
        for i in range(WARM):
            self.assertEqual(_leaf_div_caller(20, 4), 5)
        _compile_all(_leaf_div, _leaf_div_caller)
        tb_names = []
        try:
            _leaf_div_caller(10, 0)
            self.fail("expected ZeroDivisionError")
        except ZeroDivisionError as exc:
            tb_names = [f.name for f in traceback.extract_tb(exc.__traceback__)]
        self.assertIn("_leaf_div", tb_names)
        self.assertIn("_leaf_div_caller", tb_names)

        box_bad = _LeafBox(1, 2)
        del box_bad.y
        with self.assertRaises(AttributeError):
            _leaf_caller(box_bad, box_bad.compute, 3)

        # sys.settrace must intercept calls into leaf_entry callees cleanly.
        seen = []
        def tracer(frame, event, arg):
            if event == "call":
                seen.append(frame.f_code.co_name)
            return tracer
        sys.settrace(tracer)
        try:
            self.assertEqual(_leaf_caller(box, bm, 3), _leaf_expected(box, 3))
        finally:
            sys.settrace(None)
        self.assertIn("_leaf_add4", seen)
        self.assertIn("compute", seen)

    def test_leaf_entry_self_recursive_and_limits(self):
        for i in range(WARM):
            self.assertEqual(_leaf_fib(i & 7), _fib_ref(i & 7))
        _compile_all(_leaf_fib, _leaf_fib_caller, _leaf_countdown,
                     _leaf_countdown_obj)

        # Standard recursive leaf execution & overflow bailout
        self.assertEqual(_leaf_fib_caller(18), 2584)
        self.assertEqual(_leaf_fib_caller(20), 6765)

        # Crossing MJ_LEAF_MAX_DEPTH (64) seamlessly falls back to fast_entry
        self.assertEqual(_leaf_countdown(80, 0), 80)

        # Heap object returned from self-recursive leaf: verify single owned ref
        class Token:
            pass
        tok = Token()
        wr = weakref.ref(tok)
        self.assertIs(_leaf_countdown_obj(15, tok), tok)
        del tok
        gc.collect()
        self.assertIsNone(wr())

        # RecursionError must still fire cleanly when recursion limit is lowered
        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(120)
            with self.assertRaises(RecursionError):
                _leaf_countdown(200, 0)
        finally:
            sys.setrecursionlimit(old_limit)

        # Mutating the global name of a recursive leaf must invalidate and run
        # the new target instead of calling the stale leaf_entry.
        global _leaf_mut_rec
        orig = _leaf_mut_rec
        for i in range(WARM):
            self.assertEqual(_leaf_mut_rec(3), 6)
        _compile_all(_leaf_mut_rec)
        try:
            _leaf_mut_rec = lambda n: 999 + n
            self.assertEqual(orig(3), 3 + 999 + 2)
        finally:
            _leaf_mut_rec = orig

    def test_leaf_entry_recursive_callee_saved_and_demote(self):
        # P0-1 / P1-1b / P2-1 regression:
        # 1. Recursive leaf_entry with live expressions across recursive calls
        #    and mid-recursion guard bailout (overflow to big int) must preserve
        #    all SysV callee-saved registers in both caller and recursive frames.
        for i in range(WARM):
            self.assertEqual(_leaf_rec_pressure_caller(i & 5, 3, 5, 7),
                             _leaf_rec_pressure_ref(i & 5, 3, 5, 7))
        _compile_all(_leaf_rec_pressure, _leaf_rec_pressure_caller)

        self.assertEqual(_leaf_rec_pressure_caller(7, 11, 13, 17),
                         _leaf_rec_pressure_ref(7, 11, 13, 17))
        # Trigger small-int overflow mid-recursion -> bailout to fast_entry
        big = (1 << 46) - 1
        self.assertEqual(_leaf_rec_pressure_caller(6, big, 3, 5),
                         _leaf_rec_pressure_ref(6, big, 3, 5))

        # 2. Self-recursive function rejected by leaf_entry (non-leaf op on a
        #    cold branch) must demote self-calls cleanly to fast_call instead
        #    of bouncing to cold fallback on every call.
        sink = []
        for i in range(WARM):
            self.assertEqual(_leaf_rec_rejected_demote(i & 5, False, sink),
                             (i & 5) * ((i & 5) + 1) // 2)
        _compile_all(_leaf_rec_rejected_demote)
        self.assertEqual(_leaf_rec_rejected_demote(12, False, sink), 78)
        self.assertEqual(_leaf_rec_rejected_demote(4, True, sink), 10)
        self.assertEqual(sink, [4, 3, 2, 1])

    def test_inline_planned_call_defaults_and_kwdefaults(self):
        # Lever 9A-3: Call.PyGeneral & CallKw.Plan inline frame push +
        # fast_entry / fast_entry_tuple2 + dynamic __defaults__/__kwdefaults__
        # mutation & weakref lifetime checks.
        class Tag:
            pass

        def fn_pos_def(a, b=10, c=20):
            return a + b + c

        def fn_kw_def(a, b, *, flag=False, scale=3):
            return (a + b, (a + b) * (scale if flag else 1))

        def fn_kw_fwd(a, b):
            return fn_kw_def(a, b, flag=True, scale=4)

        def caller(x, y):
            r1 = fn_pos_def(x)
            r2 = fn_pos_def(x, y)
            p1, q1 = fn_kw_def(x, y)
            p2, q2 = fn_kw_fwd(x, y)
            return r1 + r2 + p1 + q1 + p2 + q2

        for i in range(WARM):
            x, y = i & 7, (i + 2) & 7
            self.assertEqual(
                caller(x, y),
                (x + 30) + (x + y + 20) + (x + y) + (x + y) + (x + y) + (x + y) * 4,
            )
        _compile_all(fn_pos_def, fn_kw_def, fn_kw_fwd, caller)

        self.assertEqual(caller(3, 5), (3 + 30) + (8 + 20) + 8 + 8 + 8 + 32)

        # Mutate __defaults__ and __kwdefaults__ at runtime
        fn_pos_def.__defaults__ = (100, 200)
        fn_kw_def.__kwdefaults__["flag"] = True
        fn_kw_def.__kwdefaults__["scale"] = 5
        self.assertEqual(caller(3, 5), (3 + 300) + (8 + 200) + 8 + 40 + 8 + 32)

        # Shrink __defaults__ and remove key from __kwdefaults__ -> TypeError
        fn_pos_def.__defaults__ = (100,)
        with self.assertRaises(TypeError):
            caller(3, 5)
        fn_pos_def.__defaults__ = (10, 20)
        del fn_kw_def.__kwdefaults__["flag"]
        with self.assertRaises(TypeError):
            caller(3, 5)
        fn_kw_def.__kwdefaults__ = None
        with self.assertRaises(TypeError):
            caller(3, 5)

        # Refcount / weakref check for heap objects in defaults & temp args
        t_def = Tag()
        wr_def = weakref.ref(t_def)
        def fn_obj_def(a, *, obj=t_def):
            return (a, obj)
        def obj_caller(x):
            a, b = fn_obj_def(x)
            return a, b
        for _ in range(WARM):
            t_arg = Tag()
            a, b = obj_caller(t_arg)
            self.assertIs(a, t_arg)
            self.assertIs(b, t_def)
        _compile_all(fn_obj_def, obj_caller)
        t_arg = Tag()
        wr_arg = weakref.ref(t_arg)
        a, b = obj_caller(t_arg)
        self.assertIs(a, t_arg)
        self.assertIs(b, t_def)
        del a, b, t_arg, t_def, fn_obj_def, obj_caller
        gc.collect()
        self.assertIsNone(wr_arg())
        self.assertIsNone(wr_def())

    def test_inline_planned_call_datastack_chunk_boundary(self):
        # Regression test: emit_inline_planned_call_guards must require strict
        # `frame_bytes < datastack_limit - datastack_top` (matching
        # _PyThreadState_HasStackSpace). Allowing `==` left datastack_top ==
        # datastack_limit after pushing the callee frame, which fired the
        # _PyThreadState_PopChunk assertion when a nested frame overflowed into
        # a new chunk and returned.
        def helper():
            return 1

        def leaf(x, y=1):
            s = x + y
            for _ in range(1):
                s += helper()
            return s

        def caller(i):
            return leaf(i)

        for i in range(WARM):
            self.assertEqual(caller(i), i + 2)
        _compile_all(caller)

        old_limit = sys.getrecursionlimit()
        sys.setrecursionlimit(max(old_limit, 2000))
        try:
            # Sweep frame sizes and depths to hit the exact chunk boundary
            # where datastack_limit - datastack_top == frame_bytes.
            for extra in range(1, 20):
                args = ", ".join(f"a{j}=0" for j in range(extra))
                ns = {"caller": caller}
                exec(
                    f"def pad(n, {args}):\n"
                    f"    if n > 0:\n"
                    f"        return pad(n - 1)\n"
                    f"    return caller(1)\n",
                    ns,
                )
                pad = ns["pad"]
                for depth in range(1, 220):
                    self.assertEqual(pad(depth), 3)
        finally:
            sys.setrecursionlimit(old_limit)

    def test_leaf_phase2_getitem_attr_and_one_hop_leaf_call(self):
        # Lever 10A-4: widened leaf_entry with GetItem.Tuple/List, GetAttr,
        # tpl_slots, 1-hop leaf -> pure-leaf calls (including counted object
        # return refcount parity & bailout), and RetireFixed live high-water mark.
        seq_t = (10, 20, 30, 40)
        seq_l = [5, 15, 25, 35]
        box = _LeafPhase2Box(7)
        t0, t1 = _LeafPhase2Box(100), _LeafPhase2Box(200)
        objs = (t0, t1)

        for i in range(WARM):
            a, b = _leaf_phase2_outer(seq_t, box, i & 1, objs)
            self.assertEqual(a, seq_t[i & 1] + 8)
            self.assertIs(b, objs[i & 1])
        # Compile inner pure leaves first so one-hop leaf sees jit_leaf_pure=1
        _compile_all(_leaf_phase2_pick, _leaf_phase2_attr)
        _compile_all(_leaf_phase2_one_hop, _leaf_phase2_one_hop_obj)
        _compile_all(_leaf_phase2_outer)

        a, b = _leaf_phase2_outer(seq_t, box, 1, objs)
        self.assertEqual(a, 28)
        self.assertIs(b, t1)

        # Bailout from 1-hop leaf on list/negative index/IndexError
        a2, b2 = _leaf_phase2_outer(seq_l, box, -1, objs)
        self.assertEqual(a2, 43)
        self.assertIs(b2, t1)
        with self.assertRaises(IndexError):
            _leaf_phase2_outer(seq_t, box, 99, objs)

        # Refcount / weakref exact death check for counted object returned through
        # 1-hop leaf -> pure-leaf call
        wr0 = weakref.ref(t0)
        wr1 = weakref.ref(t1)
        del b, b2, t0, t1, objs
        gc.collect()
        self.assertIsNone(wr0())
        self.assertIsNone(wr1())

        # RetireFixed live high-water mark with >16 locals (both early return
        # with low hwm and deep return with all locals live)
        for i in range(WARM):
            self.assertEqual(_many_locals_retire(i, True), 4 * i + 10)
            self.assertEqual(_many_locals_retire(i, False), (4 * i + 10) * 2 + 5)
        _compile_all(_many_locals_retire)
        self.assertEqual(_many_locals_retire(5, True), 30)
        self.assertEqual(_many_locals_retire(5, False), 65)

    def test_osr_non_disruptive_handoff_inside_nested_fast_entry(self):
        # Nested fast_entry and fast_entry_tuple2 chains crossing OSR loops:
        # both rejected short-trip loops (in-frame _PyTRACE_RESUME) and hot
        # compiled traces (MJ_BAIL_OBSERVE / MJ_BAIL_TRACE) execute cleanly
        # without demoting fast_entry or corrupting caller tuple unpacking.
        def inner_pair_loop(n, tag):
            s = 0
            i = 0
            while i < n:
                s += i
                i += 1
            return s, [tag, s]

        def mid_unpack(n, tag):
            total, box = inner_pair_loop(n, tag)
            return total + box[0], box[1]

        def outer(n, tag):
            a, b = mid_unpack(n, tag)
            return a + b

        for i in range(WARM):
            self.assertEqual(outer(3, i), 3 + i + 3)
        _compile_all(inner_pair_loop, mid_unpack, outer)

        # Hot trip count triggers recording & trace OSR inside nested fast_entry_tuple2.
        for k in range(4):
            n = 1500 + k
            expected_s = n * (n - 1) // 2
            self.assertEqual(outer(n, k + 7), expected_s * 2 + k + 7)
        # Early zero-trip fast_entry_tuple2 return still works right afterward.
        self.assertEqual(outer(0, 11), 11)
        self.assertEqual(outer(5, 13), 10 * 2 + 13)


_LEAF_GLOBAL_BIAS = 7


def _leaf_zero():
    return _LEAF_GLOBAL_BIAS


def _leaf_add4(a, b, c, d):
    return (a + b) * c - d


def _leaf_loop_sum(n):
    acc = 0
    i = 0
    while i < n:
        acc += i
        i += 1
    return acc


def _leaf_div(a, b):
    return a // b


def _leaf_div_caller(a, b):
    return _leaf_div(a, b)


class _LeafBox:
    def __init__(self, x, y):
        self.x = x
        self.y = y
        self.obj = None

    def compute(self, k):
        return (self.x + self.y) * k + _LEAF_GLOBAL_BIAS


def _leaf_ret_obj(box):
    return box.obj


def _leaf_ret_obj_caller(box):
    return _leaf_ret_obj(box)


def _leaf_caller(box, bm, v):
    x = _leaf_zero()
    x = _leaf_add4(x, v + 1, 3, 2)
    y = box.compute(v)
    z = bm(v + 1)
    w = _leaf_loop_sum(v + 2)
    return x + y + z + w


def _leaf_expected(box, v):
    x = (_LEAF_GLOBAL_BIAS + (v + 1)) * 3 - 2
    y = (box.x + box.y) * v + _LEAF_GLOBAL_BIAS
    z = (box.x + box.y) * (v + 1) + _LEAF_GLOBAL_BIAS
    w = sum(range(v + 2))
    return x + y + z + w


def _fib_ref(n):
    a, b = 0, 1
    for _ in range(n):
        a, b = b, a + b
    return a


def _leaf_fib(n):
    if n < 2:
        return n
    return _leaf_fib(n - 1) + _leaf_fib(n - 2)


def _leaf_fib_caller(n):
    return _leaf_fib(n)


def _leaf_countdown(n, acc):
    if n <= 0:
        return acc
    return _leaf_countdown(n - 1, acc + 1)


def _leaf_countdown_obj(n, obj):
    if n <= 0:
        return obj
    return _leaf_countdown_obj(n - 1, obj)


def _leaf_mut_rec(n):
    if n <= 0:
        return 0
    return n + _leaf_mut_rec(n - 1)


def _leaf_rec_pressure(n, a, b, c):
    # High live-value pressure across two recursive calls plus arithmetic
    # that forces holds/callee-saved registers and can bail on big-int overflow.
    x = a + b
    y = b + c
    z = a + c
    if n <= 0:
        return x + y + z
    r1 = _leaf_rec_pressure(n - 1, a + 1, b, c)
    r2 = _leaf_rec_pressure(n - 2, a, b + 1, c)
    return r1 + r2 + x - y + z


def _leaf_rec_pressure_caller(n, a, b, c):
    # Keep multiple local values live across the recursive leaf call to verify
    # caller SysV callee-saved registers survive both fast return and bailout.
    k1 = a * 2 + 1
    k2 = b * 3 + 2
    k3 = c * 5 + 3
    k4 = (a + b + c) * 7
    res = _leaf_rec_pressure(n, a, b, c)
    return res + k1 + k2 + k3 + k4


def _leaf_rec_pressure_ref(n, a, b, c):
    def rec(m, u, v, w):
        x = u + v
        y = v + w
        z = u + w
        if m <= 0:
            return x + y + z
        return rec(m - 1, u + 1, v, w) + rec(m - 2, u, v + 1, w) + x - y + z
    return rec(n, a, b, c) + (a * 2 + 1) + (b * 3 + 2) + (c * 5 + 3) + (a + b + c) * 7


def _leaf_rec_rejected_demote(n, record, sink):
    if n <= 0:
        return 0
    if record:
        sink.append(n)
    return n + _leaf_rec_rejected_demote(n - 1, record, sink)


class _LeafPhase2Box:
    def __init__(self, v):
        self.v = v


def _leaf_phase2_pick(seq, idx):
    # Two-loop pure leaf so the inliner leaves it out-of-line and callers
    # exercise 1-hop leaf -> pure-leaf direct calls (and tpl_slots GetItem).
    i = 0
    while i < 1:
        v = seq[idx]
        i += 1
    j = 0
    while j < 1:
        j += 1
    return v


def _leaf_phase2_attr(obj, k):
    i = 0
    acc = 0
    while i < 1:
        acc = obj.v + k
        i += 1
    j = 0
    while j < 1:
        j += 1
    return acc


def _leaf_phase2_one_hop(seq, obj, idx):
    item = _leaf_phase2_pick(seq, idx)
    val = _leaf_phase2_attr(obj, item)
    return val + 1


def _leaf_phase2_one_hop_obj(seq, idx):
    return _leaf_phase2_pick(seq, idx)


def _leaf_phase2_outer(seq, obj, idx, objs):
    a = _leaf_phase2_one_hop(seq, obj, idx)
    b = _leaf_phase2_one_hop_obj(objs, idx)
    return a, b


def _many_locals_retire(x, early):
    a0 = x + 1; a1 = x + 2; a2 = x + 3; a3 = x + 4
    if early:
        return a0 + a1 + a2 + a3
    a4 = _LeafPhase2Box(a0); a5 = _LeafPhase2Box(a1)
    a6 = _LeafPhase2Box(a2); a7 = _LeafPhase2Box(a3)
    a8 = [a4, a5]; a9 = [a6, a7]; a10 = (a8, a9); a11 = a4.v + a5.v
    a12 = a6.v + a7.v; a13 = a11 + a12; a14 = a13 * 2; a15 = a14 + 1
    a16 = _LeafPhase2Box(a15); a17 = _LeafPhase2Box(a16.v)
    a18 = (a16, a17); a19 = len(a18)
    return a17.v + a19 + len(a10)


if __name__ == "__main__":
    unittest.main()
