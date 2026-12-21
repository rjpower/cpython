"""Calls inlined in traces (jit.md §6.6): an exact or bound-method call
whose callee the log entered compiles from the call arm's template, which
enters the callee's level, virtual until the trace materializes its frame
(Python/trace_vframe.c); the callee's words compile against that level's
homes, and its return compiles from Return.Empty's template.  Every
snapshot describes the stack of frames, and an exit inside the callee
restores both, materializing a virtual one.

Each case runs a program in a child process with tracing off and under each
trace mode (always, exits, deopt, and the default mode on).  The program
prints the same lines in every run; under PYTHON_TRACE=always its loop's
trace inlined the call (it has a callee's logical frame) and ran.
"""

import ast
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

def ran(fn):
    # A trace is installed at a backedge of fn and has exited: it ran
    entries = t.trace_entries(fn.__code__)
    return any(e[5] for e in entries) and sum(
        sum(t.trace_installed_exits(fn.__code__, e[0]) or [0]) for e in entries) > 0

INLINED = []

ALWAYS = t.trace_info()[0] == 2

def first(fn, *args):
    # The first call compiles fn's loop: under always, whether that trace
    # enters a callee (a logical frame past the root's).
    # No side trace records meanwhile, so that the loop's log is the
    # thread's last
    if not ALWAYS:
        return fn(*args)
    t.trace_configure(-1, 1 << 30)
    r = fn(*args)
    t.trace_configure(-1, 1)
    last = t.trace_compile_last()
    INLINED.append(last["trace"] is not None and len(last["lframes"]) > 1)
    return r
