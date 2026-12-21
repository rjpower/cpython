import asyncio
import gc
import sys
import unittest


def _make_multi_branch_source(nbranches):
    lines = [
        "def multi_branch(items):",
        "    total = 0",
        "    for x in items:",
    ]
    for k in range(nbranches):
        lines.append(f"        if x == {k}:")
        lines.append(f"            total += {k + 1}")
        lines.append("            continue")
    lines.extend([
        "        try:",
        "            if x < 0:",
        "                raise ValueError(x)",
        "            total += x",
        "        except ValueError:",
        "            total -= 1",
        "        else:",
        "            total += 10",
        "        finally:",
        "            total += 1",
        "    else:",
        "        total += 100",
        "    return total",
    ])
    return "\n".join(lines) + "\n"


def _make_source_only_edges_func():
    src = (
        "def source_only_edges(flag, items):\n"
        "    acc = 0\n"
        "    for x in items:\n"
        "        try:\n"
        "            if flag and x == 1:\n"
        "                break\n"
        "            acc += x\n"
        "        finally:\n"
        "            acc += 1\n"
        "    if flag:\n"
        "        try:\n"
        "            acc += 2\n"
        "        except ZeroDivisionError:\n"
        "            pass\n"
        "    return acc\n"
    )
    ns = {}
    exec(compile(src, "<source_only_edges>", "exec"), ns)
    return ns["source_only_edges"]


class _Tree:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right

    async def __aiter__(self):
        if self.left:
            async for i in self.left:
                yield i
        yield self.value
        if self.right:
            async for i in self.right:
                yield i


def _build_tree(seq):
    n = len(seq)
    if n == 0:
        return None
    mid = n // 2
    return _Tree(_build_tree(seq[:mid]), seq[mid], _build_tree(seq[mid + 1:]))


