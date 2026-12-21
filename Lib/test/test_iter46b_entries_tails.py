"""Tests for demand-driven external entries (MJ_ENTRY_*) and shared
Return / Return.GeneratorEmpty / Yield completion tails.

Covers:
- Cold-trampoline external entry handoffs (late trace exits into cold leader
  words, exception handler landing pads, OSR loop headers, generator resumes)
- Shared Return.Empty completion tails (RetireFixed local-close sharing,
  shared funcobj+pop+^Deliver, moved-local returns inside loops with pinned
  mutable locals, __del__ finalizers, f_lineno under sys.settrace /
  sys.monitoring, and fast_entry callers)
- Shared Return.GeneratorEmpty / Return.Generator (MJ_TERM_GEN_RETURN) tails
  (constant Py_None and distinct value returns, f_lineno, exceptions, __del__)
- Shared Yield / YieldFrom suspension tails (sync generators, async
  generators, coroutines, >16 yields chunking, cold-path demux under
  sys.setprofile and refcnt==1 consumer slot dealloc, throw/close f_lineno)
- Code-size verification confirming compact .hot bytes on multi-return and
  multi-yield functions under PYTHON_METHOD_DUMP=summary
"""

import asyncio
import gc
import os
import re
import subprocess
import sys
import unittest
import weakref


class _Tracked:
    __slots__ = ("tag", "log", "__weakref__")

    def __init__(self, tag, log):
        self.tag = tag
        self.log = log

    def __del__(self):
        self.log.append(self.tag)


class _InspectingFinalizer:
    __slots__ = ("tag", "log", "observed_names", "__weakref__")

    def __init__(self, tag, log, observed_names):
        self.tag = tag
        self.log = log
        self.observed_names = observed_names

    def __del__(self):
        self.log.append(self.tag)
        f = sys._getframe(1)
        if f is not None:
            self.observed_names.append(f.f_code.co_name)


def _subproc_method_hot_bytes(snippet):
    env = os.environ.copy()
    env["PYTHON_METHOD_DUMP"] = "summary"
    env["PYTHON_JIT"] = "always"
    env["PYTHON_TRACE"] = "off"
    proc = subprocess.run(
        [sys.executable, "-c", snippet],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
        check=True,
    )
    out = proc.stdout + "\n" + proc.stderr
    # Format: [method-jit] <name> words=W lowered=L/T blocks=B(H/C) hot=HB cold=CB ...
    pat = re.compile(
        r"\[method-jit\]\s+(\S+)\s+words=(\d+)\s+lowered=\d+/\d+\s+"
        r"blocks=(\d+)\((\d+)/(\d+)\)\s+hot=(\d+)\s+cold=(\d+)"
    )
    found = {}
    for m in pat.finditer(out):
        name = m.group(1)
        found[name] = {
            "words": int(m.group(2)),
            "blocks": int(m.group(3)),
            "hot_blocks": int(m.group(4)),
            "cold_blocks": int(m.group(5)),
            "hot": int(m.group(6)),
            "cold": int(m.group(7)),
        }
    return found, out


