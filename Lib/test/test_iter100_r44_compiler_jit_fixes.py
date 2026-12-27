"""Regression tests for PyJIT Iter 100 / Round-44 compiler, assembler, JIT,
thread-state, and flowgraph fixes (R44-O03, O04, O05, O06, O07, O09, O11).
"""

import array
import gc
import os
import sys
import threading
import tracemalloc
import unittest
import warnings


class TestR44O06MatchCaseBindEdge(unittest.TestCase):
    """R44-O06: _PyRegTr_Stack() + bind_edge() must not clobber branch operands."""

    def test_match_sequence_as_and_none(self):
        def f(v):
            match v:
                case [1 as a, None]:
                    return ("hit", a)
            return "miss"

        def g(v):
            match v:
                case [None as a, None]:
                    return ("hit", a)
            return "miss"

        def h(v):
            match v:
                case [str() as a, None]:
                    return ("hit", a)
            return "miss"

        self.assertEqual(f([1, None]), ("hit", 1))
        self.assertEqual(f([1, 2]), "miss")
        self.assertEqual(g([None, 5]), "miss")
        self.assertEqual(g([None, None]), ("hit", None))
        for i in range(100):
            s = "x" * 50 + str(i)
            self.assertEqual(h([s, None]), ("hit", s))
            self.assertEqual(h([s, object()]), "miss")

    def test_match_sequence_ownership_and_finalizers(self):
        finalized = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                finalized.append(self.tag)

        def m(v):
            match v:
                case [Tracked() as a, None]:
                    return a.tag
                case [Tracked() as a, int() as b]:
                    return (a.tag, b)
            return None

        for i in range(20):
            self.assertEqual(m([Tracked(i), None]), i)
            self.assertEqual(m([Tracked(100 + i), 7]), (100 + i, 7))
            self.assertIsNone(m([Tracked(200 + i), "no"]))
        gc.collect()
        self.assertEqual(len(finalized), 60)


class TestR44O07LazyUnpackHandler(unittest.TestCase):
    """R44-O07: Wide lazy UNPACK_SEQUENCE covered by comprehension handler."""

    def test_wide_unpack_with_comprehension_target(self):
        n = 300
        names = ", ".join(f"v{i}" for i in range(n - 1))
        ns = {}
        exec(
            f"def f(d, z, it):\n"
            f"    d[[i for i in z][0]], {names} = it\n"
            f"    return d, v0, v{n - 2}\n",
            ns,
        )
        res = ns["f"]({}, [7], list(range(n)))
        self.assertEqual(res, ({7: 0}, 1, n - 1))

    def test_wide_unpack_comprehension_raises_no_leak(self):
        n = 300
        names = ", ".join(f"v{i}" for i in range(n - 1))
        ns = {}
        exec(
            f"def f(d, z, it):\n"
            f"    d[[i for i in z][0]], {names} = it\n"
            f"    return d\n",
            ns,
        )
        dead = []

        class Item:
            def __init__(self, k):
                self.k = k

            def __del__(self):
                dead.append(self.k)

        items = [Item(i) for i in range(n)]
        with self.assertRaises(TypeError):
            ns["f"]({}, 12345, items)
        del items
        gc.collect()
        self.assertEqual(len(dead), n)

    def test_wide_unpack_nested_try_and_later_comp(self):
        n = 280
        first = ", ".join(f"a{i}" for i in range(10))
        rest = ", ".join(f"b{i}" for i in range(n - 11))
        ns = {}
        exec(
            f"def f(d, z, it):\n"
            f"    try:\n"
            f"        {first}, d[[x * 2 for x in z][0]], {rest} = it\n"
            f"    except TypeError:\n"
            f"        return 'caught'\n"
            f"    return a0, d, b{n - 12}\n",
            ns,
        )
        self.assertEqual(ns["f"]({}, [3], list(range(n))), (0, {6: 10}, n - 1))
        self.assertEqual(ns["f"]({}, None, list(range(n))), "caught")


