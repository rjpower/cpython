import unittest
from test.test_jit._support import *
from test.test_jit._support import _testinternalcapi, _has_gnu_backtrace



class TestSwitches(unittest.TestCase):

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_modes(self):
        src = "import sys; print(sys._jit.is_enabled())"
        self.assertEqual(run(src).strip(), "False")
        for mode in ("on", "always"):
            self.assertEqual(run(src, f"jit={mode}").strip(), "True")
        self.assertEqual(run(src, "jit=off").strip(), "False")
        for value, out in (("always", "True"), ("1", "True"), ("0", "False"),
                           ("off", "False")):
            with self.subTest(value=value):
                self.assertEqual(run(src, env={"PYTHON_JIT": value}).strip(), out)
        # The option wins over the variable
        self.assertEqual(
            run(src, "jit=off", env={"PYTHON_JIT": "always"}).strip(), "False")

    def test_bad_values(self):
        rc, _, err = script_helper.assert_python_failure("-X", "jit=sometimes",
                                                         "-c", "pass")
        self.assertIn(b"-X jit", err)
        rc, _, err = script_helper.assert_python_failure(
            "-c", "pass", PYTHON_JIT="2", __isolated=False)
        self.assertIn(b"PYTHON_JIT", err)

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_warmup_variable(self):
        # The previous value that set_jit_warmup() returns is the warm-up
        # in force since startup
        src = "import _testinternalcapi as c; print(c.set_jit_warmup(7))"
        env = {"PYTHON_JIT_WARMUP": "500"}
        self.assertEqual(run(src, "jit=on", env=env).strip(), "500")
        # always compiles at the first event, whatever the variable says
        self.assertEqual(run(src, "jit=always", env=env).strip(), "1")
        # (an empty value is unset, as for every PYTHON* variable)
        for value in ("0", "-3", "x", "12x"):
            with self.subTest(value=value):
                rc, _, err = script_helper.assert_python_failure(
                    "-c", "pass", PYTHON_JIT="on", PYTHON_JIT_WARMUP=value,
                    __isolated=False)
                self.assertIn(b"PYTHON_JIT_WARMUP", err)

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_code_budget_variable(self):
        # Once the copies pass the budget, the warm-up is at least the over
        # value; the budget 0 is no budget
        src = """
            import _testinternalcapi as c
            def hot(): return 1
            for i in range(10):
                hot()
            print(c.set_jit_warmup(7))
        """
        env = {"PYTHON_JIT_WARMUP": "2", "PYTHON_JIT_WARMUP_OVER": "5000"}
        self.assertEqual(
            run(src, "jit=on", env=dict(env, PYTHON_JIT_CODE_BUDGET="1")).split(),
            ["5000"])
        self.assertEqual(
            run(src, "jit=on", env=dict(env, PYTHON_JIT_CODE_BUDGET="0")).split(),
            ["2"])
        for name, value in (("PYTHON_JIT_WARMUP_OVER", "0"),
                            ("PYTHON_JIT_WARMUP_OVER", "x"),
                            ("PYTHON_JIT_CODE_BUDGET", "-1"),
                            ("PYTHON_JIT_CODE_BUDGET", "12x")):
            with self.subTest(name=name, value=value):
                rc, _, err = script_helper.assert_python_failure(
                    "-c", "pass", PYTHON_JIT="on", __isolated=False,
                    **{name: value})
                self.assertIn(name.encode(), err)

    def test_isolated_ignores_variable(self):
        out = script_helper.assert_python_ok(
            "-I", "-c", "import sys; print(sys._jit.is_enabled())",
            PYTHON_JIT="always").out
        self.assertEqual(out.strip(), b"False")



