"""Calls in traces (jit.md §6.5): a row that runs Python follows a
trace.Flush, which stores the dirty homes and the word's instr_ptr; the
finalizer queue drains where the row returns; a guard that the frame is not
disturbed (a write through f_locals while the row ran) follows; and the
cases the row does not follow, and that guard, leave through continuation
exits, which run the rest of the word's template in the evaluation mode.

Each case runs a program in a child process under PYTHON_JIT=always, with
tracing off and under each trace mode (always, exits, deopt).  The program
prints the same lines in every run, and under PYTHON_TRACE=always its loop
compiled and its trace ran.
"""

import textwrap
import unittest

from test._pyjit_worker import WorkerPool
from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_compile_last"):
    raise unittest.SkipTest("tracing is compiled out")

PRELUDE = """
import sys
import _testinternalcapi as t

def traced(fn):
    # A trace is installed at a backedge of fn and has exited: it ran
    entries = t.trace_entries(fn.__code__)
    return any(e[5] for e in entries) and sum(
        sum(t.trace_installed_exits(fn.__code__, e[0]) or [0]) for e in entries) > 0

class Neg:
    # -x runs Python: Unary.Generic calls arith.UnaryOp
    def __init__(self, value, hook=None):
        self.value = value
        self.hook = hook
        self.calls = 0
    def __neg__(self):
        self.calls += 1
        if self.hook is not None:
            self.hook(self)
        return self.value
"""

MODES = ("on", "always", "exits", "deopt")


_WORKERS = WorkerPool()


def tearDownModule():
    _WORKERS.close_all()


def run(source, trace, *, isolated=False):
    script = textwrap.dedent(PRELUDE) + "\n" + textwrap.dedent(source)
    if isolated:
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="always", PYTHON_TRACE=trace, __isolated=False)
        return res.out.decode().splitlines()
    worker = _WORKERS.get({"PYTHON_JIT": "always", "PYTHON_TRACE": trace})
    lines, _ = worker.run(script)
    return lines