class TestR44O04JumpFarHead(unittest.TestCase):
    """R44-O04: Wide Jump.Trailing / Jump.Direct signed 32-bit distances."""

    def test_relaxed_forward_and_backward_far_jumps(self):
        # > 4096 IR words forces conditional branch relaxation (Jump.Trailing)
        # and far backward loop jumps (Jump.Poll / Jump.Warm).
        chunk = "x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y\n"
        src = (
            "def g(flag, y, reps):\n"
            "    x = 0\n"
            "    while reps > 0:\n"
            "        reps -= 1\n"
            "        if flag:\n"
            + ("            " + chunk) * 400
            + "        x += 1\n"
            "    return x\n"
        )
        ns = {}
        exec(src, ns)
        g = ns["g"]
        self.assertEqual(g(False, 1, 5), 5)
        self.assertEqual(g(True, 2, 2), 2 * (400 * 10 * 2 + 1))


class TestR44O09CallKwWideConsts(unittest.TestCase):
    """R44-O09: CALL_KW with co_consts index >= 4095."""

    def test_module_wide_call_kw(self):
        lines = ["def f(**k): return k"]
        lines += [f"x = {i}.5" for i in range(5000)]
        lines += ["r = f(a=x)"]
        ns = {}
        exec("\n".join(lines), ns)
        self.assertEqual(ns["r"], {"a": 4999.5})

    def test_function_multiple_wide_call_kw_and_methods(self):
        lines = [
            "class C:",
            "    def __init__(self, base): self.base = base",
            "    def m(self, p, *, a=0, b=0): return (self.base, p, a, b)",
            "def fn(p, **kw): return (p, kw)",
            "def driver(n):",
            "    c = C(10)",
            "    acc = 0.0",
        ]
        lines += [f"    v = {i}.25" for i in range(4200)]
        lines += [
            "    out = []",
            "    for i in range(n):",
            "        r1 = fn(i, alpha=v)",
            "        r2 = c.m(i, a=v, b=i)",
            "        out.append((r1, r2))",
            "    return out[-1]",
        ]
        ns = {}
        exec("\n".join(lines), ns)
        last = ns["driver"](200)
        self.assertEqual(last, ((199, {"alpha": 4199.25}), (10, 199, 4199.25, 199)))


class TestR44O05TryElideObserverFence(unittest.TestCase):
    """R44-O05: _PyMethodJit_EmitTryElideBlock must fence finalizers/observers."""

    def test_elided_index_error_del_arms_line_monitoring(self):
        M = sys.monitoring
        tool = 3
        box = []
        lines = []

        class Arm:
            def __del__(self):
                M.set_events(tool, M.events.LINE)

        def mk():
            return box.pop()

        def f(lst, i):               # +0
            try:                     # +1
                x = (mk(), lst[i])   # +2
            except IndexError:       # +3
                pass                 # +4
            a = 1                    # +5
            b = 2                    # +6
            return a + b             # +7

        def on_line(code, line):
            if code is f.__code__:
                lines.append(line - code.co_firstlineno)

        M.use_tool_id(tool, "test_r44_o05_elide_fence")
        try:
            M.register_callback(tool, M.events.LINE, on_line)
            data = [1, 2, 3]
            for _ in range(5000):
                box.append(None)
                f(data, 1)
            box.append(Arm())
            self.assertEqual(f(data, 99), 3)
        finally:
            M.set_events(tool, 0)
            M.free_tool_id(tool)

        self.assertEqual(lines, [3, 4, 5, 6, 7])

    def test_elided_index_error_del_rebinds_exception_global(self):
        ns = {"box": []}
        exec(
            "class Rebind:\n"
            "    def __del__(self):\n"
            "        globals()['IndexError'] = ValueError\n"
            "def mk():\n"
            "    return box.pop()\n"
            "def f(lst, i):\n"
            "    try:\n"
            "        x = (mk(), lst[i])\n"
            "    except IndexError:\n"
            "        return 'caught'\n"
            "    return x\n",
            ns,
        )
        data = [1, 2, 3]
        for _ in range(5000):
            ns["box"].append(None)
            ns["f"](data, 1)
        ns["box"].append(ns["Rebind"]())
        with self.assertRaises(IndexError):
            ns["f"](data, 99)