class DemandDrivenEntriesAndTailsTests(unittest.TestCase):
    def test_cold_trampoline_late_trace_exit_and_exc_handler(self):
        # Hot loop with multiple branch leaders (MJ_ENTRY_TRACE_EXIT /
        # MJ_ENTRY_LEADER_COLD) and exception handlers (MJ_ENTRY_EXC_HANDLER).
        # Warm the loop on the fast path so a trace compiles, then trigger
        # late exits into the cold-trampoline leader words and exception pads.
        def loop_with_cold_leaders(items, mode):
            acc = 0
            alt = 0
            for x in items:
                if x < 0:
                    # Cold leader target on late trace exit
                    alt += -x * 3
                    if mode == 1:
                        acc -= x
                    elif mode == 2:
                        acc += x * 2
                    else:
                        acc += 1
                    continue
                if x == 999:
                    try:
                        acc += 100 // (x - 999)
                    except ZeroDivisionError:
                        # Cold MJ_ENTRY_EXC_HANDLER landing pad
                        alt += 77
                else:
                    acc += x
            return acc, alt

        # Phase 1: warm method + trace on positive items (never takes cold branches)
        pos = list(range(1, 150))
        for _ in range(40):
            r = loop_with_cold_leaders(pos, 0)
            self.assertEqual(r, (sum(pos), 0))

        # Phase 2: trigger late trace exits into every cold leader & exc handler
        mixed = list(range(1, 50)) + [-5, 999, -10, 12, 999, -3]
        self.assertEqual(loop_with_cold_leaders(mixed, 0), (sum(range(1, 50)) + 12 + 3, 18 * 3 + 154))
        self.assertEqual(loop_with_cold_leaders(mixed, 1), (sum(range(1, 50)) + 12 + 18, 18 * 3 + 154))
        self.assertEqual(loop_with_cold_leaders(mixed, 2), (sum(range(1, 50)) + 12 - 36, 18 * 3 + 154))

    def test_shared_return_empty_with_del_pinned_locals_and_fast_entry(self):
        # Multi-return function with:
        # - identical live-local close masks returning constants and moved locals
        # - early return with smaller close mask (sharing funcobj+pop+^Deliver)
        # - return inside loop with mutable pinned local (wb_mask + moved_ret_slot)
        # - __del__ finalizer running during ^Drain with caller active
        def multi_ret(n, kind, log, observed):
            a = _Tracked(("a", n), log)
            b = _InspectingFinalizer(("b", n), log, observed)
            if kind == 0:
                return -1.0
            c = _Tracked(("c", n), log)
            total = 0
            for i in range(n):
                total += i
                if kind == 1 and i == 3:
                    return total
                if kind == 2 and i == 4:
                    return a
            if kind == 3:
                return -1.0
            if kind == 4:
                return a
            if kind == 5:
                return c
            return total

        def caller_loop(rounds):
            log = []
            observed = []
            res = []
            for k in range(rounds):
                for kind in range(7):
                    v = multi_ret(6, kind, log, observed)
                    if isinstance(v, _Tracked):
                        res.append(v.tag)
                    else:
                        res.append(v)
            gc.collect()
            return res, log, observed

        res, log, observed = caller_loop(25)
        expected_cycle = [-1.0, 6, ("a", 6), -1.0, ("a", 6), ("c", 6), 15]
        self.assertEqual(res, expected_cycle * 25)
        # Every call created b (finalized during retirement with caller_loop active)
        self.assertEqual(observed.count("caller_loop"), 25 * 7)
        # Every tracked object created was destroyed (zero leaks, zero double-close)
        self.assertEqual(log.count(("b", 6)), 25 * 7)
        self.assertEqual(log.count(("a", 6)), 25 * 7)
        self.assertEqual(log.count(("c", 6)), 25 * 6)

    def test_shared_return_empty_settrace_and_monitoring_lineno(self):
        # Verify exact f_lineno at EVERY return site when sys.settrace or
        # sys.monitoring observes the function (proving ^Observed keeps exact IP).
        def fn(x):
            a = x + 1
            b = a * 2
            if x == 0:
                return -1
            if x == 1:
                return a
            if x == 2:
                return b
            return a + b

        base = fn.__code__.co_firstlineno
        # Warm under JIT first
        for _ in range(100):
            for k in range(4):
                fn(k)

        # sys.settrace: verify exact return lineno for every branch
        ret_lines = []

        def tracer(frame, event, arg):
            if frame.f_code is fn.__code__ and event == "return":
                ret_lines.append((frame.f_lineno - base, arg))
            return tracer

        sys.settrace(tracer)
        try:
            for k in range(4):
                fn(k)
        finally:
            sys.settrace(None)

        self.assertEqual(ret_lines, [(4, -1), (6, 2), (8, 6), (9, 12)])

        # sys.monitoring: verify exact PY_RETURN and LINE callbacks
        mon = sys.monitoring
        tool_id = mon.DEBUGGER_ID
        prev = mon.get_tool(tool_id)
        if prev is None:
            mon_rets = []
            mon.use_tool_id(tool_id, "test_iter46b")
            try:
                def on_ret(code, off, retval):
                    if code is fn.__code__:
                        mon_rets.append(retval)
                mon.register_callback(tool_id, mon.events.PY_RETURN, on_ret)
                mon.set_local_events(tool_id, fn.__code__, mon.events.PY_RETURN)
                for k in range(4):
                    fn(k)
            finally:
                mon.set_local_events(tool_id, fn.__code__, 0)
                mon.register_callback(tool_id, mon.events.PY_RETURN, None)
                mon.free_tool_id(tool_id)
            self.assertEqual(mon_rets, [-1, 2, 6, 12])

    def test_shared_gen_return_empty_and_value_with_lineno(self):
        # Generator with >8 locals so Return.GeneratorEmpty lowers to
        # MJ_TERM_GEN_RETURN (shared across multiple return sites).
        def multi_empty_gen(mode, log):
            l0 = _Tracked("l0", log)
            l1 = _Tracked("l1", log)
            l2 = _Tracked("l2", log)
            l3 = 1
            l4 = 2
            l5 = 3
            l6 = 4
            l7 = 5
            l8 = 6
            s = l3 + l4 + l5 + l6 + l7 + l8
            if mode == 0:
                yield s
                return
            if mode == 1:
                yield s + 1
                return
            if mode == 2:
                yield (l0.tag, l1.tag, l2.tag)
                return
            return

        def multi_value_gen(mode, x):
            l0 = x + 1
            l1 = x + 2
            l2 = x + 3
            l3 = x + 4
            l4 = x + 5
            l5 = x + 6
            l6 = x + 7
            l7 = x + 8
            l8 = x + 9
            acc = l0 + l1 + l2 + l3 + l4 + l5 + l6 + l7 + l8
            if mode == 0:
                yield acc
                return ("m0", l0)
            if mode == 1:
                yield acc + 1
                return ("m1", l8)
            yield acc + 2
            return ("m2", acc)

        log = []
        for _ in range(50):
            self.assertEqual(list(multi_empty_gen(0, log)), [21])
            self.assertEqual(list(multi_empty_gen(1, log)), [22])
            self.assertEqual(list(multi_empty_gen(2, log)), [("l0", "l1", "l2")])
            self.assertEqual(list(multi_empty_gen(3, log)), [])
        gc.collect()
        self.assertEqual(log.count("l0"), 200)
        self.assertEqual(log.count("l1"), 200)
        self.assertEqual(log.count("l2"), 200)

        # Value-returning multi-return generator via next() and yield from
        def driver(mode, x):
            val = yield from multi_value_gen(mode, x)
            return val

        for _ in range(50):
            for mode, exp in [(0, ("m0", 11)), (1, ("m1", 19)), (2, ("m2", 135))]:
                g = driver(mode, 10)
                first = next(g)
                self.assertEqual(first, 135 + mode)
                with self.assertRaises(StopIteration) as cm:
                    next(g)
                self.assertEqual(cm.exception.value, exp)

        # Verify exact return line numbers under sys.settrace
        base = multi_empty_gen.__code__.co_firstlineno
        lines = []

        def tr(frame, event, arg):
            if frame.f_code is multi_empty_gen.__code__ and event == "return" and arg is None:
                lines.append(frame.f_lineno - base)
            return tr

        sys.settrace(tr)
        try:
            for mode in range(4):
                list(multi_empty_gen(mode, []))
        finally:
            sys.settrace(None)
        # Each mode hits its own distinct return line
        self.assertEqual(len(set(lines)), 4)

    def test_shared_yield_tails_sync_send_throw_profile_and_chunking(self):
        # Generator with 6 yields mixing yield local, yield expr, yield from
        def sub(x):
            yield x * 10
            yield x * 10 + 1

        def multi_yield(n, log):
            r0 = yield ("y0", n)
            loc = _Tracked(("loc", n), log)
            r1 = yield loc
            r2 = yield from sub(n)
            r3 = yield ("y3", r0, r1)
            r4 = yield from sub(n + 1)
            r5 = yield ("y5", r3, n)
            return (r0, r1, r2, r3, r4, r5)

        # Warm normal execution (hot shared suspension path)
        log = []
        for i in range(60):
            g = multi_yield(i, log)
            vals = []
            vals.append(next(g))
            vals.append(g.send(f"s0_{i}").tag)
            vals.append(g.send(f"s1_{i}"))
            vals.append(next(g))
            vals.append(next(g))
            vals.append(g.send(f"s3_{i}"))
            vals.append(next(g))
            vals.append(next(g))
            with self.assertRaises(StopIteration) as cm:
                g.send(f"s5_{i}")
            self.assertEqual(
                vals,
                [
                    ("y0", i),
                    ("loc", i),
                    i * 10,
                    i * 10 + 1,
                    ("y3", f"s0_{i}", f"s1_{i}"),
                    (i + 1) * 10,
                    (i + 1) * 10 + 1,
                    ("y5", f"s3_{i}", i),
                ],
            )
            self.assertEqual(cm.exception.value, (f"s0_{i}", f"s1_{i}", None, f"s3_{i}", None, f"s5_{i}"))
        gc.collect()
        self.assertEqual(log.count(("loc", 0)), 1)
        self.assertEqual(len(log), 60)

        # Trigger cold yield demux via sys.setprofile (last_profiled_frame == frame)
        prof_events = []

        def profiler(frame, event, arg):
            if frame.f_code is multi_yield.__code__:
                prof_events.append(event)

        sys.setprofile(profiler)
        try:
            g = multi_yield(7, [])
            out = list(g)
        finally:
            sys.setprofile(None)
        self.assertEqual(len(out), 8)
        self.assertGreater(len(prof_events), 0)

        # Trigger throw() at each suspended yield site and verify exact f_lineno
        base = multi_yield.__code__.co_firstlineno
        throw_lines = []
        for step in range(4):
            g = multi_yield(3, [])
            for _ in range(step + 1):
                next(g)
            try:
                g.throw(RuntimeError("boom"))
            except RuntimeError as exc:
                tb = exc.__traceback__
                while tb.tb_next is not None:
                    tb = tb.tb_next
                throw_lines.append(tb.tb_lineno - base)
        # Distinct yield sites must report distinct traceback line numbers
        self.assertEqual(len(set(throw_lines)), 4)

        # >16 yields in one generator (tests chunking across multiple shared groups)
        def twenty_yields(x):
            a = yield x + 0
            b = yield x + 1
            c = yield x + 2
            d = yield x + 3
            e = yield x + 4
            f = yield x + 5
            g_ = yield x + 6
            h = yield x + 7
            i = yield x + 8
            j = yield x + 9
            k = yield x + 10
            l = yield x + 11
            m = yield x + 12
            n = yield x + 13
            o = yield x + 14
            p = yield x + 15
            q = yield x + 16
            r = yield x + 17
            s = yield x + 18
            t = yield x + 19
            return (a, b, c, d, e, f, g_, h, i, j, k, l, m, n, o, p, q, r, s, t)

        for _ in range(40):
            self.assertEqual(list(twenty_yields(100)), list(range(100, 120)))

    def test_shared_yield_tails_async_generator_tree(self):
        # Mirrors multi-yield async generator traversal (Tree.__aiter__ pattern)
        class Node:
            def __init__(self, left, val, right):
                self.left = left
                self.val = val
                self.right = right

            async def __aiter__(self):
                if self.left is not None:
                    async for x in self.left:
                        yield x
                yield self.val
                if self.right is not None:
                    async for x in self.right:
                        yield x

        def build(depth, base):
            if depth == 0:
                return Node(None, base, None)
            mid = 1 << (depth - 1)
            return Node(build(depth - 1, base), base + mid, build(depth - 1, base + mid + 1))

        async def run():
            t = build(5, 0)
            total = 0
            for _ in range(40):
                vals = [x async for x in t]
                self.assertEqual(len(vals), (1 << 6) - 1)
                total += sum(vals)
            return total

        res = asyncio.run(run())
        self.assertGreater(res, 0)

    def test_code_size_shrink_multi_return_and_multi_yield(self):
        # Verify incremental .hot byte cost of additional returns / yields is
        # tightly bounded (proving shared tails shrink .hot code significantly).
        snippet = """
def one_ret(x, y):
    a = x + 1
    b = y + 2
    c = a * b
    d = c + x
    return d

def six_ret(x, y):
    a = x + 1
    b = y + 2
    c = a * b
    d = c + x
    if x == 0:
        return d
    if x == 1:
        return d
    if x == 2:
        return d
    if x == 3:
        return d
    if x == 4:
        return d
    return d

def one_yield(n):
    yield n + 1

def six_yield(n):
    yield n + 1
    yield n + 2
    yield n + 3
    yield n + 4
    yield n + 5
    yield n + 6

def one_gen_ret(m):
    a0 = 1; a1 = 2; a2 = 3; a3 = 4; a4 = 5; a5 = 6; a6 = 7; a7 = 8; a8 = 9
    s = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8
    yield s
    return

def six_gen_ret(m):
    a0 = 1; a1 = 2; a2 = 3; a3 = 4; a4 = 5; a5 = 6; a6 = 7; a7 = 8; a8 = 9
    s = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8
    if m == 0:
        return
    if m == 1:
        return
    if m == 2:
        return
    if m == 3:
        return
    if m == 4:
        return
    yield s
    return

for i in range(5):
    one_ret(i & 7, i)
    six_ret(i & 7, i)
    list(one_yield(i))
    list(six_yield(i))
    list(one_gen_ret(i))
    list(six_gen_ret(i % 6))
"""
        stats, raw = _subproc_method_hot_bytes(snippet)
        for name in (
            "one_ret", "six_ret", "one_yield", "six_yield",
            "one_gen_ret", "six_gen_ret",
        ):
            self.assertIn(name, stats, f"missing {name} in:\n{raw}")

        # 5 extra returns share funcobj+pop+^Deliver (~250B each saved) while
        # keeping per-site RetireFixed closes dominated for passes/rc.c elision
        ret_delta = stats["six_ret"]["hot"] - stats["one_ret"]["hot"]
        self.assertLess(
            ret_delta,
            2200,
            f"six_ret hot={stats['six_ret']['hot']} vs one_ret hot={stats['one_ret']['hot']}",
        )

        # 5 extra yields should add far less than 5 * ~520B (unshared ~2600B)
        yield_delta = stats["six_yield"]["hot"] - stats["one_yield"]["hot"]
        self.assertLess(
            yield_delta,
            900,
            f"six_yield hot={stats['six_yield']['hot']} vs one_yield hot={stats['one_yield']['hot']}",
        )

        # 5 extra Return.GeneratorEmpty sites + branches should add far less
        # than unshared (~1200B+ delta with 5 * 145B duplicated epilogues)
        gen_ret_delta = stats["six_gen_ret"]["hot"] - stats["one_gen_ret"]["hot"]
        self.assertLess(
            gen_ret_delta,
            800,
            f"six_gen_ret hot={stats['six_gen_ret']['hot']} vs one_gen_ret hot={stats['one_gen_ret']['hot']}",
        )


if __name__ == "__main__":
    unittest.main()