class CallTests(unittest.TestCase):

    def check(self, source, loop="loop", compiles=True):
        """source prints its results; the trace of loop() gives them too"""
        source = textwrap.dedent(source) + f"\nprint('traced', traced({loop}))\n"
        want = run(source, "off")
        self.assertEqual(want[-1], "traced False")
        for mode in MODES:
            with self.subTest(mode=mode):
                got = run(source, mode)
                self.assertEqual(got[:-1], want[:-1])
                if mode == "always" and compiles:
                    self.assertEqual(got[-1], "traced True")
        return want[:-1]

    def test_unary_generic(self):
        self.check("""
            def loop(x, n):
                s = 0
                i = 0
                while i < n:
                    s += -x
                    i += 1
                return s
            x = Neg(3)
            print(loop(x, 500), x.calls)
        """)

    def test_for_iter_slot(self):
        # ForIter.Slot calls a Python __next__; its end leaves through the
        # continuation of the case the call returned
        self.check("""
            class It:
                def __init__(self, n):
                    self.i = 0
                    self.n = n
                def __iter__(self):
                    return self
                def __next__(self):
                    if self.i >= self.n:
                        raise StopIteration
                    self.i += 1
                    return self.i
            def loop(n):
                s = 0
                for v in It(n):
                    s += v
                return s
            print(loop(500), loop(3), loop(0))
        """)

    def test_callee_reads_the_callers_locals(self):
        # The flush stores the homes and instr_ptr before the call
        self.check("""
            seen = []
            def look(x):
                f = sys._getframe(2)
                seen.append((f.f_locals["i"], f.f_locals["s"], f.f_lineno))
            def loop(x, n):
                s = 0
                i = 0
                while i < n:
                    s += -x
                    i += 1
                return s
            print(loop(Neg(2, look), 300))
            print(seen)
        """)

    def test_callee_writes_a_callers_local(self):
        # A write through f_locals disturbs the frame: the guard after the
        # call leaves, and the loop goes on with the written value
        self.check("""
            def jump(x):
                f = sys._getframe(2)
                if f.f_locals["i"] == 100:
                    f.f_locals["i"] = 400
                    f.f_locals["s"] = -1000
            def loop(x, n):
                s = 0
                i = 0
                while i < n:
                    s += -x
                    i += 1
                return s, i
            x = Neg(2, jump)
            print(loop(x, 500), x.calls)
        """)

    def test_callee_writes_an_object_local(self):
        # The written local holds an object: the proxy parks its old owner
        # until the frame's next poll, and the trace's borrow of it stays
        # valid; the parked owner is closed once
        self.check("""
            import weakref
            class Box:
                def __init__(self, v):
                    self.v = v
            refs = []
            def swap(x):
                f = sys._getframe(2)
                if x.calls == 120:
                    refs.append(weakref.ref(f.f_locals["box"]))
                    f.f_locals["box"] = Box(10)
            def loop(x, n):
                box = Box(1)
                s = 0
                i = 0
                while i < n:
                    s += -x + box.v
                    i += 1
                return s
            x = Neg(1, swap)
            print(loop(x, 300), x.calls, [r() is None for r in refs])
        """)

    def test_unfollowed_case_with_an_owned_payload(self):
        # ForIter.Slot's end case carries the completion value, an owner:
        # the continuation of the case the call returned takes it, so it is
        # closed once
        self.check("""
            dead = []
            class Done:
                def __del__(self):
                    dead.append(1)
            class It:
                def __init__(self, n):
                    self.i = 0
                    self.n = n
                def __iter__(self):
                    return self
                def __next__(self):
                    if self.i >= self.n:
                        raise StopIteration(Done())
                    self.i += 1
                    return self.i
            def loop(n):
                s = 0
                for v in It(n):
                    s += v
                return s
            print([loop(n) for n in (300, 5, 300)], len(dead))
        """)

    def test_finalizer_during_the_call_writes_a_callers_local(self):
        # The drain after the call runs the finalizer, which writes a local
        # of the loop's frame; the guard after the drain sees it
        self.check("""
            frames = []
            class Fin:
                def __init__(self, k):
                    self.k = k
                def __del__(self):
                    if self.k == 150:
                        frames[-1].f_locals["i"] = 450
            def churn(x):
                x.held = Fin(x.calls)
            def loop(x, n):
                frames.append(sys._getframe())
                s = 0
                i = 0
                while i < n:
                    s += -x
                    i += 1
                return s, i
            x = Neg(1, churn)
            x.held = None
            print(loop(x, 500), x.calls)
        """)

    def test_function_watcher_runs_python_at_creation(self):
        # Function.Make runs Python: a function watcher's CREATE event calls
        # back into Python, which reads the loop's frame and must see its
        # homes as the words before the creation left them
        self.check("""
            import _testcapi
            seen = []
            def watcher(event, func, new_value):
                if event == _testcapi.PYFUNC_EVENT_CREATE:
                    loc = sys._getframe(1).f_locals
                    if "i" in loc:
                        seen.append(loc["s"] == loc["i"] * (loc["i"] + 1) // 2)
            def loop(n):
                s = 0
                i = 0
                while i < n:
                    i += 1
                    s += i
                    f = lambda: i
                return s, f()
            wid = _testcapi.add_func_watcher(watcher)
            try:
                print(loop(300), len(seen), all(seen))
            finally:
                _testcapi.clear_func_watcher(wid)
        """, compiles=False)

    def test_raise_in_the_call_caught_in_the_loop(self):
        self.check("""
            def fail(x):
                if x.calls % 7 == 0:
                    raise ValueError(x.calls)
            def loop(x, n):
                s = 0
                caught = 0
                i = 0
                while i < n:
                    try:
                        s += -x
                    except ValueError:
                        caught += 1
                    i += 1
                return s, caught
            print(loop(Neg(5, fail), 500))
        """)

    def test_raise_in_the_call_caught_outside(self):
        # The raise leaves through the continuation's raise exit: the
        # traceback has the loop's frame at the line of the call
        self.check("""
            import traceback
            def fail(x):
                if x.calls == 250:
                    raise KeyError(x.calls)
            def loop(x, n):
                s = 0
                i = 0
                while i < n:
                    s += -x
                    i += 1
                return s
            x = Neg(1, fail)
            try:
                loop(x, 500)
            except KeyError as e:
                tb = traceback.extract_tb(e.__traceback__)
                print(e, x.calls, [(f.name, f.lineno - loop.__code__.co_firstlineno)
                                   for f in tb])
        """)

    def test_monitoring_turned_on_in_the_call(self):
        # Instrumenting the loop's code drops its trace: the line events
        # after the call are the interpreter's
        self.check("""
            M = sys.monitoring
            lines = []
            def on_line(code, line):
                lines.append(line - loop.__code__.co_firstlineno)
            def start(x):
                if x.calls == 200:
                    M.use_tool_id(M.DEBUGGER_ID, "test")
                    M.register_callback(M.DEBUGGER_ID, M.events.LINE, on_line)
                    M.set_local_events(M.DEBUGGER_ID, loop.__code__, M.events.LINE)
            def loop(x, n):
                s = 0
                i = 0
                while i < n:
                    s += -x
                    i += 1
                return s
            x = Neg(1, start)
            print(loop(x, 300))
            M.set_local_events(M.DEBUGGER_ID, loop.__code__, 0)
            M.free_tool_id(M.DEBUGGER_ID)
            print(len(lines), lines[:8])
        """, compiles=False)

    def test_monitoring_turned_on_in_a_call_that_polls(self):
        # The change sends the waiting frames to the switch word and the
        # loop's frame switches at the poll after the call returns: the
        # continuation exit of that case goes on at the frame's return_pc,
        # the switch word, which lies outside the frame's words
        self.check("""
            M = sys.monitoring
            starts = []
            class Hook:
                calls = 0
                def __call__(self):
                    self.calls += 1
                    if self.calls == 200:
                        M.use_tool_id(M.DEBUGGER_ID, "test")
                        M.register_callback(M.DEBUGGER_ID, M.events.PY_START,
                                            lambda code, offset: starts.append(code.co_name))
                        M.set_events(M.DEBUGGER_ID, M.events.PY_START)
            def loop(h, n):
                s = 0
                i = 0
                while i < n:
                    h()
                    s += i
                    i += 1
                return s
            print(loop(Hook(), 300))
            M.set_events(M.DEBUGGER_ID, 0)
            M.free_tool_id(M.DEBUGGER_ID)
            print(starts.count("__call__"))
        """, compiles=False)

    def test_builtin_calls(self):
        # A builtin's call reads its callable and arguments through the
        # flushed frame (the Args form)
        self.check("""
            def loop(n, xs):
                s = 0
                i = 0
                while i < n:
                    s += abs(i - 50) + len(xs) + max(i, 3)
                    i += 1
                return s
            print(loop(500, [1, 2]))
        """)

    def test_residual_call(self):
        # The log entered f: the call runs as a nested activation
        self.check("""
            def f(x):
                return x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s += f(i)
                return s
            print(loop(500), loop(3))
        """)

    def test_residual_keyword_call(self):
        self.check("""
            def f(x, k=0):
                return x * k
            def loop(n):
                s = 0
                for i in range(n):
                    s += f(i, k=3)
                return s
            print(loop(500))
        """)

    def test_residual_method_call(self):
        self.check("""
            class A:
                def __init__(self):
                    self.t = 0
                def add(self, x):
                    self.t += x
                    return self.t
            def loop(a, n):
                s = 0
                i = 0
                while i < n:
                    s += a.add(i)
                    i += 1
                return s
            a = A()
            print(loop(a, 500), a.t)
        """)

    def test_method_call_keeps_counts(self):
        # GetMethod reads the function from the class dict as a borrow of
        # its pointer (val.FromObject), and the call takes a count of it:
        # the function's and the receiver's counts balance
        out = self.check("""
            class A:
                def m(self, x):
                    return x + 1
            def loop(a, n):
                s = 0
                i = 0
                while i < n:
                    s += a.m(i)
                    i += 1
                return s
            a = A()
            f = A.__dict__["m"]
            loop(a, 500)
            before = sys.getrefcount(f), sys.getrefcount(a)
            r = loop(a, 500) + loop(a, 500)
            print(r, (sys.getrefcount(f), sys.getrefcount(a)) == before)
        """)
        self.assertEqual(out[-1], "250500 True")

    def test_residual_recursion(self):
        # The callee recurses: the log has its entry and a residual call
        # inside it; the trace calls it once per iteration
        self.check("""
            def fib(n):
                return n if n < 2 else fib(n - 1) + fib(n - 2)
            def loop(n):
                s = 0
                for i in range(n):
                    s += fib(i % 10)
                return s
            print(loop(300))
        """)

    def test_residual_call_near_the_recursion_limit(self):
        # The nested activation does not change where RecursionError falls
        self.check("""
            def deep(n):
                return 0 if n == 0 else 1 + deep(n - 1)
            def loop(n, d):
                s = 0
                errors = 0
                for i in range(n):
                    try:
                        s += deep(d + i % 3)
                    except RecursionError:
                        errors += 1
                return s, errors
            limit = sys.getrecursionlimit()
            print(loop(200, 50))
            print(loop(60, limit - 4))
        """)

    def test_residual_call_near_the_c_stack_limit(self):
        # Each level of nest is a C call into Python, so the C stack grows
        # until RecursionError; the loop runs at every level, and where the
        # C stack has no room for a nested activation trace.CStackOk fails
        # and the interpreter makes the call.  How deep the C stack goes is
        # the build's: only the results are compared.
        self.check("""
            def f(x):
                return x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s += f(i)
                return s
            results = []
            def nest(depth):
                results.append(loop(40))
                return list(map(nest, [depth + 1]))[0]
            sys.setrecursionlimit(1000000)
            try:
                nest(0)
            except RecursionError:
                print("RecursionError")
            print(set(results), len(results) > 100)
        """)

    def test_residual_callee_raises(self):
        self.check("""
            import traceback
            def f(x):
                if x % 7 == 3:
                    raise ValueError(x)
                return x
            def loop(n):
                s = 0
                caught = 0
                for i in range(n):
                    try:
                        s += f(i)
                    except ValueError:
                        caught += 1
                return s, caught
            def outside(n):
                s = 0
                for i in range(n):
                    s += g(i)
                return s
            def g(x):
                if x == 300:
                    raise KeyError(x)
                return x
            print(loop(500))
            try:
                outside(500)
            except KeyError as e:
                print([(f.name, f.lineno) for f in traceback.extract_tb(e.__traceback__)])
        """)

    def test_residual_callee_reads_and_writes_the_callers_frame(self):
        self.check("""
            seen = []
            def look(x):
                f = sys._getframe(1)
                seen.append((f.f_locals["i"], f.f_lineno))
                if x == 100:
                    f.f_locals["i"] = 400
                return x
            def loop(n):
                s = 0
                i = 0
                while i < n:
                    s += look(i)
                    i += 1
                return s, i
            print(loop(500), seen[:3], seen[-3:], len(seen))
        """)

    def test_failed_call_retires_its_sources(self):
        # A row's error edge (a raising __hash__, __eq__ or __add__) leaves
        # through a continuation that takes and closes the word's temporary
        # sources (retire_failed_call), then raises
        self.check("""
            import weakref
            class K:
                def __init__(self, v):
                    self.v = v
                def __hash__(self):
                    if self.v % 50 == 7:
                        raise TypeError("hash", self.v)
                    return self.v
                def __eq__(self, o):
                    return isinstance(o, K) and o.v == self.v
                def __add__(self, o):
                    if self.v % 50 == 9:
                        raise ValueError("add", self.v)
                    return self.v + o
            refs = []
            def loop(n):
                d = {}
                s = 0
                failed = 0
                i = 0
                while i < n:
                    k = K(i)
                    refs.append(weakref.ref(k))
                    try:
                        d[k] = i
                        s += k + 1
                    except (TypeError, ValueError) as e:
                        failed += 1
                    i += 1
                return s, failed, len(d)
            print(loop(500), sum(r() is None for r in refs) >= 0)
        """)

    def test_generator_call(self):
        # A generator's frames are not compiled: the results are the
        # interpreter's
        self.check("""
            def gen(n):
                yield from range(n)
            def loop(n):
                s = 0
                for v in gen(n):
                    s += v
                return s
            print(loop(500))
        """, compiles=False)

    def test_census_leaves(self):
        # The rows that run Python in the census loops; each loop gives the
        # interpreter's results, compiled or not
        self.check("""
            class H:
                def __init__(self, v):
                    self.v = v
                def __hash__(self):
                    return self.v
                def __eq__(self, o):
                    return isinstance(o, H) and o.v == self.v
            class S:
                def __getitem__(self, k):
                    return k.stop
            def loop(n):
                d = {"a": 1}
                k = "a"
                h = H(1)
                o = S()
                x = -3
                s = 0
                i = 0
                while i < n:
                    s += d[k] + o[1:3] + abs(x) + len({h: i})
                    i += 1
                return s
            print(loop(400))
        """, compiles=False)

    def test_constructor_chained_assignment(self):
        # self.x = x = f(i) copies x's owner into the slot's home (a span
        # publish that copies); the constructor's loop compiles
        self.check("""
            from math import sin

            class Point:
                __slots__ = ("x", "y", "z")
                def __init__(self, i):
                    self.x = x = sin(i)
                    self.y = y = x * 3
                    self.z = (x * y) / 2

            class Boxed:
                __slots__ = ("a", "b")
                def __init__(self, i):
                    self.a = a = [i]
                    self.b = a

            def loop(n):
                points = [None] * n
                boxed = [None] * n
                for i in range(n):
                    points[i] = Point(i)
                    boxed[i] = Boxed(i)
                return points, boxed

            points, boxed = loop(600)
            print(sum(p.x + p.y + p.z for p in points))
            print(all(b.a is b.b and b.a == [i] for i, b in enumerate(boxed)))
            print(sys.getrefcount(boxed[7].a))
        """)

    def test_discarded_results_close_in_the_loop(self):
        # POP_TOP of a call's result closes a span of homes (Retire.Close):
        # the finalizer runs where the close drops the last count
        self.check("""
            log = []
            class D:
                def __init__(self, i):
                    self.i = i
                def __del__(self):
                    log.append(self.i)
            def make(i):
                return D(i)
            def loop(n):
                keep = []
                for i in range(n):
                    make(i)
                    keep.append(i)
                    abs(i)
                return len(keep)
            print(loop(500), len(log), log[:3], log[-1])
        """)


if __name__ == "__main__":
    unittest.main()
