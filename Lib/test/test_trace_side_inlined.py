"""Side traces grown from exits inside inlined frames, thrash-accounting
for linked transitions, and direct side-trace linking.

Exercises:
- Polymorphic receiver dispatch inside inlined callees at depths 1, 2, and 3
  (richards/deltablue-style dispatch) growing linked side traces without
  thrashing back to baseline.
- Refcount balance, exceptions raised inside inlined side traces, finalizers
  and GC during inlined side traces, completing calls (__init__), and float
  (including NaN) / int / bool / index / dup dirty-home restores across direct
  fast-link trampolines.
- Unlinking and reclamation when a code inlined only in a side trace is
  observed or when the root tree is unlinked.
- 10,000-iteration 50/50 alternating linked side-trace loop with zero thrash
  under PYTHON_TRACE=on.
- All trace modes: on, always, exits, deopt.
"""

import ast
import sys
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_side_info"):
    raise unittest.SkipTest("tracing is compiled out")

PRELUDE = """
import gc
import math
import sys
import _testinternalcapi as t

def trees(fn):
    return {e[0]: t.trace_side_info(fn.__code__, e[0])
            for e in t.trace_entries(fn.__code__)
            if t.trace_side_info(fn.__code__, e[0])}

def tree_of(fn):
    return max(trees(fn).values(), key=len, default=[])

def stats():
    return t.trace_side_stats()

def delta(before):
    after = t.trace_side_stats()
    return {k: after[k] - before[k] for k in before}

def aborts():
    return t.trace_aborts()
"""


def run(source, jit="always", trace="always"):
    script = textwrap.dedent(PRELUDE) + "\n" + textwrap.dedent(source)
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT=jit, PYTHON_TRACE=trace, __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


JIT = unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")