class TestR44O11TraceExpandSpansOOB(unittest.TestCase):
    """R44-O11: trace_log_array_slot_uses_float cross-callee OOB read."""

    def test_cross_callee_array_store_in_trace(self):
        def f(a):
            a[0] = 0

        chunk = "x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y\n"
        src = (
            "def g(flag, y):\n"
            "    x = 0\n"
            "    if flag:\n"
            + ("        " + chunk) * 2000
            + "    return x\n"
        )
        ns = {}
        exec(src, ns)
        g = ns["g"]

        def main(a):
            s = 0
            for i in range(5000):
                f(a)
                s += g(False, i)
            return s

        arr = array.array("d", [1.0])
        self.assertEqual(main(arr), 0)
        self.assertEqual(arr[0], 0.0)

    def test_array_float_use_across_residual_call(self):
        def noop(x):
            return x

        def work(a):
            tot = 0.0
            for i in range(3000):
                v = a[0]
                noop(i)
                tot += v
            return tot

        arr = array.array("d", [1.5])
        self.assertEqual(work(arr), 4500.0)


@unittest.skipUnless(hasattr(os, "fork"), "requires os.fork")
class TestR44O03TstateDeleteListForkLeak(unittest.TestCase):
    """R44-O03: tstate_delete_common(is_unlinked=1) must free heap buffers."""

    def test_fork_does_not_leak_pending_call_disables(self):
        mon = sys.monitoring
        tool = 3
        events = mon.events
        was_tracing = tracemalloc.is_tracing()
        mon.use_tool_id(tool, "test_r44_o03_fork_leak")
        ready = threading.Event()
        release = threading.Event()
        t = None
        try:
            mon.register_callback(tool, events.CALL, lambda *a: mon.DISABLE)
            n = 90
            ns = {}

            def stop(x):
                ready.set()
                release.wait()
                return 0

            ns[f"f{n}"] = stop
            for i in range(n):
                exec(f"def f{i}(x): return max(map(f{i + 1}, (0,)))", ns)

            def work():
                mon.restart_events()
                mon.set_events(tool, events.CALL)
                ns["f0"](0)

            # Warm up Event.set()/wait() before starting tracemalloc so
            # PYTHON_JIT=always compilation of threading helpers isn't
            # attributed to the <string> call stack inside stop().
            warm = threading.Event()
            warm.set()
            warm.wait()
            if not was_tracing:
                tracemalloc.start(10)
            t = threading.Thread(target=work)
            t.start()
            self.assertTrue(ready.wait(timeout=10.0))

            r_fd, w_fd = os.pipe()
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", DeprecationWarning)
                pid = os.fork()
            if pid == 0:
                try:
                    os.close(r_fd)
                    snap = tracemalloc.take_snapshot()
                    leaks = [
                        tr.size
                        for tr in snap.traces
                        if tr.size >= 2048
                        and any(fr.filename == "<string>" for fr in tr.traceback)
                    ]
                    os.write(w_fd, repr(leaks).encode())
                    os.close(w_fd)
                finally:
                    os._exit(0)

            os.close(w_fd)
            data = os.read(r_fd, 4096).decode()
            os.close(r_fd)
            _, status = os.waitpid(pid, 0)
            self.assertEqual(status, 0)
            self.assertEqual(data, "[]")
        finally:
            release.set()
            if t is not None:
                t.join(timeout=10.0)
            mon.set_events(tool, 0)
            mon.free_tool_id(tool)
            if not was_tracing:
                tracemalloc.stop()


class TestFlowgraphUnitSlabAlignment(unittest.TestCase):
    """Bonus UBSan: flowgraph decode_code unit_slab 8-byte alignment."""

    def test_odd_large_bytecode_unit_count(self):
        # Compile several functions with > LOWER_UNITS_STACK bytecode units
        # covering both even and odd Py_SIZE(co) values.
        for count in (150, 151, 152, 153, 257):
            body = "\n".join(f"    x += {i}" for i in range(count))
            ns = {}
            exec(f"def f(x):\n{body}\n    return x\n", ns)
            self.assertEqual(ns["f"](0), count * (count - 1) // 2)


if __name__ == "__main__":
    unittest.main()