class MonitoringSourceEdgeIndexTests(unittest.TestCase):
    def setUp(self):
        self.mon = sys.monitoring
        self.used_tools = []

    def tearDown(self):
        sys.settrace(None)
        for tool_id in self.used_tools:
            try:
                self.mon.set_events(tool_id, 0)
            except ValueError:
                pass
            for ev in (
                self.mon.events.LINE,
                self.mon.events.BRANCH_LEFT,
                self.mon.events.BRANCH_RIGHT,
                self.mon.events.JUMP,
                self.mon.events.INSTRUCTION,
                self.mon.events.PY_START,
                self.mon.events.PY_RETURN,
                self.mon.events.RAISE,
                self.mon.events.EXCEPTION_HANDLED,
                self.mon.events.STOP_ITERATION,
            ):
                try:
                    self.mon.register_callback(tool_id, ev, None)
                except ValueError:
                    pass
            try:
                self.mon.free_tool_id(tool_id)
            except ValueError:
                pass

    def _alloc_tool(self, tool_id, name):
        self.mon.use_tool_id(tool_id, name)
        self.used_tools.append(tool_id)
        return tool_id

    def test_large_multi_branch_line_and_branch_parity_with_settrace(self):
        ns = {}
        exec(compile(_make_multi_branch_source(64), "<multi_branch>", "exec"), ns)
        fn = ns["multi_branch"]
        code = fn.__code__
        sample_items = [0, 31, 63, -2, 70, 5]

        # Capture settrace lines
        trace_lines = []

        def tracer(frame, event, arg):
            if frame.f_code is code and event == "line":
                trace_lines.append(frame.f_lineno)
            return tracer

        sys.settrace(tracer)
        try:
            res_trace = fn(sample_items)
        finally:
            sys.settrace(None)

        # Capture sys.monitoring LINE + BRANCH_LEFT + BRANCH_RIGHT + JUMP
        mon_lines = []
        mon_branches = []
        tool = self._alloc_tool(self.mon.DEBUGGER_ID, "iter46d_multi")

        def on_line(c, lineno):
            if c is code:
                mon_lines.append(lineno)

        def on_left(c, off, dst):
            if c is code:
                mon_branches.append(("L", off, dst))

        def on_right(c, off, dst):
            if c is code:
                mon_branches.append(("R", off, dst))

        self.mon.register_callback(tool, self.mon.events.LINE, on_line)
        self.mon.register_callback(tool, self.mon.events.BRANCH_LEFT, on_left)
        self.mon.register_callback(tool, self.mon.events.BRANCH_RIGHT, on_right)
        self.mon.set_local_events(
            tool,
            code,
            self.mon.events.LINE
            | self.mon.events.BRANCH_LEFT
            | self.mon.events.BRANCH_RIGHT,
        )
        res_mon = fn(sample_items)
        self.mon.set_local_events(tool, code, 0)

        self.assertEqual(res_trace, res_mon)
        self.assertEqual(trace_lines, mon_lines)
        self.assertGreater(len(trace_lines), 100)
        self.assertTrue(any(tag == "L" for tag, _, _ in mon_branches))
        self.assertTrue(any(tag == "R" for tag, _, _ in mon_branches))

    def test_source_only_edges_disable_and_restart(self):
        fn = _make_source_only_edges_func()
        code = fn.__code__

        # First collect complete lines via settrace as ground truth
        trace_lines = []

        def tracer(frame, event, arg):
            if frame.f_code is code and event == "line":
                trace_lines.append(frame.f_lineno)
            return tracer

        sys.settrace(tracer)
        try:
            expected_ret = fn(True, [0, 1, 2])
        finally:
            sys.settrace(None)

        tool = self._alloc_tool(self.mon.COVERAGE_ID, "iter46d_disable")
        seen_full = []
        seen_once = []

        def on_line_full(c, lineno):
            if c is code:
                seen_full.append(lineno)

        self.mon.register_callback(tool, self.mon.events.LINE, on_line_full)
        self.mon.set_local_events(tool, code, self.mon.events.LINE)
        ret_full = fn(True, [0, 1, 2])
        self.assertEqual(ret_full, expected_ret)
        self.assertEqual(seen_full, trace_lines)

        # Now return DISABLE on every LINE event; each executed line fires once
        def on_line_disable(c, lineno):
            if c is code:
                seen_once.append(lineno)
                return self.mon.DISABLE

        self.mon.register_callback(tool, self.mon.events.LINE, on_line_disable)
        self.mon.restart_events()
        self.assertEqual(fn(True, [0, 1, 2]), expected_ret)
        first_run = list(seen_once)
        self.assertEqual(set(first_run), set(trace_lines))

        # Second identical call should fire zero new LINE events
        self.assertEqual(fn(True, [0, 1, 2]), expected_ret)
        self.assertEqual(seen_once, first_run)

        # restart_events() re-arms all disabled lines including source edges
        self.mon.restart_events()
        seen_once.clear()
        self.assertEqual(fn(True, [0, 1, 2]), expected_ret)
        self.assertEqual(set(seen_once), set(trace_lines))
        self.mon.set_local_events(tool, code, 0)

    def test_line_callback_reconfigures_monitoring_mid_edge(self):
        fn = _make_source_only_edges_func()
        code = fn.__code__
        tool1 = self._alloc_tool(self.mon.DEBUGGER_ID, "iter46d_reconf1")
        tool2 = self._alloc_tool(self.mon.COVERAGE_ID, "iter46d_reconf2")

        events_t1 = []
        events_t2 = []
        toggled = False

        def cb1(c, lineno):
            nonlocal toggled
            if c is code:
                events_t1.append(lineno)
                if not toggled and lineno >= 4:
                    toggled = True
                    self.mon.set_local_events(tool2, code, self.mon.events.LINE)

        def cb2(c, lineno):
            if c is code:
                events_t2.append(lineno)

        self.mon.register_callback(tool1, self.mon.events.LINE, cb1)
        self.mon.register_callback(tool2, self.mon.events.LINE, cb2)
        self.mon.set_local_events(tool1, code, self.mon.events.LINE)

        res = fn(True, [0, 1, 2])
        self.mon.set_local_events(tool1, code, 0)
        self.mon.set_local_events(tool2, code, 0)

        self.assertEqual(res, 4)
        self.assertTrue(toggled)
        self.assertGreater(len(events_t1), 3)
        self.assertGreater(len(events_t2), 0)

    def test_settrace_f_lineno_jump_over_source_only_line(self):
        fn = _make_source_only_edges_func()
        code = fn.__code__
        visited = []
        jumped = False

        def tracer(frame, event, arg):
            nonlocal jumped
            if frame.f_code is code and event == "line":
                visited.append(frame.f_lineno)
                if not jumped and frame.f_lineno == 5:
                    jumped = True
                    frame.f_lineno = 7
            return tracer

        sys.settrace(tracer)
        try:
            res = fn(False, [10])
        finally:
            sys.settrace(None)

        self.assertTrue(jumped)
        self.assertEqual(visited, [2, 3, 4, 5, 9, 3, 10, 15])
        self.assertEqual(res, 11)

    def test_dynamic_code_monitoring_allocation_and_teardown(self):
        # Exercises allocating and freeing _PyCoMonitoringData with the combined
        # source_forced + CSR index buffer under PYTHONMALLOC=debug.
        tool = self._alloc_tool(self.mon.COVERAGE_ID, "iter46d_alloc")
        counts = [0]

        def on_line(c, lineno):
            counts[0] += 1

        self.mon.register_callback(tool, self.mon.events.LINE, on_line)
        self.mon.set_events(tool, self.mon.events.LINE)
        try:
            for n in (0, 1, 4, 16, 48):
                ns = {}
                exec(compile(_make_multi_branch_source(n), f"<dyn_{n}>", "exec"), ns)
                fn = ns["multi_branch"]
                self.assertIsInstance(fn([0, max(0, n - 1), -1]), int)
                del fn, ns
        finally:
            self.mon.set_events(tool, 0)

        gc.collect()
        self.assertGreater(counts[0], 0)