@JIT
class InlinedSideTraceTests(unittest.TestCase):

    def test_polymorphic_dispatch_inside_inlined_callee_depth1(self):
        # richards/deltablue style: root loop calls step(obj, acc) which is
        # inlined at depth 1, and step() dispatches polymorphically to
        # obj.run(acc) / constraint.execute(acc) across 3 subclasses.
        got = run("""
            class TaskA:
                def __init__(self, v):
                    self.v = v
                def run(self, acc):
                    return acc + self.v

            class TaskB:
                def __init__(self, v):
                    self.v = v
                def run(self, acc):
                    return acc + self.v * 2

            class TaskC:
                def __init__(self, v):
                    self.v = v
                def run(self, acc):
                    return acc - self.v

            def step(task, acc):
                return task.run(acc)

            def schedule(tasks):
                acc = 0
                for task in tasks:
                    acc = step(task, acc)
                return acc

            a_tasks = [TaskA(1)] * 500
            b_tasks = [TaskB(2)] * 500
            c_tasks = [TaskC(1)] * 500
            mixed = [TaskA(3), TaskB(4), TaskC(2)] * 400
            expect_mixed = (3 + 8 - 2) * 400

            for _ in range(3):
                assert schedule(a_tasks) == 500
            for _ in range(3):
                assert schedule(b_tasks) == 2000
            for _ in range(3):
                assert schedule(c_tasks) == -500
            for _ in range(3):
                assert schedule(mixed) == expect_mixed

            before_thrash = aborts().get("thrash", 0)
            s = stats()
            res = schedule(mixed)
            d = delta(s)
            after_thrash = aborts().get("thrash", 0)
            tree = tree_of(schedule)
            print((res == expect_mixed, len(tree), d, after_thrash - before_thrash))
        """)
        ok, ntraces, d, thrash = got
        self.assertTrue(ok)
        self.assertGreaterEqual(ntraces, 2)
        self.assertEqual(thrash, 0)
        self.assertGreaterEqual(d["exits_linked"], 400)
        self.assertLessEqual(d["exits_to_copy"], 5)

    def test_inlined_side_traces_depth2_and_depth3(self):
        # Side traces grown from exits nested 2 and 3 inlined frames deep.
        got = run("""
            class OpAdd:
                def apply(self, x):
                    return x + 3

            class OpSub:
                def apply(self, x):
                    return x - 1

            def depth3_leaf(op, x, flag):
                if flag:
                    return op.apply(x) + 1
                return op.apply(x) - 1

            def depth2_mid(op, x, flag):
                y = depth3_leaf(op, x, flag)
                return y + 2

            def depth1_outer(op, x, flag):
                return depth2_mid(op, x, flag)

            def drive_depth2(ops):
                acc = 0
                for i, op in enumerate(ops):
                    acc = depth2_mid(op, acc, (i & 1) == 0)
                return acc

            def drive_depth3(ops):
                acc = 0
                for i, op in enumerate(ops):
                    acc = depth1_outer(op, acc, (i & 1) == 0)
                return acc

            ops_a = [OpAdd()] * 400
            ops_b = [OpSub()] * 400
            ops_mix = [OpAdd(), OpSub()] * 300

            def ref(ops):
                acc = 0
                for i, op in enumerate(ops):
                    base = acc + 3 if isinstance(op, OpAdd) else acc - 1
                    acc = base + (1 if (i & 1) == 0 else -1) + 2
                return acc

            expect_mix = ref(ops_mix)
            for fn in (drive_depth2, drive_depth3):
                for _ in range(3):
                    assert fn(ops_a) == ref(ops_a)
                for _ in range(3):
                    assert fn(ops_b) == ref(ops_b)
                for _ in range(3):
                    assert fn(ops_mix) == expect_mix

            s2 = stats()
            r2 = drive_depth2(ops_mix)
            d2 = delta(s2)
            s3 = stats()
            r3 = drive_depth3(ops_mix)
            d3 = delta(s3)
            print((r2 == expect_mix, r3 == expect_mix,
                   len(tree_of(drive_depth2)), len(tree_of(drive_depth3)),
                   d2, d3))
        """)
        ok2, ok3, n2, n3, d2, d3 = got
        self.assertTrue(ok2)
        self.assertTrue(ok3)
        self.assertGreaterEqual(n2, 2)
        self.assertGreaterEqual(n3, 2)
        self.assertGreater(d2["exits_linked"], 0)
        self.assertGreater(d3["exits_linked"], 0)
        self.assertLessEqual(d2["exits_to_copy"], 5)
        self.assertLessEqual(d3["exits_to_copy"], 5)

    def test_completing_init_inside_inlined_side_trace(self):
        # __init__ is a completing call (IR_COMPLETE_HEAD): verify side traces
        # grown inside an inlined __init__ propagate the completion cleanly.
        got = run("""
            class Node:
                def __init__(self, x, flip):
                    if flip:
                        self.val = x * 2 + 1
                    else:
                        self.val = x + 3

            def build(n, flip_at):
                total = 0
                for i in range(n):
                    node = Node(i, i >= flip_at)
                    total += node.val
                return total

            expect_a = sum(i + 3 for i in range(400))
            expect_b = sum(i * 2 + 1 for i in range(400))
            expect_m = sum((i * 2 + 1) if i >= 200 else (i + 3) for i in range(400))
            for _ in range(3):
                assert build(400, 400) == expect_a
            for _ in range(3):
                assert build(400, 0) == expect_b
            s = stats()
            res = build(400, 200)
            d = delta(s)
            print((res == expect_m, len(tree_of(build)), d))
        """)
        ok, ntraces, d = got
        self.assertTrue(ok)
        self.assertGreaterEqual(ntraces, 2)
        self.assertGreaterEqual(d["exits_linked"], 190)

    def test_refcounts_balance_in_inlined_side_traces(self):
        got = run("""
            class Box:
                def __init__(self, v):
                    self.v = v

            def pick(b, cut, fallback):
                if b.v < cut:
                    return b
                return fallback

            def scan(boxes, cut, fallback):
                last = fallback
                hits = 0
                for b in boxes:
                    got = pick(b, cut, fallback)
                    if got is b:
                        hits += 1
                    last = got
                return hits, last

            boxes = [Box(i) for i in range(200)]
            fb = Box(-1)
            gc.collect()
            before = [sys.getrefcount(b) for b in boxes]
            fb_before = sys.getrefcount(fb)

            for _ in range(3):
                assert scan(boxes, 200, fb)[0] == 200
            for _ in range(3):
                assert scan(boxes, 0, fb)[0] == 0
            r1 = scan(boxes, 100, fb)[0]
            r2 = scan(boxes, 50, fb)[0]
            gc.collect()
            after = [sys.getrefcount(b) for b in boxes]
            fb_after = sys.getrefcount(fb)
            drift = [a - b for a, b in zip(after, before) if a != b]
            print((r1, r2, drift, fb_after - fb_before, len(tree_of(scan))))
        """)
        r1, r2, drift, fb_drift, ntraces = got
        self.assertEqual((r1, r2), (100, 50))
        self.assertEqual(drift, [])
        self.assertEqual(fb_drift, 0)
        self.assertGreaterEqual(ntraces, 2)

    def test_exception_inside_inlined_side_trace(self):
        got = run("""
            class Boom(Exception):
                pass

            def inner(x):
                if x < 0:
                    raise Boom(x)
                if x & 1:
                    return x * 3
                return x + 1

            def outer(items):
                total = 0
                for x in items:
                    total += inner(x)
                return total

            evens = [2] * 300
            mixed = [2, 3] * 200
            for _ in range(3):
                assert outer(evens) == 900
            for _ in range(3):
                assert outer(mixed) == (3 + 9) * 200

            caught = []
            for bad in ([2, 3, -5, 2], [3, -7, 3]):
                try:
                    outer(bad)
                except Boom as e:
                    caught.append(e.args[0])

            after = outer(mixed)
            print((caught, after == (3 + 9) * 200, len(tree_of(outer))))
        """)
        caught, ok_after, ntraces = got
        self.assertEqual(caught, [-5, -7])
        self.assertTrue(ok_after)
        self.assertGreaterEqual(ntraces, 2)

    def test_finalizers_and_gc_during_inlined_side_trace(self):
        got = run("""
            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def process(x, flag):
                tmp = Tracked(x)
                if flag:
                    return tmp.tag + 10
                return tmp.tag + 1

            def run_loop(n, flip_at):
                s = 0
                for i in range(n):
                    s += process(i, i >= flip_at)
                    if i == 150:
                        gc.collect()
                return s

            for _ in range(3):
                run_loop(100, 100)
            for _ in range(3):
                run_loop(100, 0)
            finalized.clear()
            res = run_loop(200, 100)
            gc.collect()
            expect = sum((i + 10 if i >= 100 else i + 1) for i in range(200))
            print((res == expect, len(finalized) == 200, len(tree_of(run_loop))))
        """)
        ok, all_finalized, ntraces = got
        self.assertTrue(ok)
        self.assertTrue(all_finalized)
        self.assertGreaterEqual(ntraces, 2)

    def test_unlinking_and_monitoring_inlined_side_callee(self):
        # Observe a callee that is ONLY inlined in a side trace (not the root
        # trace): monitoring must unlink the whole tree, and reclamation must
        # free every trace cleanly.
        got = run("""
            class A:
                def work(self, x):
                    return x + 1

            class B:
                def work(self, x):
                    return x + 5

            def helper(obj, x):
                return obj.work(x)

            def driver(objs):
                s = 0
                for o in objs:
                    s = helper(o, s)
                return s

            as_list = [A()] * 300
            bs_list = [B()] * 300
            for _ in range(3):
                assert driver(as_list) == 300
            for _ in range(3):
                assert driver(bs_list) == 1500

            before_trees = len(tree_of(driver))
            sys.monitoring.use_tool_id(4, "side_inlined_obs")
            seen = []
            sys.monitoring.register_callback(
                4, sys.monitoring.events.LINE, lambda code, line: seen.append(line))
            sys.monitoring.set_local_events(
                4, B.work.__code__, sys.monitoring.events.LINE)
            obs_res = driver([B()] * 10)
            gone = not trees(driver)
            sys.monitoring.set_local_events(4, B.work.__code__, 0)
            sys.monitoring.free_tool_id(4)
            t.trace_reclaim()
            dead_after = t.trace_info()[2]
            after_res = driver(bs_list)
            print((before_trees >= 2, obs_res == 50, gone, len(seen) >= 10,
                   dead_after == 0, after_res == 1500))
        """)
        self.assertEqual(got, (True, True, True, True, True, True))

    def test_alternating_10000_zero_thrash_default_mode(self):
        # 50/50 alternating linked side-trace loop for 10,000 iterations under
        # PYTHON_TRACE=on: must stay COMPILED with ZERO thrash aborts!
        got = run("""
            class Left:
                def step(self, x):
                    return x + 1

            class Right:
                def step(self, x):
                    return x + 2

            def dispatch(obj, x):
                return obj.step(x)

            def alt_loop(n, objs):
                s = 0
                for i in range(n):
                    if i & 1:
                        s += 3
                    else:
                        s += 1
                    s = dispatch(objs[i & 1], s)
                return s

            def run_test():
                objs = (Left(), Right())
                before_thrash = aborts().get("thrash", 0)
                expect = sum((3 if i & 1 else 1) + (2 if i & 1 else 1) for i in range(10000))
                for _ in range(3):
                    assert alt_loop(10000, objs) == expect
                s = stats()
                res = alt_loop(10000, objs)
                d = delta(s)
                after_thrash = aborts().get("thrash", 0)
                entries = [(e[1], e[5]) for e in t.trace_entries(alt_loop.__code__)]
                return (res == expect, after_thrash - before_thrash, entries, d,
                        len(tree_of(alt_loop)))
            print(run_test())
        """, jit="always", trace="on")
        ok, thrash, entries, d, ntraces = got
        self.assertTrue(ok)
        self.assertEqual(thrash, 0)
        # COMPILED == 2, has_trace == True
        self.assertEqual(entries, [(2, True)])
        self.assertGreaterEqual(ntraces, 2)
        self.assertGreaterEqual(d["exits_linked"], 9000)
        self.assertLessEqual(d["exits_to_copy"], 2)

    def test_direct_fast_link_restores_floats_and_nan(self):
        # Exercise DOUBLE (both finite and NaN!), INT, BOOL, STORE dirty homes
        # across direct fast-link trampolines.
        got = run("""
            def mixed_types(xs):
                facc = 0.0
                iacc = 0
                flag = False
                for x in xs:
                    if x > 0.0:
                        facc = facc + x
                        iacc = iacc + 1
                        flag = True
                    else:
                        facc = facc - x
                        iacc = iacc + 2
                        flag = False
                return facc, iacc, flag

            pos = [1.5] * 200
            neg = [-2.5] * 200
            alt = [1.5, -2.5] * 200
            for _ in range(3):
                assert mixed_types(pos) == (300.0, 200, True)
            for _ in range(3):
                assert mixed_types(neg) == (500.0, 400, False)
            s = stats()
            res_alt = mixed_types(alt)
            d = delta(s)
            nan_res = mixed_types([1.5, float("nan"), -2.5, 1.5])
            print((res_alt == (800.0, 600, False),
                   math.isnan(nan_res[0]) and nan_res[1] == 6 and nan_res[2] is True,
                   d["exits_linked"] >= 350, d["exits_to_copy"] <= 2))
        """)
        self.assertEqual(got, (True, True, True, True))

    def test_stress_modes_inlined_side_traces(self):
        # Verify soundness across all 4 trace modes: on, always, exits, deopt.
        workload = """
            class A:
                def f(self, x):
                    return x + 1
            class B:
                def f(self, x):
                    return x * 2
            def wrap(o, x):
                return o.f(x)
            def run_it(seq):
                s = 0
                for i, o in enumerate(seq):
                    if i & 1:
                        s = wrap(o, s)
                    else:
                        s += 1
                return s
            seq = [A(), B()] * 80
            def ref(seq):
                s = 0
                for i, o in enumerate(seq):
                    if i & 1:
                        s = o.f(s)
                    else:
                        s += 1
                return s
            expect = ref(seq)
            ok = all(run_it(seq) == expect for _ in range(6))
            print(ok)
        """
        for mode in ("on", "always", "exits", "deopt"):
            with self.subTest(trace=mode):
                self.assertTrue(run(workload, jit="always", trace=mode))


if __name__ == "__main__":
    unittest.main()