"""

MODES = ("always", "exits", "deopt", "on")


_WORKERS = WorkerPool()


def tearDownModule():
    _WORKERS.close_all()


def run(source, trace, *, isolated=False):
    script = textwrap.dedent(PRELUDE) + "\n" + textwrap.dedent(source)
    jit_mode = "always" if trace != "on" else "on"
    if isolated:
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT=jit_mode,
            PYTHON_TRACE=trace, __isolated=False)
        return res.out.decode().splitlines()
    worker = _WORKERS.get({"PYTHON_JIT": jit_mode, "PYTHON_TRACE": trace})
    lines, _ = worker.run(script)
    return lines


class InlineTests(unittest.TestCase):

    def check(self, source, loop="loop", inlined=True, traced=True):
        """source prints its results; under always the trace of loop()
        inlines its call (or does not, if inlined is False) and runs (if
        traced)"""
        source = (textwrap.dedent(source)
                  + f"\nprint('traced', ran({loop}), any(INLINED))\n")
        want = run(source, "off")
        self.assertEqual(want[-1], "traced False False")
        for mode in MODES:
            with self.subTest(mode=mode):
                got = run(source, mode)
                self.assertEqual(got[:-1], want[:-1])
                if mode == "always" and traced:
                    self.assertEqual(got[-1], f"traced True {inlined}")
        return want[:-1]

    def test_exact_call(self):
        self.check("""
            def f(x):
                return x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s)
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_method_call(self):
        self.check("""
            class A:
                def __init__(self):
                    self.k = 3
                def m(self, x):
                    return x + self.k
            def loop(a, n):
                s = 0
                for i in range(n):
                    s = a.m(s)
                return s
            a = A()
            print(first(loop, a, 500), loop(a, 500))
        """)

    def test_bound_method(self):
        self.check("""
            class A:
                def m(self, x):
                    return x * 2 % 1000003
            def loop(f, n):
                s = 1
                for i in range(n):
                    s = f(s)
                return s
            f = A().m
            # The first trace records before the call site specializes:
            # it is unlinked, and the next one records the specialized call
            loop(f, 10)
            for e in t.trace_entries(loop.__code__):
                t.trace_unlink(loop.__code__, e[0], 2)
            print(first(loop, f, 500), loop(f, 500))
        """)

    def test_call_with_defaults(self):
        # Call.PyGeneral: the site's plan binds the call in push_plan, whose
        # frame the trace enters; the callee reads its slots from the frame
        self.check("""
            class Box:
                def __init__(self, v):
                    self.v = v
            def f(x, y=Box(2), *, z=3):
                return x + y.v + z
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s) & 0xffff
                return s
            before = sys.getrefcount(f.__defaults__[0])
            print(first(loop, 500), loop(500))
            print(sys.getrefcount(f.__defaults__[0]) - before)
        """)

    def test_keyword_call(self):
        # CallKw.Plan, with temporaries the binder moves into the frame
        self.check("""
            def f(x, y, *, z=3):
                return x - y + z
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(y=i % 7, x=abs(s)) & 0xffff
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_plan_callee_writes_a_local_first(self):
        # A binder fills the parameters only; the callee's first touch of
        # another local is a write, which retires the NULL the frame holds
        self.check("""
            class Node:
                def __init__(self, n):
                    self.n = n
                    self.next = self
            def find(node, update=False):
                found = node.next
                if update:
                    node.n += 1
                return found
            def loop(n):
                node = Node(0)
                s = 0
                for i in range(n):
                    s += find(node, update=True).n & 3
                return s, node.n
            print(first(loop, 500), loop(500))
        """)

    def test_star_parameter(self):
        # Call.PyGeneral binding a *rest tuple
        self.check("""
            def f(x, *rest):
                return x + len(rest)
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s, i, None) & 0xffff
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_plan_call_raises(self):
        # The callee of a plan call raises: the exit restores both frames
        self.check("""
            def f(x, d=1):
                if x == 333:
                    raise ValueError(x)
                return x + d
            def loop(n):
                s = 0
                for i in range(n):
                    try:
                        s += f(i)
                    except ValueError as e:
                        s -= e.args[0]
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_two_deep(self):
        self.check("""
            def h(a):
                return a * 2
            def g(a, b):
                return h(a) + b
            def loop(n):
                s = 0
                for i in range(n):
                    s = g(i, s) & 0xffff
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_callee_locals_and_constants(self):
        self.check("""
            def f(x, y):
                t = x * 3
                u = t - y
                return u + 7
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(i, s) & 0xfffff
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_callee_raises(self):
        self.check("""
            def f(x):
                if x == 333:
                    raise ValueError(x)
                return x
            def loop(n):
                s = 0
                for i in range(n):
                    try:
                        s += f(i)
                    except ValueError as e:
                        s -= e.args[0]
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_guard_fails_in_the_callee(self):
        # The callee's kind guard fails at i == 400: the exit rebuilds the
        # callee's frame and the caller's, and the interpreter goes on in
        # the callee
        self.check("""
            def f(x, d):
                return x + d
            def loop(n):
                s = 0
                for i in range(n):
                    d = 1 if i < 400 else 0.5
                    s = f(s, d)
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_function_changes(self):
        # The version guard: the global is rebound to another function.
        # The trace that ran inlined f; first() compiles the log again after
        # the loop, when the site's entry names f2, and that compile runs
        # the call residually (test_site_respecialised_after_the_recording)
        self.check("""
            def f(x):
                return x + 1
            def f2(x):
                return x + 2
            def loop(n):
                global f
                s = 0
                for i in range(n):
                    if i == 300:
                        f = f2
                    s = f(s)
                return s
            print(first(loop, 500))
            f = lambda x: x + 1
            print(loop(500))
        """, inlined=False)

    def test_callee_becomes_observed(self):
        # Monitoring the callee's code unlinks the trace that inlines it:
        # its events are seen from then on
        self.check("""
            def f(x):
                return x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s)
                return s
            print(first(loop, 500))
            seen = []
            mon = sys.monitoring
            mon.use_tool_id(3, "test")
            mon.register_callback(3, mon.events.PY_START,
                                  lambda code, off: seen.append(code.co_name))
            mon.set_local_events(3, f.__code__, mon.events.PY_START)
            print(loop(500), len(seen))
            mon.set_local_events(3, f.__code__, 0)
            mon.free_tool_id(3)
            print(loop(500), len(seen))
        """)

    def test_recursion_is_not_inlined(self):
        # The loop's call of fib is inlined; fib's calls of itself are
        # residual: a code is not inlined into itself
        self.check("""
            def fib(k):
                return k if k < 2 else fib(k - 1) + fib(k - 2)
            def loop(n):
                s = 0
                for i in range(n):
                    s += fib(i % 6)
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_generator_callee_is_not_inlined(self):
        self.check("""
            def gen(x):
                yield x
                yield x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    for v in gen(i):
                        s += v
                return s
            print(first(loop, 500), loop(500))
        """, inlined=False, traced=False)

    def test_getframe_in_the_callee(self):
        # The links are eager: the callee's frame and the caller's are real
        # to sys._getframe() in a callee two deep (a keyword call, which
        # the site's plan binds)
        self.check("""
            def probe(depth):
                fr = sys._getframe(depth)
                back = fr.f_back
                return (fr.f_code.co_name == "f") + (back.f_code.co_name == "loop") + len(back.f_locals)
            def f(x):
                return x + probe(depth=1)
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s)
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_callee_writes_the_callers_local(self):
        # A write through f_locals disturbs the waiting caller: the guard
        # after the call that ran Python sees it
        self.check("""
            def f(x):
                if x % 97 == 0:
                    sys._getframe(1).f_locals["k"] = 1000
                return x + 1
            def loop(n):
                s = 0
                k = 0
                for i in range(n):
                    s = f(s) + k
                    k = 0
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_unbound_local_in_the_callee(self):
        # The push leaves every slot but the arguments NULL: frame.Allocate
        # places the frame on the arena, whose slots are NULL
        self.check("""
            def f(x):
                if x != 300:
                    y = x
                return y
            def loop(n):
                s = 0
                for i in range(n):
                    try:
                        s += f(i)
                    except UnboundLocalError:
                        s -= 1
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_sampling_another_thread(self):
        # sys._current_frames() from another thread while the trace runs an
        # inlined callee shows the callee and its caller
        self.check("""
            import threading
            seen = set()
            stop = False
            def sample():
                me = threading.main_thread().ident
                while not stop:
                    fr = sys._current_frames().get(me)
                    if fr is not None and fr.f_code.co_name == "f":
                        seen.add(fr.f_back.f_code.co_name)
            def f(x):
                return x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s)
                return s
            print(first(loop, 500))
            th = threading.Thread(target=sample)
            th.start()
            for _ in range(200):
                loop(2000)
            stop = True
            th.join()
            print(seen <= {"loop"})
        """)

    def test_recursion_limit(self):
        # The enter takes a unit of the budget behind a guard before the
        # call word: at the limit the interpreter raises
        self.check("""
            def f(x):
                return x + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s = f(s)
                return s
            print(first(loop, 500))
            def deep(k):
                if k == 0:
                    return loop(50)
                return deep(k - 1)
            sys.setrecursionlimit(200)
            try:
                deep(1000)
            except RecursionError:
                print("recursion error")
            print(deep(50))
        """)

    def test_reclamation_waits_for_the_running_trace(self):
        # A residual call from the inlined callee unlinks the trace and
        # asks for reclamation while the trace's code is on the stack: the
        # trace is freed only once the loop is out of it
        got = run("""
            SEEN = []
            def probe(x):
                for _ in range(1):
                    pass
                if x == 300:
                    for e in t.trace_entries(loop.__code__):
                        t.trace_unlink(loop.__code__, e[0], 2)
                    t.trace_reclaim()
                    SEEN.append(t.trace_info()[2])
                return 1
            def f(x):
                return x + probe(x)
            def loop(n):
                s = 0
                for i in range(n):
                    s += f(i)
                return s
            print(loop(200))
            print(loop(500))
            t.trace_reclaim()
            print((SEEN, t.trace_info()[2]))
        """, "always")
        self.assertEqual(got[:2], [str(sum(range(200)) + 200), str(sum(range(500)) + 500)])
        self.assertEqual(ast.literal_eval(got[2]), ([1], 0))

    def test_refcounts_balanced(self):
        self.check("""
            class Box:
                pass
            b = Box()
            def f(x, o):
                return x + 1
            def loop(n, o):
                s = 0
                for i in range(n):
                    s = f(s, o)
                return s
            before = sys.getrefcount(b)
            print(first(loop, 500, b), loop(500, b))
            print(sys.getrefcount(b) - before)
        """)

    def test_virtual_chain_refcounts_at_every_exit(self):
        # Two- and three-deep inlined chains whose levels hold owned
        # arguments and locals: exits and deopt leave at every snapshot,
        # materializing the virtual levels, and every count comes back
        self.check("""
            class Box:
                pass
            a, b = Box(), Box()
            def h(x, o, p):
                q = o
                r = [p]
                return x + 1 if q is not None and r else x
            def g(x, o, p):
                y = h(x, p, o)
                return y + 1
            def f(x, o, p):
                z = g(x, o, p)
                return z + 1
            def two(n, o, p):
                s = 0
                for i in range(n):
                    s = g(s, o, p) & 0xffff
                return s
            def three(n, o, p):
                s = 0
                for i in range(n):
                    s = f(s, o, p) & 0xffff
                return s
            before = sys.getrefcount(a), sys.getrefcount(b)
            print(first(two, 500, a, b), two(500, a, b))
            print(first(three, 500, a, b), three(500, b, a))
            print(sys.getrefcount(a) - before[0], sys.getrefcount(b) - before[1])
        """, loop="three")

    def test_traceback_two_levels_deep(self):
        # A row raises two levels into an inlined chain: the exit
        # materializes the virtual frames, and the traceback has every
        # level at its line; caught in the caller, which is inlined too
        out = self.check("""
            import traceback
            def h(x):
                return x + 1
            def g(x):
                return h(x) * 2
            def f(x):
                try:
                    return g(x)
                except TypeError:
                    return -1
            def loop(xs):
                s = 0
                for x in xs:
                    s += f(x)
                return s
            xs = [1] * 400
            print(first(loop, xs))
            print(loop(xs[:50] + [None] + xs[:50]))
            def bare(xs):
                s = 0
                for x in xs:
                    s += g(x)
                return s
            first(bare, xs)
            try:
                bare(xs[:50] + [None])
            except TypeError as e:
                tb = traceback.extract_tb(e.__traceback__)
                print([(fr.name, fr.line) for fr in tb])
        """)
        self.assertIn("('h', 'return x + 1')", out[-1])
        self.assertIn("('g', 'return h(x) * 2')", out[-1])
        self.assertIn("('bare', 's += g(x)')", out[-1])

    def test_getframe_through_a_call_not_inlined(self):
        # A callee reached through a call that is not inlined (a builtin
        # that calls back) sees its caller's frame, which the call's escape
        # materialized
        self.check("""
            def inner(x):
                return sys._getframe(1).f_code.co_name, x
            def mid(x):
                return max(inner(x), inner(x + 1))[1]
            def loop(n):
                s = 0
                for i in range(n):
                    s = (s + mid(i)) & 0xffff
                return s
            print(first(loop, 500), loop(500))
            print(inner(1))
        """)

    def test_recursion_limit_inside_a_chain(self):
        # The limit is reached by a call inside a two-deep inlined chain:
        # the interpreter raises RecursionError, as it would without the
        # trace
        self.check("""
            def h(x):
                return x + 1
            def g(x):
                return h(x) + 1
            def loop(n):
                s = 0
                for i in range(n):
                    s = g(s) & 0xffff
                return s
            print(first(loop, 500))
            def deep(k):
                if k == 0:
                    return loop(50)
                return deep(k - 1)
            base = len(__import__("traceback").extract_stack())
            for limit in range(base + 3, base + 12):
                sys.setrecursionlimit(limit)
                try:
                    print(limit - base, deep(2))
                except RecursionError:
                    print(limit - base, "recursion error")
            sys.setrecursionlimit(1000)
        """)

    def test_init(self):
        # Call.Init: push_init allocates the instance and pushes __init__;
        # the completion checks the result and moves the instance
        self.check("""
            class P:
                def __init__(self, x):
                    self.x = x
            class S:
                __slots__ = ("x", "y")
                def __init__(self, x, y=2):
                    self.x = x
                    self.y = y
            def loop(n):
                s = 0
                for i in range(n):
                    s = (s + P(i).x + S(i).y) & 0xffff
                return s
            print(first(loop, 500), loop(500))
        """)

    def test_init_kept_across_exits(self):
        # A guard after __init__ returned, before the completion moved the
        # instance (the finalizer queue test of the return), exits to the
        # completion: every instance reaches its variable, once
        self.check("""
            class K:
                def __init__(self, v):
                    self.v = v
            def loop(n):
                out = []
                for i in range(n):
                    k = K(i)
                    out.append(k)
                return out
            first(loop, 500)
            print([k.v for k in loop(500)] == list(range(500)))
        """)

    def test_dunder_add(self):
        # Add.PyMethod: the left operand's __add__ runs in an inlined frame,
        # whose result the completion publishes; Binary.PyMethod does the
        # same for the other operators, an in-place one included
        self.check("""
            class V:
                __slots__ = ("x", "y")
                def __init__(self, x, y):
                    self.x = x
                    self.y = y
                def __add__(self, o):
                    return V(self.x + o.x, self.y + o.y)
                def __sub__(self, o):
                    return V(self.x - o.x, self.y - o.y)
            def loop(n):
                a = V(1, 2)
                b = V(3, 5)
                for i in range(n):
                    a = a + b
                    a -= b
                    a = (a - b) + b
                return a.x, a.y
            print(first(loop, 500), loop(500))
        """)

    def test_dunder_add_not_implemented(self):
        # A NotImplemented result goes on to the right operand's slot and the
        # operator's error, without running the dunder again
        self.check("""
            calls = []
            class W:
                def __add__(self, o):
                    calls.append(1)
                    if isinstance(o, W):
                        return 1
                    return NotImplemented
            def loop(n, other):
                w = W()
                s = 0
                for i in range(n):
                    try:
                        s += w + other
                    except TypeError as e:
                        s -= 1
                return s
            print(first(loop, 500, W()), loop(500, W()), loop(500, 1.5), len(calls))
        """)

    def test_init_raises(self):
        # The initializer raises in the trace, with the instance half made;
        # an __init__ that returns a value fails the completion's check
        out = self.check("""
            class R:
                def __init__(self, x):
                    if x > 400:
                        raise ValueError(x)
                    self.x = x
            class W:
                def __init__(self, x):
                    return x if x > 400 else None
            def loop(n):
                s = 0
                try:
                    for i in range(n):
                        s = (s + (R(i).x & 1)) & 0xffff
                except ValueError as e:
                    return s, type(e).__name__
                return s
            def wrong(n):
                s = 0
                try:
                    for i in range(n):
                        s = (s + (W(i) is not None)) & 0xffff
                except TypeError as e:
                    return s, type(e).__name__
                return s
            print(first(loop, 400), loop(500), sys.getrefcount(R))
            print(wrong(500), wrong(500), sys.getrefcount(W))
        """)
        self.assertIn("'ValueError'", out[0])
        self.assertIn("'TypeError'", out[1])

    def test_init_code_replaced(self):
        # The initializer's code is replaced: the class's version holds,
        # the frame's guard sees the other code.  The site respecialises on
        # the new function version, so which compile is the last (and
        # whether it inlines) is not fixed; the results are
        self.check("""
            class P:
                def __init__(self, x):
                    self.x = x
            def other(self, x):
                self.x = -x
            def loop(n):
                s = 0
                for i in range(n):
                    if i == 300:
                        P.__init__.__code__ = other.__code__
                    s = (s + P(i).x) & 0xffff
                return s
            print(first(loop, 500))
            print(loop(500))
        """, traced=False)

    def test_init_getframe(self):
        # sys._getframe() from __init__ under the trace: the caller is the
        # loop, as in the interpreter
        self.check("""
            class P:
                def __init__(self, x):
                    f = sys._getframe(1)
                    self.x = (f.f_code.co_name, f.f_locals["i"] == x)
            def loop(n):
                s = 0
                for i in range(n):
                    p = P(i)
                    s += p.x[1]
                return s, p.x[0]
            print(first(loop, 500), loop(500))
        """, inlined=False, traced=False)

    def test_polymorphic_receiver(self):
        # One call site, two classes: the site is generic, and the recorded
        # iteration enters whichever method it met.  The trace inlines that
        # callee behind a guard on its version; the other class exits at
        # the guard
        self.check("""
            class A:
                def f(self, x):
                    return x + 1
            class B:
                def f(self, x):
                    return x + 2
            def loop(objs, n):
                s = 0
                for i in range(n):
                    s = objs[i & 1].f(s)
                return s
            objs = [A(), B()]
            objs[0].f(0), objs[1].f(0)
            print(first(loop, objs, 500), loop(objs, 500))
        """)

    def test_polymorphic_bound_methods(self):
        # The callable is an owned temporary of the call (a method object
        # that the subscript returns): the call's push counts the method's
        # function and receiver, then releases the method
        self.check("""
            class A:
                def f(self, x):
                    return x + 1
            class B:
                def f(self, x):
                    return x + 2
            def loop(fs, n):
                s = 0
                for i in range(n):
                    s = fs[i & 1](s)
                return s
            a, b = A(), B()
            fs = [a.f, b.f]
            # A callee that has not run has no executing copy to inline
            fs[0](0), fs[1](0)
            counts = lambda: (sys.getrefcount(a), sys.getrefcount(b),
                              sys.getrefcount(A.f), sys.getrefcount(B.f),
                              sys.getrefcount(fs[0]), sys.getrefcount(fs[1]))
            before = counts()
            print(first(loop, fs, 500), loop(fs, 500))
            print([x - y for x, y in zip(counts(), before)])
        """)

    def test_polymorphic_bound_methods_in_a_local(self):
        self.check("""
            class A:
                def f(self, x):
                    return x + 1
            class B:
                def f(self, x):
                    return x + 2
            def loop(fs, n):
                s = 0
                for i in range(n):
                    f = fs[i & 1]
                    s = f(s)
                return s
            a, b = A(), B()
            fs = [a.f, b.f]
            fs[0](0), fs[1](0)
            counts = lambda: (sys.getrefcount(a), sys.getrefcount(b),
                              sys.getrefcount(A.f), sys.getrefcount(B.f),
                              sys.getrefcount(fs[0]), sys.getrefcount(fs[1]))
            before = counts()
            print(first(loop, fs, 500), loop(fs, 500))
            print([x - y for x, y in zip(counts(), before)])
        """)

    def test_a_bound_method_temporary_exits_without_leaking(self):
        # The loop's callee raises at the last iteration: the exit leaves
        # the pushed frame, whose function and receiver the push counted
        self.check("""
            class A:
                def f(self, x):
                    if x == 400:
                        raise ValueError(x)
                    return x + 1
            def loop(fs, n):
                s = 0
                for i in range(n):
                    s = fs[0](s)
                return s
            a = A()
            fs = [a.f]
            before = (sys.getrefcount(a), sys.getrefcount(A.f), sys.getrefcount(fs[0]))
            for _ in range(3):
                try:
                    loop(fs, 500)
                except ValueError as e:
                    print("raised", e.args)
            print([x - y for x, y in zip((sys.getrefcount(a), sys.getrefcount(A.f),
                                          sys.getrefcount(fs[0])), before)])
        """, traced=False)

    def test_callee_with_defaults_is_opaque(self):
        # One site, two functions with defaults: the site is generic and the
        # classification does not admit the callee (the call takes fewer
        # operands than the code has parameters).  The loop compiles with
        # the call residual: it is traced and does not inline
        self.check("""
            def f(x, k=1):
                return x + k
            def g(x, k=2):
                return x + k - 1
            def loop(fs, n):
                s = 0
                for i in range(n):
                    s = fs[i & 1](s)
                return s
            fs = [f, g]
            print(first(loop, fs, 500), loop(fs, 500))
        """, inlined=False)

    def test_exception_in_an_opaque_callee(self):
        # The callee raises on one iteration: the trace's residual call
        # leaves by the raise, the loop's handler sees the error and the
        # callee's frame in its traceback, and the homes are as the
        # interpreter leaves them
        self.check("""
            def f(x, k=1):
                if x > 300:
                    raise ValueError(x)
                return x + k
            def g(x, k=2):
                if x > 300:
                    raise ValueError(x)
                return x + k - 1
            def loop(fs, n):
                s = 0
                try:
                    for i in range(n):
                        s = fs[i & 1](s)
                except ValueError as e:
                    return ("raised", s, e.args, e.__traceback__.tb_next.tb_frame.f_code.co_name)
                return s
            fs = [f, g]
            print(first(loop, fs, 500), loop(fs, 500), loop(fs, 100))
        """, inlined=False)

    def test_site_respecialised_after_the_recording(self):
        # The log enters f; the site then sees g, and its entry names g
        # when the saved log compiles: the trace does not inline f's words
        # behind the guard of g's version, it calls residually
        got = run("""
            def f(x):
                return x + 1
            def g(x):
                return x + 2
            def loop(fn, n):
                s = 0
                for i in range(n):
                    s = fn(s)
                return s
            t.trace_configure(10**6, 0)
            for _ in range(50):
                loop(f, 100)
            (e,) = t.trace_entries(loop.__code__)
            t.trace_arm(loop.__code__, e[0], 1)
            loop(f, 100)
            saved = t.trace_log_save()
            before = t.trace_compile_last(False, saved)
            for _ in range(50):
                loop(g, 100)
            after = t.trace_compile_last(False, saved)
            print(len(before["lframes"]) > 1, len(after["lframes"]) > 1,
                  "Call.Exact as Call.Generic" in after["trace"])
        """, "always", isolated=True)
        self.assertEqual(got, ["True False True"])

    def test_borrowed_extern_in_virtual_frame(self):
        # Borrowed-word externs (obj.AsciiChar via ASCII string indexing,
        # obj.ClassmethodFunction via @classmethod) inside nested virtual
        # inlined callees must never record a virtual-frame sentinel as their
        # borrow keeper (regression test for _PyTraceExpand_OwnOf).
        self.check("""
            class Tag:
                @classmethod
                def pick(cls, s, idx):
                    return s[idx]

            def inner_char(s, idx):
                return s[idx]

            def outer_char(s, idx):
                return inner_char(s, idx)

            def loop(s, n):
                hits = 0
                m = len(s)
                for i in range(n):
                    c1 = outer_char(s, i % m)
                    c2 = Tag.pick(s, i % m)
                    if c1 == c2 and c1 == 'a':
                        hits += 1
                return hits

            s = "abcdefga"
            print(first(loop, s, 500), loop(s, 500))
        """)


class LogicalFrameTests(unittest.TestCase):
    """A trace records each activation it runs as a logical frame
    (_PyTraceLFrame): its code, its caller, its kind, the recursion unit
    it holds and its continuation, apart from the frame pointer that a
    snapshot materializes"""

    def test_each_enter_records_its_activation(self):
        out = run("""
            def f(a, b):
                return a + b
            class C:
                def m(self, x):
                    return x + 1
            class P:
                def __init__(self, x):
                    self.x = x
            def loop(n):
                s = 0
                c = C()
                for i in range(n):
                    s = (s + f(i, 1) + c.m(i) + P(i).x) & 0xffff
                return s
            first(loop, 500)
            last = t.trace_compile_last()
            print(last["why"] or repr(last["lframes"]))
            print(f.__code__.co_nlocals, C.m.__code__.co_nlocals,
                  P.__init__.__code__.co_nlocals, loop.__code__.co_nlocals)
        """, "always")
        lframes = ast.literal_eval(out[-2])
        nf, nm, ninit, nloop = map(int, out[-1].split())
        names = [lf[0] for lf in lframes]
        self.assertEqual(names, ["loop", "f", "C.m", "P.__init__"])
        root, fl, ml, init = lframes
        self.assertEqual(root, ("loop", -1, "root", 0, 0, 0, 0, nloop))
        # Each call waits at its own word and goes on after it, in order
        for lf in (fl, ml, init):
            _, caller, got, budget, _, call, ret, _ = lf
            self.assertEqual((caller, got, budget), (0, "call", 1))
            self.assertLess(call, ret)
        self.assertLessEqual(fl[6], ml[5])
        self.assertLessEqual(ml[6], init[5])
        self.assertEqual((fl[7], ml[7], init[7]), (nf, nm, ninit))
        # __init__ has one logical frame, and no frame for a cleanup: its
        # result waits in the caller's discard slot, past the locals, for
        # the call's completion
        self.assertGreaterEqual(init[4], nloop)

    def test_trace_dump_passes_and_filter(self):
        # -X trace_dump=passes prints pass headers with nins delta and
        # ownership/keeper annotations, and PYTHON_TRACE_FILTER restricts
        # dumping to matching function names.
        script = textwrap.dedent("""
            def inner_pick(s, i):
                return s[i]

            def vframe_ascii_target(s, n):
                hits = 0
                m = len(s)
                for i in range(n):
                    if inner_pick(s, i % m) == 'a':
                        hits += 1
                return hits

            def unrelated_loop(n):
                total = 0
                for i in range(n):
                    total += i
                return total

            unrelated_loop(300)
            print(vframe_ascii_target("abcdabcd", 300))
        """)
        res = script_helper.assert_python_ok(
            "-X", "trace_dump=passes", "-c", script,
            PYTHON_JIT="always", PYTHON_TRACE="always",
            PYTHON_TRACE_FILTER="vframe_ascii_target",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "75")
        err = res.err.decode()
        self.assertIn("=== trace passes: vframe_ascii_target ===", err)
        self.assertIn("=== after emission: nins ", err)
        self.assertIn("=== after dce: nins ", err)
        self.assertIn(":B(k=%", err)
        self.assertNotIn("=== trace passes: unrelated_loop ===", err)
        # -X trace_dump=passes must not also emit the raw log dump
        self.assertNotIn("pytrace-log ", err)

        # -X trace_filter= works even under -E (which ignores PYTHON_TRACE_FILTER)
        res_x = script_helper.assert_python_ok(
            "-E", "-X", "jit=always", "-X", "trace=always",
            "-X", "trace_dump=passes", "-X", "trace_filter=vframe_ascii_target",
            "-c", script,
            PYTHON_TRACE_FILTER="unrelated_loop",
            __isolated=False,
        )
        self.assertEqual(res_x.out.decode().strip(), "75")
        err_x = res_x.err.decode()
        self.assertIn("=== trace passes: vframe_ascii_target ===", err_x)
        self.assertNotIn("=== trace passes: unrelated_loop ===", err_x)
        self.assertNotIn("pytrace-log ", err_x)

        # -E ignores PYTHON_TRACE_FILTER when -X trace_filter is not set
        res_e = script_helper.assert_python_ok(
            "-E", "-X", "jit=always", "-X", "trace=always",
            "-X", "trace_dump=passes", "-c", script,
            PYTHON_TRACE_FILTER="vframe_ascii_target",
            __isolated=False,
        )
        self.assertEqual(res_e.out.decode().strip(), "75")
        err_e = res_e.err.decode()
        self.assertIn("=== trace passes: unrelated_loop ===", err_e)
        self.assertIn("=== trace passes: vframe_ascii_target ===", err_e)

    def test_multi_return_tuple_inline_and_borrowed_args(self):
        out = run("""
            import gc, weakref

            class Box:
                def __init__(self, v):
                    self.v = v

            def split_pair(box, x):
                if x & 1:
                    return (box.v + x, x + 1)
                return (box.v + x + 2, x + 3)

            def loop(box, n):
                s = 0
                for i in range(n):
                    a, b = split_pair(box, i)
                    s += a + b
                return s

            b = Box(10)
            ref = weakref.ref(b)
            res = first(loop, b, 500)
            expected = sum(
                (10 + i + i + 1) if (i & 1) else (10 + i + 2 + i + 3)
                for i in range(500)
            )
            assert res == expected, (res, expected)
            del b
            gc.collect()
            assert ref() is None
            print("OK")
        """, "always")
        self.assertEqual(out[-1], "OK")


if __name__ == "__main__":
    unittest.main()
