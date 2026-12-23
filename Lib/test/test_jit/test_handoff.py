import unittest
from test.test_jit._support import *
from test.test_jit._support import _testinternalcapi, _has_gnu_backtrace



@unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
class TestHandOff(JitTestCase):
    """The evaluator hands a frame to its code's unit at a frame entry, a
    return or yield into a frame whose code has live entries, a generator
    resume, a backward jump and a handled exception; compiled code goes to
    the evaluator at a switch to code that publishes no entries."""

    def check_hand_off(self, source):
        """The script prints the same in both modes and with the JIT off,
        apart from the lines that start with 'jit', which hold what the JIT
        did: under the JIT they must be as the script's expected line
        ('jit-expect ...') says."""
        source = HAND_OFF_PRELUDE + textwrap.dedent(source)
        strip = lambda out: [l for l in out.splitlines() if not l.startswith("jit")]
        expected = run(source, "jit=off")
        for mode in ("always", "on"):
            with self.subTest(mode=mode):
                got = run(source, f"jit={mode}")
                self.assertEqual(strip(got), strip(expected))
                lines = [l.split() for l in got.splitlines() if l.startswith("jit")]
                self.assertTrue(lines, got)
                for name, *values in lines:
                    want = name.split(":", 1)[1].split(",")
                    self.assertEqual(values, want, f"{name}\n{got}")

    def test_call_into_compiled_code(self):
        # An interpreted caller enters its callee's unit at the callee's
        # RESUME
        self.check_hand_off("""
            def callee(x):
                return x + 1, sys._jit.is_active()
            callee(0)
            settle()
            def caller():
                return [callee(i) for i in range(3)], sys._jit.is_active()
            caller = fresh(caller)
            values, active = caller()
            print([v for v, _ in values])
            print("jit:True,True,True,False", *[a for _, a in values], active)
        """)

    def test_return_into_compiled_caller(self):
        # A compiled caller goes back to its unit when an interpreted callee
        # returns into it, and after a callee raised into it
        self.check_hand_off("""
            def callee():
                return sys._jit.is_active()
            def thrower():
                raise KeyError(sys._jit.is_active())
            def caller(f, g):
                inner = f()
                after = sys._jit.is_active()
                try:
                    g()
                except KeyError as e:
                    caught = e.args[0], sys._jit.is_active()
                return inner, after, *caught
            caller(callee, thrower)
            settle()
            print("jit:False,True,False,True", *caller(fresh(callee), fresh(thrower)))
            print("jit:True", compiled(caller))
        """)

    def test_generator_resumed_into_compiled_code(self):
        # An interpreted consumer, by next() and by a for loop, resumes a
        # compiled generator in its unit, and the generator yields back
        self.check_hand_off("""
            def gen(n):
                for i in range(n):
                    yield i, sys._jit.is_active()
            def delegate(n):
                yield from gen(n)
            list(gen(2)); list(delegate(1))
            settle()
            def consume():
                g = gen(3)
                first = next(g)
                rest = [x for x in g]
                return [first] + rest + list(delegate(2)), sys._jit.is_active()
            items, active = fresh(consume)()
            print([i for i, _ in items])
            print("jit:True,True,True,True,True,False", *[a for _, a in items], active)
        """)

    def test_rare_case_rejoins_the_unit(self):
        # Binary.Generic runs directly in the compiled unit without leaving to
        # the evaluator: hand-offs stay bounded and no per-iteration rejoins
        # are needed.
        self.check_hand_off("""
            class V(int):
                pass
            kinds = [type(f"V{i}", (V,), {}) for i in range(12)]
            def f(vs):
                s = 0
                for v in vs:
                    s += v * 2
                return s
            for i in range(3):
                f([k(3) for k in kinds])
            settle()
            s0 = t.jit_stats()
            print(f([k(3) for k in kinds] * 4))
            s1 = t.jit_stats()
            handoffs = s1["handoffs"] - s0["handoffs"]
            u = t.jit_unit(f.__code__)
            in_unit = u is not None and any(
                arm == "Binary.Generic" and how == "compiled"
                for arm, how in u["plans"].values())
            print("jit:True,True", in_unit, handoffs < 60)
        """)

    def test_generic_test_rejoins_the_unit(self):
        # TestBranch.Generic runs directly in the M8 unit without leaving to
        # the evaluator: hand-offs stay bounded by the Python __eq__ calls.
        self.check_hand_off("""
            class K:
                def __eq__(self, other):
                    return other % 2 == 0
            kinds = [type(f"K{i}", (K,), {}) for i in range(12)]
            def f(ks):
                hits = 0
                for i, k in enumerate(ks):
                    if k == i:
                        hits += 1
                return hits
            # The globals that the measurement writes exist before f
            # compiles, so that its global reads do not miss
            s0 = s1 = handoffs = u = xs = None
            for i in range(3):
                f([k() for k in kinds])
            settle()
            xs = [k() for k in kinds] * 4
            s0 = t.jit_stats()
            print(f(xs))
            s1 = t.jit_stats()
            handoffs = s1["handoffs"] - s0["handoffs"]
            u = t.jit_unit(f.__code__)
            in_unit = u is not None and any(
                arm == "TestBranch.Generic" and how == "compiled"
                for arm, how in u["plans"].values())
            print("jit:True,True", in_unit, handoffs < 60)
        """)

    def test_generic_store_rejoins_the_unit(self):
        # AttrWrite.Generic runs directly in the M8 unit without leaving to
        # the evaluator: hand-offs stay bounded by the Python __setattr__ and
        # __delattr__ calls.
        self.check_hand_off("""
            class S:
                def __setattr__(self, name, value):
                    object.__setattr__(self, name, value)
                def __delattr__(self, name):
                    object.__delattr__(self, name)
            def f(objs):
                for i, o in enumerate(objs):
                    o.x = i
                    del o.x
                return len(objs)
            # The globals that the measurement writes exist before f
            # compiles, so that its global reads do not miss
            s0 = s1 = handoffs = u = objs = None
            for i in range(3):
                f([S() for _ in range(12)])
            settle()
            objs = [S() for _ in range(48)]
            s0 = t.jit_stats()
            print(f(objs))
            s1 = t.jit_stats()
            handoffs = s1["handoffs"] - s0["handoffs"]
            u = t.jit_unit(f.__code__)
            in_unit = u is not None and any(
                arm == "AttrWrite.Generic" and how == "compiled"
                for arm, how in u["plans"].values())
            print("jit:True,True", in_unit, handoffs < 110)
        """)

    def test_backward_jump_of_a_one_off_call(self):
        # A one-off call warms up in its own loop and goes on compiled from
        # a backward jump
        self.check_hand_off("""
            t.set_jit_warmup(50)
            def once(n):
                s = 0
                seen = []
                for i in range(n):
                    s += i
                    if i in (0, n - 1):
                        seen.append(sys._jit.is_active())
                return s, seen
            s, seen = once(10000)
            print(s)
            print("jit:True", seen[-1])
            print("jit:True", compiled(once))
        """)

    def test_exception_caught_in_compiled_frame(self):
        self.check_hand_off("""
            def f(n):
                out = []
                for i in range(n):
                    try:
                        if i % 2:
                            raise ValueError(i)
                        out.append({}[i])
                    except KeyError:
                        out.append(("key", sys._jit.is_active()))
                    except ValueError as e:
                        out.append(("value", sys._jit.is_active()))
                return out
            f(2)
            settle()
            out = f(4)
            print([k for k, _ in out])
            print("jit:True,True,True,True", *[a for _, a in out])
        """)

    def test_monitoring_switched_on_in_compiled_frame(self):
        # An interpreted callee switches monitoring on and returns into a
        # compiled caller, whose unit is retired: the caller goes on in the
        # interpreter, with the interpreter's events.  So does a generator
        # suspended in its unit, resumed after its unit was retired.
        self.check_hand_off("""
            mon = sys.monitoring
            E = mon.events
            TOOL = 3
            events = []
            mon.use_tool_id(TOOL, "test")
            mon.register_callback(TOOL, E.LINE,
                lambda code, line: events.append((code.co_name, line)))
            def switch():
                mon.set_events(TOOL, E.LINE)
            def gen():
                yield sys._jit.is_active()
                yield sys._jit.is_active()
            def f(on):
                s = 0
                for i in range(4):
                    if on and i == 2:
                        switch()
                    s += i
                return s, sys._jit.is_active()
            f(False)
            g = gen()
            g_before = next(g)
            settle()
            s, before = f(False)
            switch = fresh(switch)
            s2, after = f(True)
            g_after = next(g)
            mon.set_events(TOOL, 0)
            print(s, s2, events)
            print("jit:True,False,True,False", before, after, g_before, g_after)
        """)

    def test_jit_handlers_only_with_the_jit(self):
        # A code lowered with the JIT off holds none of the JIT's handlers
        src = """
            import _testinternalcapi as t
            def f(n):
                for i in range(n):
                    pass
            f(1)
            names = {w[0] for w in t.get_ir(f.__code__, True)}
            print(sorted(n for n in names if n.startswith(("Resume", "Jump"))))
        """
        self.assertEqual(run(src, "jit=off").strip(), "['Jump.Poll', 'Resume.Poll']")
        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                self.assertEqual(run(src, f"jit={mode}").strip(),
                                 "['Jump.Warm', 'Resume.Warm']")