class AsyncGeneratorFastPathTests(unittest.TestCase):
    def test_recursive_tree_async_generators(self):
        async def collect(n):
            t = _build_tree(range(n))
            if t is None:
                return []
            return [x async for x in t]

        for n in (0, 1, 2, 7, 63, 255):
            self.assertEqual(asyncio.run(collect(n)), list(range(n)))

    def test_unwrap_value_kinds_and_gc_objects(self):
        finalized = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag
                self.self_ref = self

            def __del__(self):
                finalized.append(self.tag)

        async def agen():
            yield 0
            yield 42
            yield -123456789012345678901234567890
            yield 3.14159
            yield None
            yield "hello"
            yield [1, 2, 3]
            t = Tracked("t1")
            t.self_ref = None
            yield t

        async def run():
            out = []
            async for v in agen():
                out.append(v)
            return out

        res = asyncio.run(run())
        self.assertEqual(res[:7], [0, 42, -123456789012345678901234567890, 3.14159, None, "hello", [1, 2, 3]])
        self.assertEqual(res[7].tag, "t1")
        del res
        gc.collect()
        self.assertEqual(finalized, ["t1"])

    def test_asend_reuse_concurrent_and_exceptions(self):
        async def echo():
            x = yield "first"
            y = yield f"got:{x}"
            if y == "boom":
                raise KeyError("boom")
            if y == "stop":
                raise StopAsyncIteration("inner")

        async def run():
            ag = echo()
            an = ag.__anext__()
            self.assertEqual(await an, "first")
            with self.assertRaisesRegex(RuntimeError, "cannot reuse"):
                await an

            self.assertEqual(await ag.asend(123), "got:123")
            with self.assertRaises(KeyError):
                await ag.asend("boom")

            # After exception, subsequent __anext__ raises StopAsyncIteration
            with self.assertRaises(StopAsyncIteration):
                await ag.__anext__()

            # PEP 479: StopAsyncIteration raised inside async gen becomes RuntimeError
            ag2 = echo()
            self.assertEqual(await ag2.__anext__(), "first")
            self.assertEqual(await ag2.asend("ok"), "got:ok")
            with self.assertRaises(RuntimeError):
                await ag2.asend("stop")

        asyncio.run(run())

    def test_concurrent_anext_already_running(self):
        async def slow_ag():
            await asyncio.sleep(0)
            yield 1

        async def run():
            ag = slow_ag()
            a1 = ag.__anext__()
            a2 = ag.__anext__()
            # Advance a1 once so ag_running_async == 1
            a1.send(None)
            with self.assertRaisesRegex(RuntimeError, "already running"):
                a2.send(None)
            # Finish a1 cleanly
            with self.assertRaises(StopIteration) as cm:
                a1.send(None)
            self.assertEqual(cm.exception.value, 1)
            await ag.aclose()

        asyncio.run(run())

    def test_asyncgen_hooks_firstiter_and_error(self):
        seen_first = []
        seen_fin = []
        old_hooks = sys.get_asyncgen_hooks()

        def firstiter(ag):
            seen_first.append(ag)

        def finalizer(ag):
            seen_fin.append(ag)

        async def simple():
            yield 10
            yield 20

        async def run():
            sys.set_asyncgen_hooks(firstiter=firstiter, finalizer=finalizer)
            vals = [v async for v in simple()]
            self.assertEqual(vals, [10, 20])
            self.assertEqual(len(seen_first), 1)

            def bad_firstiter(ag):
                raise ValueError("hook failed")

            sys.set_asyncgen_hooks(firstiter=bad_firstiter, finalizer=None)
            with self.assertRaisesRegex(ValueError, "hook failed"):
                async for _ in simple():
                    pass

        try:
            asyncio.run(run())
        finally:
            sys.set_asyncgen_hooks(*old_hooks)

    def test_async_generators_under_settrace_and_monitoring(self):
        async def run():
            t = _build_tree(range(31))
            return [x async for x in t]

        trace_events = 0

        def tracer(frame, event, arg):
            nonlocal trace_events
            trace_events += 1
            return tracer

        sys.settrace(tracer)
        try:
            res_trace = asyncio.run(run())
        finally:
            sys.settrace(None)

        self.assertEqual(res_trace, list(range(31)))
        self.assertGreater(trace_events, 50)

        mon = sys.monitoring
        tool = mon.DEBUGGER_ID
        mon.use_tool_id(tool, "iter46d_agen_mon")
        mon_events = {"line": 0, "br": 0, "bl": 0, "raise": 0}
        try:
            mon.register_callback(
                tool, mon.events.LINE, lambda c, ln: mon_events.__setitem__("line", mon_events["line"] + 1)
            )
            mon.register_callback(
                tool, mon.events.BRANCH_RIGHT, lambda c, o, d: mon_events.__setitem__("br", mon_events["br"] + 1)
            )
            mon.register_callback(
                tool, mon.events.BRANCH_LEFT, lambda c, o, d: mon_events.__setitem__("bl", mon_events["bl"] + 1)
            )
            mon.register_callback(
                tool, mon.events.RAISE, lambda c, o, e: mon_events.__setitem__("raise", mon_events["raise"] + 1)
            )
            mon.set_local_events(
                tool,
                _Tree.__aiter__.__code__,
                mon.events.LINE | mon.events.BRANCH_RIGHT | mon.events.BRANCH_LEFT | mon.events.RAISE,
            )
            res_mon = asyncio.run(run())
        finally:
            try:
                mon.set_local_events(tool, _Tree.__aiter__.__code__, 0)
            except ValueError:
                pass
            for ev in (mon.events.LINE, mon.events.BRANCH_RIGHT, mon.events.BRANCH_LEFT, mon.events.RAISE):
                mon.register_callback(tool, ev, None)
            mon.free_tool_id(tool)

        self.assertEqual(res_mon, list(range(31)))
        self.assertGreater(mon_events["line"], 0)
        self.assertGreater(mon_events["br"], 0)
        self.assertGreater(mon_events["bl"], 0)
        self.assertGreater(mon_events["raise"], 0)


if __name__ == "__main__":
    unittest.main()