class TestCompiled(JitTestCase):

    def test_straight_line(self):
        self.check_compiled("""
            import sys
            def f(a, b):
                c = a + b
                d = c * a - b
                print("active", sys._jit.is_active())
                return (c, d, str(d), [a, b], {a: b})
            for i in range(3):
                print(f(i, 2.5))
            print(f("x", "y") if False else f(3, 4))
        """)

    def test_branches_and_loops(self):
        self.check_compiled("""
            import sys
            def f(n):
                s = 0
                for i in range(n):
                    if i % 3 == 0:
                        s += i
                    elif i % 3 == 1:
                        continue
                    else:
                        s -= 1
                    while s > 100:
                        s //= 2
                print("active", sys._jit.is_active())
                return s
            def g(xs):
                return [x for x in xs if x and not x % 2], any(x > 5 for x in xs)
            print(f(1000), f(0), g(range(10)))
        """)

    def test_calls_and_recursion(self):
        self.check_compiled("""
            import sys
            def fib(n):
                return n if n < 2 else fib(n - 1) + fib(n - 2)
            def deep(n):
                if n == 0:
                    print("active", sys._jit.is_active())
                    return 0
                return 1 + deep(n - 1)
            class A:
                def __init__(self, x):
                    self.x = x
                def m(self, *args, k=1, **kw):
                    return self.x + sum(args) + k + len(kw)
            def kw(**kw):
                return sorted(kw.items())
            print(fib(20), deep(200), A(3).m(1, 2, k=5, z=1), kw(a=1, b=2))
            print(list(map(lambda x: x * 2, range(5))), sorted([3, 1, 2], key=lambda x: -x))
        """)

    def test_exceptions(self):
        self.check_compiled("""
            import sys
            def thrower(n):
                if n == 0:
                    raise ValueError("bottom")
                return thrower(n - 1)
            def f():
                out = []
                for exc in (ZeroDivisionError, KeyError, None):
                    try:
                        try:
                            if exc is ZeroDivisionError:
                                1 / 0
                            elif exc is KeyError:
                                {}[1]
                        finally:
                            out.append("finally")
                    except ArithmeticError as e:
                        out.append(type(e).__name__)
                    except LookupError as e:
                        out.append(repr(e))
                    else:
                        out.append("else")
                try:
                    thrower(50)
                except ValueError as e:
                    out.append(str(e))
                try:
                    try:
                        raise TypeError("a")
                    except TypeError as e:
                        raise RuntimeError("b") from e
                except RuntimeError as e:
                    out.append((str(e), str(e.__cause__)))
                try:
                    raise ExceptionGroup("g", [ValueError(1), KeyError(2)])
                except* ValueError as eg:
                    out.append("star-value")
                except* KeyError as eg:
                    out.append("star-key")
                print("active", sys._jit.is_active())
                return out
            class CM:
                def __enter__(self): return self
                def __exit__(self, *a): return True
            def g():
                with CM():
                    raise OSError
                return "suppressed"
            print(f(), g())
            try:
                thrower(3)
            except ValueError as e:
                import traceback
                print([fs.name for fs in traceback.extract_tb(e.__traceback__)])
        """)

    def test_generators_and_coroutines(self):
        self.check_compiled("""
            import sys, asyncio
            def gen(n):
                for i in range(n):
                    x = yield i * i
                    if x:
                        yield -x
                print("active", sys._jit.is_active())
                return "done"
            def delegate():
                r = yield from gen(3)
                yield r
            g = gen(5)
            out = [next(g), g.send(7), next(g)]
            out += list(gen(4)), list(delegate())
            def closer():
                try:
                    yield 1
                finally:
                    out.append("closed")
            c = closer(); next(c); c.close()
            async def leaf(x):
                await asyncio.sleep(0)
                return x + 1
            async def main():
                print("active", sys._jit.is_active())
                vals = await asyncio.gather(*(leaf(i) for i in range(5)))
                async def agen():
                    for i in range(3):
                        yield i
                return vals, [v async for v in agen()]
            print(out, asyncio.run(main()))
            def thrown():
                try:
                    yield 1
                except KeyError:
                    yield "caught"
            t = thrown(); next(t); print(t.throw(KeyError))
        """)

    def test_settrace_while_compiled(self):
        # Tracing switched on inside a compiled function: the events of its
        # callees and of the frames it starts are the interpreter's.
        self.check_same("""
            import sys
            events = []
            def tracer(frame, event, arg):
                events.append((frame.f_code.co_name, event, frame.f_lineno))
                return tracer
            def callee(n):
                s = 0
                for i in range(n):
                    s += i
                return s
            def f():
                callee(3)
                sys.settrace(tracer)
                x = callee(3)
                y = callee(2)
                sys.settrace(None)
                return x + y
            for i in range(3):
                f()
            print(f())
            print(events)
        """)

    def test_jump_over_comprehension(self):
        # A debugger's f_lineno jump backward over a comprehension, at the
        # line after it: under always the frame runs JUMP_BACKWARD_JIT and
        # RESUME_JIT, whose owner programs the jump reads, as the
        # interpreter's JUMP_BACKWARD.
        self.check_same("""
            import sys
            def f(out):
                out.append(1)
                x = [i for i in range(10)]
                out.append(3)
            first = f.__code__.co_firstlineno
            jumped = []
            def tracer(frame, event, arg):
                if frame.f_code is f.__code__:
                    if (event == "line" and frame.f_lineno == first + 3
                            and not jumped):
                        jumped.append(True)
                        try:
                            frame.f_lineno = first + 1
                        except ValueError as error:
                            jumped.append(str(error))
                    return tracer
                return None
            out = []
            sys.settrace(tracer)
            f(out)
            sys.settrace(None)
            print(out, jumped)
        """)

    def test_monitoring_while_compiled(self):
        # LINE and branch events switched on in the middle of a compiled
        # function start in that function at once, as in the interpreter.
        self.check_same("""
            import sys
            mon = sys.monitoring
            E = mon.events
            TOOL = 3
            events = []
            def f(n, on):
                s = 0
                for i in range(n):
                    if i == 2 and on:
                        mon.set_events(TOOL, E.LINE | E.BRANCH_LEFT | E.BRANCH_RIGHT
                                       | E.PY_RETURN | E.CALL)
                    if i % 2:
                        s += i
                return s
            mon.use_tool_id(TOOL, "test")
            mon.register_callback(TOOL, E.LINE,
                lambda code, line: events.append(("line", code.co_name, line)))
            mon.register_callback(TOOL, E.BRANCH_LEFT,
                lambda code, a, b: events.append(("left", code.co_name, a, b)))
            mon.register_callback(TOOL, E.BRANCH_RIGHT,
                lambda code, a, b: events.append(("right", code.co_name, a, b)))
            mon.register_callback(TOOL, E.PY_RETURN,
                lambda code, off, v: events.append(("return", code.co_name, v)))
            for i in range(5):
                f(6, False)
            r = f(6, True)
            mon.set_events(TOOL, 0)
            print(r, f(6, False))
            print(events)
        """)

    def test_return_to_a_frame_at_the_switch_word(self):
        # Observation ends while outer, observed, waits on mid: the change
        # sends both to the switch word.  mid goes on in the evaluator,
        # compiles at its loop and returns from its unit to outer, whose
        # code compiles again: the unit hands the switch word to the
        # evaluator.  noop's return takes outer out of its unit first.
        prelude = """
            import sys
            mon = sys.monitoring
            E = mon.events
            mon.use_tool_id(3, "test")
            mon.register_callback(3, E.LINE, lambda code, line: None)
        """
        ways = {
            "settrace": ("sys.settrace(lambda *args: None)", "sys.settrace(None)"),
            "setprofile": ("sys.setprofile(lambda *args: None)", "sys.setprofile(None)"),
            "monitoring": ("mon.set_events(3, E.LINE)", "mon.set_events(3, 0)"),
        }
        for way, (on, off) in ways.items():
            with self.subTest(way=way):
                self.check_same(prelude + f"""
            def noop():
                pass
            def inner():
                {off}
            def mid():
                inner()
                s = 0
                for i in range(3):
                    s += i
                return s
            def outer(observe):
                if observe:
                    {on}
                noop()
                return mid() + 1
            print(outer(False), outer(True), outer(False))
        """)

    def test_return_to_a_compiled_frame_after_disable(self):
        # f waits in its unit on g when LINE goes on, so its resume point is
        # the switch word; a second call of f returns DISABLE at each of its
        # lines, which clears the code's observed mark with no walk.  g's
        # return finds f's unit retired and the code no longer observed:
        # the switch word stays in the evaluator.
        self.check_same("""
            import sys
            mon = sys.monitoring
            E = mon.events
            mon.use_tool_id(3, "test")
            lines = []
            def line(code, n):
                if code is f.__code__:
                    lines.append(n - f.__code__.co_firstlineno)
                    return mon.DISABLE
            mon.register_callback(3, E.LINE, line)
            def g(mode):
                if mode == 1:
                    mon.set_events(3, E.LINE)
                    f(2)
                return mode
            def f(mode):
                x = g(mode)
                return x
            print(f(0), f(1), f(0), sorted(lines))
            mon.set_events(3, 0)
        """)

    @unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
    def test_recompiled_after_specialization(self):
        out = run("""
            import sys, _testinternalcapi as t
            def f(a, b):
                return a.x + b
            class A:
                x = 1
            first = None
            for i in range(20):
                f(a=A(), b=i)
                if first is None:
                    first = dict(t.jit_unit(f.__code__))
            last = t.jit_unit(f.__code__)
            print(first["compiles"], last["compiles"], last["invalid"], last["units"])
        """, "jit=always")
        first, last, invalid, units = map(int, out.split())
        self.assertEqual(first, 1)
        self.assertGreater(last, 1)
        self.assertLessEqual(last, 8)
        self.assertEqual(invalid, 0)
        # Each recompile frees the unit that it supersedes
        self.assertEqual(units, 1)

    @unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
    def test_specialize_deopt_respecialize_terminates(self):
        # A site that specializes, deoptimizes and specializes again in one
        # long-running loop: it finishes, the code compiles at most the cap
        # times, and the results are the interpreter's.
        src = """
            import _testinternalcapi as t
            class A:
                def __init__(self): self.v = 1
            class B:
                __slots__ = ("v",)
                def __init__(self): self.v = 2
            def loop(n):
                total = 0
                objs = [A(), B(), 3.5, 2]
                for phase in range(12):
                    o = objs[phase % 4]
                    for i in range(n):
                        if isinstance(o, (A, B)):
                            total += o.v
                        else:
                            total = total + o
                return total
            print(loop(2500))
            u = t.jit_unit(loop.__code__)
            print(u and u["compiles"] <= 8)
        """
        expected = run(src, "jit=off")
        for mode in ("always", "on"):
            with self.subTest(mode=mode):
                got = run(src, f"jit={mode}")
                self.assertEqual(got.split()[0], expected.split()[0])
                self.assertEqual(got.split()[1], "True")

    @unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
    def test_warm_up(self):
        out = run("""
            import _testinternalcapi as t
            def once(): return 1
            def hot(): return 2
            def loop():
                s = 0
                for i in range(25000):
                    s += i
                return s
            once()
            for i in range(25000):
                hot()
            loop()
            print(t.jit_unit(once.__code__) is None,
                  t.jit_unit(hot.__code__) is not None,
                  t.jit_unit(loop.__code__) is not None)
        """, "jit=on")
        self.assertEqual(out.split(), ["True", "True", "True"])

    @unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
    def test_set_warm_up(self):
        out = run("""
            import _testinternalcapi as t
            print(t.set_jit_warmup(1000))
            def hot(): return 2
            before = t.jit_stats()
            for i in range(100):
                hot()
            print(t.jit_unit(hot.__code__) is None)
            t.set_jit_warmup(32)
            for i in range(100):
                hot()
            after = t.jit_stats()
            print(t.jit_unit(hot.__code__) is not None,
                  after["compiles"] > before["compiles"],
                  after["words"] > before["words"])
        """, "jit=on")
        self.assertEqual(out.split(), ["1024", "True", "True", "True", "True"])

    def test_perf_map(self):
        if not sys.platform.startswith("linux"):
            self.skipTest("perf maps are Linux files")
        out = run("""
            import os
            def jitted_function_name(): return 1
            jitted_function_name()
            path = f"/tmp/perf-{os.getpid()}.map"
            with open(path) as f:
                names = [line.split(" ", 2)[2] for line in f]
            os.unlink(path)
            print(any(n.startswith("py::jit:jitted_function_name:") for n in names))
        """, "jit=always", "perf")
        self.assertEqual(out.strip(), "True")


if __name__ == "__main__":
    unittest.main()