class TestEntries(JitTestCase):
    """A frame switch goes to the target frame's word through its code's
    entry table, which the code publishes while its newest unit is valid
    (Python/jit.c, publish()): a retire or a stale mark unpublishes it, and
    the switch that finds none recompiles a stale unit."""

    def test_monitoring_unpublishes_until_the_code_recompiles(self):
        out = run("""
            import sys, _testinternalcapi as t
            def g():
                return sys._jit.is_active()
            def published():
                return t.jit_unit(g.__code__)["published"]
            print(g(), published())
            sys.monitoring.use_tool_id(3, "test")
            sys.monitoring.set_local_events(3, g.__code__,
                                            sys.monitoring.events.LINE)
            sys.monitoring.register_callback(3, sys.monitoring.events.LINE,
                                             lambda *a: None)
            print(g(), published())
            sys.monitoring.set_local_events(3, g.__code__, 0)
            sys.monitoring.free_tool_id(3)
            for i in range(3):
                g()
            print(g(), published())
        """, "jit=always")
        self.assertEqual(out.split(), ["True", "True", "False", "False",
                                       "True", "True"])

    def test_a_stale_unit_recompiles_at_the_next_switch(self):
        # f has no loop, so no backward jump of its own recompiles it: the
        # stale mark unpublishes the entries, and the next call switch goes
        # through the driver, which recompiles.  Call through a list so the
        # caller does not inline f.
        out = run("""
            import _testinternalcapi as t
            class O:
                x = 1
            def f(o):
                return o.x
            # Compiled before any word of f has specialised
            t.jit_compile(f.__code__)
            u = t.jit_unit(f.__code__)
            print(u["published"], u["invalid"], u["compiles"])
            o = O()
            for i in range(100):
                f(o=o)
            u = t.jit_unit(f.__code__)
            print(u["published"], u["invalid"], u["compiles"] > 1)
        """, "jit=always")
        self.assertEqual(out.split(), ["True", "0", "1", "True", "0", "True"])

    def test_a_frame_in_a_stale_copy_leaves_at_the_changed_word(self):
        # The outer frame's loop runs o.x's copy for A.  Its inner call
        # runs the same word on B's until it specialises for B: the copy
        # that the outer frame would go on in now reads feedback that A's
        # arm did not write, so it goes to the evaluator at the word
        # (Python/jit.c, divert_copy()).  The inner frame recompiles f and
        # frees that unit; the outer frame, suspended at a Python call,
        # returns through the new unit's entries, and the outer loop's
        # results stay the interpreter's
        out = self.check_same("""
            import sys, _testinternalcapi as t
            class A:
                def __init__(self, x):
                    self.x = x
            class B:
                __slots__ = ("x",)
                def __init__(self, x):
                    self.x = x
            def f(objs, inner):
                total = 0
                for o in objs:
                    total += o.x
                    if o is objs[10] and inner is not None:
                        total += f(inner, None)
                return total
            outer = [A(i) for i in range(20)]
            inner = [B(i) for i in range(1000)]
            print(f(outer, inner))
            u = t.jit_unit(f.__code__)
            print(sys._jit.is_active() == (u is not None and u["units"] == 1))
        """, modes=("always",))
        self.assertEqual(out.split(), [str(sum(range(20)) + sum(range(1000))),
                                       "True"])

    def test_a_compiled_head_moves_its_frame_to_the_observing_evaluator(self):
        # f is compiled and off the stack when LINE events start, so its
        # unit is still published: the frame start enters it, and its
        # Resume.Poll head instruments f and names the switch word in
        # return_pc (a REDIRECT status).  The frame goes on there and leaves
        # no entry in the thread's switch list.
        out = run("""
            import sys, _testinternalcapi as t
            m = sys.monitoring
            def f(x):
                y = x + 1
                return y
            for i in range(5):
                f(x=i)
            print(t.jit_unit(f.__code__)["published"])
            lines = []
            def line(code, n):
                if code is f.__code__:
                    lines.append(n - code.co_firstlineno)
            m.use_tool_id(3, "test")
            m.register_callback(3, m.events.LINE, line)
            m.set_events(3, m.events.LINE)
            base = t.eval_switch_count()
            f(x=1)
            f(x=2)
            after = t.eval_switch_count()
            m.set_events(3, 0)
            print(lines, after - base)
        """, "jit=always")
        self.assertEqual(out.splitlines(), ["True", "[1, 2, 1, 2] 0"])

    def test_heads_are_resume_poll_while_published(self):
        # Compile rewrites the code's Resume.Warm heads (the frame start and
        # each yield-from loop's resume) to Resume.Poll; a retire gives them
        # back, so that frame starts count warm-up events again
        out = run("""
            import sys, _testinternalcapi as t
            def g(it):
                yield from it
            def heads():
                return sorted({w[0] for w in t.get_ir(g.__code__, True)
                               if w[0].startswith("Resume.")})
            print(*heads())
            list(g(range(3)))
            print(*heads(), t.jit_unit(g.__code__)["published"])
            sys.monitoring.use_tool_id(3, "test")
            sys.monitoring.set_local_events(3, g.__code__,
                                            sys.monitoring.events.LINE)
            print(*heads(), t.jit_unit(g.__code__)["published"])
            sys.monitoring.set_local_events(3, g.__code__, 0)
            sys.monitoring.free_tool_id(3)
            for i in range(3):
                list(g(range(3)))
            print(*heads(), t.jit_unit(g.__code__)["published"])
        """, "jit=always")
        self.assertEqual(out.splitlines(), [
            "Resume.Warm", "Resume.Poll True", "Resume.Warm False",
            "Resume.Poll True"])

    def test_generator_transfers_are_shared_copies(self):
        # A generator's resume and yield, and a delegation's send and
        # yield, run in one shared function each: their copies are a tail
        # call of a few bytes, and both frames still run compiled (GF)
        out = run("""
            import sys, _testinternalcapi as t
            def gen(n):
                i = 0
                while i < n:
                    yield i, sys._jit.is_active()
                    i += 1
            def outer(n):
                yield from gen(n)
            def consume(n):
                return [x for x in outer(n)], sys._jit.is_active()
            for k in range(3):
                items, active = consume(10)
            print([i for i, _ in items], all(a for _, a in items), active)
            def copies(f, prefixes):
                u = t.jit_unit(f.__code__)
                ends = sorted([*u["entries"].values(), u["hot_bytes"]])
                for w, (arm, kind) in sorted(u["plans"].items()):
                    if arm.startswith(prefixes):
                        at = u["entries"][w]
                        yield arm, ends[ends.index(at) + 1] - at
            for f, prefixes in [(gen, ("Yield.",)),
                                (outer, ("Send.", "YieldFrom.")),
                                (consume, ("ForIter.",))]:
                for arm, size in copies(f, prefixes):
                    # Hot resume stubs include up to a 10-byte pinned
                    # Py_OWNED_MASK seed (37 B total), still far smaller
                    # than an inlined generator-transfer body.
                    print(arm, size < 48)
        """, "jit=always")
        lines = out.splitlines()
        self.assertEqual(lines[0], f"{list(range(10))} True True")
        self.assertEqual(sorted(lines[1:]), [
            "ForIter.Gen True", "Send.Gen True", "Yield.Ordinary True",
            "YieldFrom.Delegated True"])

    def test_a_delegation_chain_through_compiled_levels(self):
        # GN's chains move a yield-from chain in one transfer, through
        # compiled levels too (their heads are Resume.Poll): items, a throw
        # that the leaf handles and a close reach every level
        out = run("""
            import sys
            log = []
            def leaf(n):
                try:
                    for i in range(n):
                        try:
                            yield i, sys._jit.is_active()
                        except KeyError:
                            log.append("leaf caught")
                finally:
                    log.append("leaf closed")
            def mid(n):
                yield from leaf(n)
            def top(n):
                yield from mid(n)
            for k in range(3):
                g = top(100)
                items = [next(g) for i in range(50)]
                print(sum(i for i, _ in items), all(a for _, a in items))
                print(g.throw(KeyError))
                g.close()
                print(log)
                log.clear()
        """, "jit=always")
        self.assertEqual(out.splitlines()[-3:], [
            str(sum(range(50))) + " True", "(50, True)",
            "['leaf caught', 'leaf closed']"])



@unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
class TestReclamation(unittest.TestCase):
    """A dead code's units outlive it while a thread may run them: a
    departing word opens the thread's departure window, which its next
    frame switch closes, and the units wait on the interpreter's dead list
    until no thread is in a window (Python/jit.c, _PyJit_Reclaim()).  Freed
    unit memory is inaccessible, so a premature free crashes."""

    # The interpreter and both JIT modes
    MODES = (("jit=off",),) + (
        (("jit=on",), ("jit=always",)) if AVAILABLE else ())

    def check_modes(self, source):
        for options in self.MODES:
            with self.subTest(options=options):
                self.assertEqual(run(source, *options), "ok\n")

    def test_a_code_dies_in_its_own_return(self):
        # f replaces its function's code, so its frame holds the last
        # reference, which the return drops before the unit switches
        self.check_modes("""
            import _testinternalcapi as t, operator, weakref
            log = []
            for i in range(200):
                ns = {}
                exec("def f(self, n):\\n"
                     "    self.__code__ = (lambda self, n: None).__code__\\n"
                     "    return n + 1\\n", ns)
                f = ns.pop("f")
                ref = weakref.ref(f.__code__, lambda r: log.append(i))
                if i % 2:
                    t.jit_compile(f.__code__)
                call = operator.call if i % 3 else (lambda g, *a: g(*a))
                assert call(f, f, i) == i + 1
                assert ref() is None and log[-1] == i, (i, log[-1:])
                del f, ns
            print("ok")
        """)

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_a_window_on_another_thread_keeps_the_dead_units(self):
        # The worker's departing frame closes a local whose finalizer
        # blocks with the GIL released: its window stays open, so the units
        # of the codes that die meanwhile wait, through the main thread's
        # compiles; they go once the worker has left its unit.  The
        # ordinary return clears its frame in its unit (the vacant one
        # leaves the unit first: the next test).
        out = run("""
            import dis, threading, _testinternalcapi as t
            entered = threading.Event()
            release = threading.Event()
            class Blocker:
                def __del__(self):
                    entered.set()
                    release.wait()
            def depart():
                b = Blocker()
                return 1
            (at,) = [i.offset for i in dis.get_instructions(depart)
                     if i.opname == "RETURN_VALUE"]
            t.force_arm(depart.__code__, at, "Return.Ordinary")
            def worker():
                depart()
            def die():
                ns = {}
                exec("def f(n):\\n    return n + 1\\n", ns)
                t.jit_compile(ns["f"].__code__)
                assert ns["f"](1) == 2
            # Run the loop inside a helper so any superseded unit of the
            # test driver leaves the frame stack before final reclaim.
            def run_window():
                t.jit_compile(depart.__code__)
                th = threading.Thread(target=worker)
                th.start()
                entered.wait()
                for i in range(5):
                    die()
                during = t.jit_stats()["dead"]
                release.set()
                th.join()
                return during
            print(run_window() >= 5)
            t.jit_compile(worker.__code__)
            print(t.jit_stats()["dead"])
        """, "jit=always")
        self.assertEqual(out.split(), ["True", "0"])

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_a_vacant_return_holds_departure_window_during_clear(self):
        # Under the M8 method JIT, Return.Empty inlines RetireFixed inside
        # the unit after marking departure: a finalizer blocking during the
        # frame's clear keeps dead units safely pinned until the worker
        # leaves its unit, after which they are reclaimed.
        out = run("""
            import threading, _testinternalcapi as t
            entered = threading.Event()
            release = threading.Event()
            class Blocker:
                def __del__(self):
                    entered.set()
                    release.wait()
            def depart():
                b = Blocker()
                return 1
            def worker():
                depart()
            def die():
                ns = {}
                exec("def f(n):\\n    return n + 1\\n", ns)
                t.jit_compile(ns["f"].__code__)
                assert ns["f"](1) == 2
            def run_window():
                t.jit_compile(depart.__code__)
                th = threading.Thread(target=worker)
                th.start()
                entered.wait()
                for i in range(5):
                    die()
                during = t.jit_stats()["dead"]
                release.set()
                th.join()
                return during
            print(run_window() >= 5)
            t.jit_compile(worker.__code__)
            print(t.jit_stats()["dead"])
        """, "jit=always")
        self.assertEqual(out.split(), ["True", "0"])

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_a_raising_unit_leaves_no_window(self):
        # f replaces its function's code and raises, directly or from a
        # callee, so the unwinding of its compiled frame drops the code's
        # last reference.  The return of the compiled leaf before it opens
        # the thread's departure window.  f's caller, which is not warm,
        # goes on in the evaluator: the window is closed, and the next
        # compile frees the dead units.
        out = run("""
            import sys, _testinternalcapi as t
            def leaf(i):
                return i
            t.jit_compile(leaf.__code__)
            for i in range(10):
                ns = {"leaf": leaf}
                exec("def f(self, i):\\n"
                     "    self.__code__ = (lambda self, i: None).__code__\\n"
                     "    i = leaf(i)\\n"
                     "    if i % 2:\\n"
                     "        raise ValueError(i)\\n"
                     "    return int('x')\\n", ns)
                f = ns.pop("f")
                t.jit_compile(f.__code__)
                try:
                    f(f, i)
                except ValueError:
                    pass
                del f, ns
            print(t.jit_unit(sys._getframe().f_code) is None)
            print(t.jit_stats()["dead"] > 0)
            t.jit_compile((lambda: None).__code__)
            print(t.jit_stats()["dead"])
        """, "jit=on")
        self.assertEqual(out.split(), ["True", "True", "0"])

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_a_recompile_frees_the_unit_it_supersedes(self):
        # The recompile runs at f's own warm-up event, in the evaluator, and
        # no other frame of f runs: the old unit is freed at once
        out = run("""
            import _testinternalcapi as t
            class A:
                x = 1
            class B:
                x = 2
            def f(a, n):
                s = 0
                for i in range(n):
                    s += a.x
                return s
            in_use = []
            for k in range(12):
                assert f(A() if k % 2 else B(), 10) == (10 if k % 2 else 20)
                in_use.append(t.jit_stats()["memory_in_use"])
            u = t.jit_unit(f.__code__)
            print(u["compiles"] > 2, u["units"], t.jit_stats()["dead"],
                  in_use[-1] <= in_use[1])
        """, "jit=always")
        self.assertEqual(out.split(), ["True", "1", "0", "True"])

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_a_frame_in_a_superseded_unit_keeps_it(self):
        # The outer frame of f runs its unit's copy of a call into C
        # (operator.call), under which an inner frame of f changes a word
        # and recompiles f.  The superseded unit waits on the dead list,
        # with its copies diverted; the outer frame comes back into it, goes
        # on in the evaluator at its next word, and the next compile frees
        # the unit.
        src = """
            import operator, _testinternalcapi as t
            seen = []
            def f(a, depth, n=3):
                s = a
                for i in range(n):
                    s = s + a
                if depth:
                    s = s + operator.call(f, 1.5, depth - 1, 200)
                    s = s + a
                elif t.jit_unit(f.__code__) is not None:
                    seen.append(t.jit_stats()["dead"])
                return s
            for k in range(5):
                f(1, 0)
            print(f(1, 1))
            if seen:
                t.jit_compile((lambda: None).__code__)
                print(seen[-1] > 0, t.jit_stats()["dead"],
                      t.jit_unit(f.__code__)["units"])
        """
        expected = run(src, "jit=off")
        self.assertEqual(expected.split(), ["306.5"])
        out = run(src, "jit=always")
        # The inner frame's miss and its word's change may each recompile:
        # one or more units wait while the outer frame runs
        self.assertEqual(out.split(), ["306.5", "True", "0", "1"])

    def test_codes_come_and_go(self):
        self.check_modes("""
            import _testinternalcapi as t
            for i in range(300):
                ns = {}
                exec(f"def f(n):\\n"
                     f"    return n + {i} if n < 3 else f(n - 1)\\n", ns)
                f = ns["f"]
                if i % 2:
                    t.jit_compile(f.__code__)
                assert f(5) == 2 + i
                del f, ns
            print("ok")
        """)


if __name__ == "__main__":
    unittest.main()
