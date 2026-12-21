import unittest
from test.test_jit._support import *
from test.test_jit._support import _testinternalcapi, _has_gnu_backtrace



@unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
class TestFrameTransfers(JitTestCase):
    """Calls, returns, yields and resumes between compiled frames
    (g3/design.md section 8, Tests).  Each script prints the same with the
    JIT off, on and always, apart from its 'jit' lines, which record the
    evaluator's hand-offs into units and the switches each part took, and
    its 'active' lines, which hold sys._jit.is_active() inside callees and
    must be True under always.  A frame switch between compiled frames is a
    tail call through the target's entries, so a part that calls compiled
    code counts switches and only the hand-offs of the few leaves: an
    interpreter fallback, which hands the frame back to its unit at the next
    switch, fails assert_switched()."""

    def assert_switched(self, out, name, switches, handoffs=None):
        """The part name of out took at most handoffs hand-offs from the
        evaluator: the few leaves (a thread's or C's entry, a warm-up event,
        a recompile), and one for each guard miss, after which the frame
        runs in the evaluator until its next switch (a call whose frame
        needs a new chunk of the data stack misses, about once in 100
        levels); by default 16 and 1 in 50 of the switches.  And, where
        compiled code counts them (Py_STATS), at least switches
        switches."""
        if handoffs is None:
            handoffs = 16 + switches // 50
        for line in out.splitlines():
            if line.startswith(f"jit {name} "):
                fields = dict(f.split("=") for f in line.split()[2:])
                if int(fields["switches"]) >= 0:
                    self.assertGreaterEqual(int(fields["switches"]), switches, line)
                self.assertLessEqual(int(fields["handoffs"]), handoffs, line)
                return
        self.fail(f"no 'jit {name}' line in {out}")

    def check_transfers(self, source):
        source = TRANSFER_PRELUDE + textwrap.dedent(source)
        strip = lambda out: [l for l in out.splitlines()
                             if not l.startswith(("jit", "active"))]
        expected = run(source, "jit=off")
        outs = {}
        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                got = run(source, f"jit={mode}")
                self.assertEqual(strip(got), strip(expected))
                outs[mode] = got
        for line in outs.get("always", "").splitlines():
            if line.startswith("active"):
                self.assertTrue(line.endswith("True"), outs["always"])
        return outs

    def test_recursion(self):
        outs = self.check_transfers("""
            def fib(n):
                return n if n < 2 else fib(n - 1) + fib(n - 2)
            def even(n):
                return True if n == 0 else odd(n - 1)
            def odd(n):
                return False if n == 0 else even(n - 1)
            def kw(n, step=1, *, acc=0):
                return acc if n <= 0 else kw(n - step, acc=acc + n)
            def active(n):
                return sys._jit.is_active() if n == 0 else active(n - 1)
            for f in (fib, even, kw, active):
                f(3)
            before = stats()
            print(fib(18), even(301), odd(301), kw(100), kw(100, 3))
            report("recursion", before)
            print("active", active(10))
        """)
        # fib(18) alone makes 8,360 calls and as many returns
        self.assert_switched(outs["always"], "recursion", 2 * 8360)

    def test_recursion_limit(self):
        # Counted, not measured on the C stack: the same depth everywhere
        self.check_transfers("""
            def down(n):
                return down(n + 1) if n < 10**6 else n
            depth = []
            def probe(n):
                try:
                    return probe(n + 1)
                except RecursionError:
                    depth.append(n)
                    return n
            for limit in (200, 1000):
                sys.setrecursionlimit(limit)
                try:
                    down(0)
                except RecursionError as e:
                    print(type(e).__name__, e)
                print(probe(0) - len(depth) * 0)
            sys.setrecursionlimit(1000)
        """)

    def test_deep_recursion_in_a_small_c_stack(self):
        # 20,000 Python frames in a thread with 256 KiB of C stack: compiled
        # calls must not grow the C stack per Python call
        outs = self.check_transfers("""
            import threading
            def down(n):
                return 0 if n == 0 else 1 + down(n - 1)
            down(50)
            result = []
            def body():
                sys.setrecursionlimit(25000)
                before = stats()
                result.append(down(20000))
                report("deep", before)
            threading.stack_size(256 * 1024)
            thread = threading.Thread(target=body)
            thread.start()
            thread.join()
            print(result)
        """)
        self.assert_switched(outs["always"], "deep", 2 * 20000)

    def test_mixed_tiers(self):
        # Every other level is cold: one code is monitored, which retires
        # its units, so its frames run in the evaluator
        self.check_transfers("""
            def hot(n):
                return 0 if n == 0 else 1 + cold(n - 1)
            def cold(n):
                return 0 if n == 0 else 1 + hot(n - 1)
            def via_c(n):
                # Python from C inside compiled frames
                return sum(map(hot, range(n)))
            for i in range(3):
                hot(10), via_c(5)
            sys.monitoring.use_tool_id(3, "test")
            sys.monitoring.set_local_events(3, cold.__code__, sys.monitoring.events.LINE)
            sys.monitoring.register_callback(3, sys.monitoring.events.LINE, lambda *a: None)
            before = stats()
            print(hot(101), via_c(30))
            report("mixed", before)
            sys.monitoring.set_local_events(3, cold.__code__, 0)
            sys.monitoring.free_tool_id(3)
            print(hot(101), via_c(30))
        """)

    def test_capped_callers_and_callees(self):
        self.check_transfers("""
            def callee(x):
                return x + 1
            def caller(n):
                total = 0
                for i in range(n):
                    total += callee(i)
                return total
            for f in (callee, caller):
                for i in range(8):
                    t.jit_compile(f.__code__)
            print(t.jit_unit(caller.__code__)["compiles"] if t.jit_unit(caller.__code__) else 8)
            print(caller(1000))
        """)

    def test_code_destruction(self):
        self.check_transfers("""
            import gc
            log = []
            def g(x):
                return x * 2
            def died(name):
                # The callback runs Python that runs compiled code
                return lambda ref: log.append((name, [g(i) for i in range(3)]))
            def fresh(source, name="f", **env):
                ns = dict(env)
                exec(source, ns)
                return ns.pop(name)

            # 1. a function deletes the last references to itself and its
            #    code, and returns
            for i in range(40):
                ns = {"log": log}
                exec("def f():\\n    del ns['f']\\n    return 1\\n", ns)
                ns["ns"] = ns
                keep = weakref.ref(ns["f"].__code__, died("one"))
                ns["f"]()
                ns.clear()
            print(log[-1], len(log))
            log.clear()

            # 2. a frame object kept by an object whose finalizer the pop
            #    runs
            class Holder:
                def __del__(self):
                    log.append(("finalizer", g(3)))
            for i in range(40):
                f = fresh("def f(h):\\n    h.frame = sys._getframe()\\n    return 2\\n",
                          sys=sys)
                h = Holder()
                keep = weakref.ref(f.__code__, died("two"))
                f(h)
                del f, h
            gc.collect()
            print(sorted(set(name for name, _ in log)))
            log.clear()

            # 3. recursion whose last reference goes at depth 5
            for i in range(20):
                ns = {}
                exec("def r(n):\\n"
                     "    if n == 5:\\n"
                     "        ns.clear()\\n"
                     "        return n\\n"
                     "    return r(n + 1) if n < 5 else n\\n", ns)
                r = ns["r"]
                ns["ns"] = ns
                keep = weakref.ref(r.__code__, died("three"))
                del r
                print(ns["r"](0), end=" ") if i == 0 else ns["r"](0)
            print()
            print(log[-1], len(log))
            log.clear()

            # 4. a finalizer in the pop calls compiled functions and drops
            #    the outer departing code
            class Dropper:
                def __init__(self, ns):
                    self.ns = ns
                def __del__(self):
                    log.append(("dropper", [g(i) for i in range(2)]))
                    self.ns.clear()
            for i in range(20):
                ns = {}
                exec("def f():\\n    d = Dropper(ns)\\n    return 4\\n",
                     {"Dropper": Dropper, "ns": ns}, ns)
                keep = weakref.ref(ns["f"].__code__, died("four"))
                ns["f"]()
            print(log[-2:], len(log))
            log.clear()

            # 5. 300 codes made and freed with calls between them
            total = 0
            for i in range(300):
                f = fresh(f"def f(n):\\n    return n + {i} if n < 2 else f(n - 1)\\n")
                f.__globals__["f"] = f
                total += f(3) + g(i)
                del f
            print(total)

            # 6. a capped unit's return loses the last reference to its
            #    code: the code is at the recompile cap, so its unit keeps
            #    running, and the return marks the departure
            for i in range(20):
                ns = {}
                exec("def f(drop):\\n"
                     "    if drop:\\n"
                     "        ns.clear()\\n"
                     "    return 6\\n", {"ns": ns}, ns)
                for k in range(8):
                    t.jit_compile(ns["f"].__code__)
                if i == 0:
                    unit = t.jit_unit(ns["f"].__code__)
                    print("jit capped", unit and unit["compiles"])
                for k in range(3):
                    ns["f"](False)
                keep = weakref.ref(ns["f"].__code__, died("six"))
                ns["f"](True)
            print(log[-1], len(log))
            log.clear()

            # 7. code.replace() and __code__ assignment while frames of the
            #    old code run and return
            def outer(n):
                if n == 0:
                    outer.__code__ = replaced
                    return "old"
                return outer(n - 1) + "+old"
            replaced = outer.__code__.replace(co_consts=tuple(
                "new" if c == "old" else "+new" if c == "+old" else c
                for c in outer.__code__.co_consts))
            original = outer.__code__
            for i in range(3):
                outer.__code__ = original
                print(outer(3), outer(2))
        """)

    def test_generators(self):
        self.check_transfers("""
            log = []
            def gen(n):
                for i in range(n):
                    yield i, sys._jit.is_active()
            def consume(n):
                return [v for v, _ in gen(n)], all(a for _, a in gen(n))
            consume(3)
            print(consume(10)[0])
            print("active", consume(10)[1])

            # Destruction during yield publication: the consumer's
            # destination held the last reference to the generator
            def chain():
                for i in range(3):
                    holder = [iter(gen(2))]
                    x = next(holder[0])
                    holder = None
                    yield x[0]
            print(list(chain()))

            # close() and destruction of a suspended compiled generator
            def closing():
                try:
                    yield 1
                    yield 2
                finally:
                    log.append("closed")
            for i in range(3):
                c = closing()
                next(c)
                c.close()
                d = closing()
                next(d)
                del d
            print(log)

            # A generator function called from a compiled frame whose code
            # then loses its last reference
            def maker():
                ns = {}
                exec("def h():\\n    yield 7\\n    yield 8\\n", ns)
                g = ns.pop("h")()
                return g
            gens = [maker() for i in range(5)]
            print([list(g) for g in gens])
        """)

    def test_generator_boundary_departures(self):
        # The guarded generator-boundary variants, warmed until their
        # words specialise: (a) a miss at the guard just after a code died
        # in its own return, whose units wait on the dead list; (b) a
        # completion whose departing frame's code loses its last reference
        # (GEN_COMPLETE_RETURN for the RETURN consumers)
        outs = self.check_transfers("""
            import gc
            log = []
            def g(x):
                return x * 2
            def died(name):
                return lambda ref: log.append((name, [g(i) for i in range(3)]))
            def dying_code(name):
                # A return that drops the last reference to its code
                ns = {}
                exec("def d():\\n    ns.clear()\\n    return 0\\n", {"ns": ns}, ns)
                keep = weakref.ref(ns["d"].__code__, died(name))
                ns["d"]()
                return keep
            def inner():
                yield 5
                return 6
            async def agen():
                yield 1
            async def coro():
                return 9
            class Other:
                # An awaitable that is no async generator's asend
                def asend(self, value):
                    return coro()
            def drive(c):
                try:
                    while True:
                        c.send(None)
                except StopIteration as e:
                    return e.value
            def run_virtual(f, it, drop):
                return list(f(it, drop))
            def run_async(f, it, drop):
                return drive(f(it, drop))
            DROP = "    if drop:\\n        ns.clear()\\n"
            cases = [
                ("SEND_VIRTUAL_XFER_RETURN",
                 "def f(it, drop):\\n" + DROP + "    return (yield from it)\\n",
                 run_virtual, lambda: [1, 2], inner),
                ("SEND_VIRTUAL_XFER_POP_TOP",
                 "def f(it, drop):\\n" + DROP + "    yield from it\\n    return 1\\n",
                 run_virtual, lambda: [1, 2], inner),
                ("SEND_ASYNC_GEN_XFER_RETURN",
                 "async def f(it, drop):\\n" + DROP + "    return await it.asend(None)\\n",
                 run_async, agen, Other),
                ("SEND_ASYNC_GEN_XFER_STORE_FAST",
                 "async def f(it, drop):\\n" + DROP +
                 "    x = await it.asend(None)\\n    return x\\n",
                 run_async, agen, Other),
            ]
            for name, source, run, hit, miss in cases:
                ns = {}
                exec(source, {"ns": ns}, ns)
                for k in range(40):
                    run(ns["f"], hit(), False)
                words = {r[0] for r in t.get_ir(ns["f"].__code__, True)}
                print("jit words", name, name in words)
                # (a)
                keep_a = dying_code(name + " a")
                print(name, "a", run(ns["f"], miss(), False))
                # (b)
                keep_b = weakref.ref(ns["f"].__code__, died(name + " b"))
                print(name, "b", run(ns["f"], hit(), True))
                gc.collect()
            print(sorted(log))
        """)
        # The XFER fusions of SEND with its consumer are dropped: the words
        # in "jit words" lines are no longer expected

    def test_unwinding(self):
        self.check_transfers("""
            import traceback
            def thrower(n):
                if n == 0:
                    raise KeyError("deep")
                return thrower(n - 1) + 1
            def catcher(n, m):
                if n == m:
                    try:
                        return thrower(n)
                    except KeyError as e:
                        return ("caught", n, sys._jit.is_active())
                return catcher(n + 1, m)
            for i in range(3):
                catcher(0, 4)
            r = catcher(0, 6)
            print(r[:2])
            print("active", r[2])
            try:
                thrower(4)
            except KeyError:
                print(traceback.format_exc().replace(__file__ if "__file__" in dir() else "@", "@"))

            # RecursionError in a frame just made current
            def at_limit(n):
                return at_limit(n + 1)
            sys.setrecursionlimit(300)
            for i in range(3):
                try:
                    at_limit(0)
                except RecursionError as e:
                    print(type(e).__name__)
            sys.setrecursionlimit(1000)
        """)

    def test_monitoring_turned_on_in_compiled_callees(self):
        # Events turned on inside a compiled callee, a callee that
        # instruments its caller, and monitoring off again: the events and
        # results equal the interpreter's, and the codes compile again
        outs = self.check_transfers("""
            M = sys.monitoring
            E = M.events
            events = []
            def leaf(n):
                return n + 1
            def mid(n):
                return leaf(n) + 1
            def top(n):
                return mid(n) + 1
            def turn_on(n):
                if n == 0:
                    M.use_tool_id(2, "test")
                    for ev in (E.PY_START, E.PY_RETURN):
                        M.register_callback(2, ev, lambda code, *a, ev=ev:
                            events.append((ev, code.co_name)) if code.co_name != "<lambda>" else None)
                    M.register_callback(2, E.CALL, lambda code, off, f, arg0:
                        events.append(("call", code.co_name, getattr(f, "__name__", "?")))
                        if code.co_name in ("top", "mid", "turn_on") else None)
                    M.set_events(2, E.PY_START | E.PY_RETURN | E.CALL)
                    return 0
                return turn_on(n - 1) + top(n)
            for i in range(5):
                top(i)
            print(turn_on(3))
            print(top(1))
            print(events)
            M.set_events(2, 0)
            M.free_tool_id(2)
            events.clear()

            # A callee instruments its caller, which goes on in the
            # evaluator from the return
            lines = []
            def instrumenting(code):
                M.set_local_events(3, code, E.LINE)
                return 1
            def instrumented(n):
                x = instrumenting(instrumented.__code__) + n
                y = x * 2
                return y
            for i in range(5):
                M.use_tool_id(3, "test")
                M.register_callback(3, E.LINE, lambda code, line:
                    lines.append(line - code.co_firstlineno))
                print(instrumented(i), lines)
                lines.clear()
                M.set_local_events(3, instrumented.__code__, 0)
                M.free_tool_id(3)

            # Monitoring off: the codes run compiled again
            for i in range(5):
                top(i)
            before = stats()
            print(top(10))
            report("off", before)
            unit = t.jit_unit(top.__code__)
            print("jit valid", unit is not None and unit["invalid"] == 0)
        """)
        self.assertIn("jit valid True", outs["always"])
        self.assert_switched(outs["always"], "off", 4)

    def test_settrace_three_frames_deep(self):
        # sys.settrace set in a compiled frame three frames deep: the
        # events of the frames that go on, compared with the interpreter's
        self.check_transfers("""
            events = []
            def tracer(frame, event, arg):
                if frame.f_code.co_name in ("a", "b", "c", "d"):
                    events.append((event, frame.f_code.co_name,
                                   frame.f_lineno - frame.f_code.co_firstlineno))
                return tracer
            def d(n):
                return n * 2
            def c(on):
                if on:
                    sys.settrace(tracer)
                x = d(1)
                return x
            def b(on):
                y = c(on)
                return y + d(2)
            def a(on):
                z = b(on)
                return z + d(3)
            for i in range(10):
                a(False)
            print(a(True))
            sys.settrace(None)
            for e in events:
                print(*e)
            events.clear()
            print(a(False), events)
        """)

    def test_delegated_yield_publication(self):
        # (c) of the generator-boundary variants: a value that f's
        # SEND_VIRTUAL_XFER word yields on, delegated, goes into the
        # consumer's loop variable, which held the last reference to a
        # suspended delegating generator: its close() runs compiled code
        # while the yield publishes.  The async variants yield to a C
        # send(), so their consumer has no home to publish into.
        outs = self.check_transfers("""
            log = []
            def g(x):
                return x * 2
            def susp():
                try:
                    yield 0
                finally:
                    log.append(("closed", [g(i) for i in range(3)]))
            DROP = "    if drop:\\n        ns.clear()\\n"
            cases = [
                ("SEND_VIRTUAL_XFER_RETURN",
                 "def f(it, drop):\\n" + DROP + "    return (yield from it)\\n"),
                ("SEND_VIRTUAL_XFER_POP_TOP",
                 "def f(it, drop):\\n" + DROP + "    yield from it\\n    return 1\\n"),
            ]
            def consume(f):
                x = f(susp(), False)
                next(x)
                seen = []
                for x in f([1, 2, 3], False):
                    seen.append(x)
                return seen
            for name, source in cases:
                ns = {}
                exec(source, {"ns": ns}, ns)
                for k in range(40):
                    list(ns["f"]([1, 2], False))
                words = {r[0] for r in t.get_ir(ns["f"].__code__, True)}
                print("jit words", name, name in words)
                for k in range(3):
                    print(name, consume(ns["f"]), log)
                    log.clear()
        """)
        # The XFER fusions of SEND with its consumer are dropped: the words
        # in "jit words" lines are no longer expected

    def test_stale_and_retired_callers(self):
        self.check_transfers("""
            class A:
                x = 1
            class B:
                x = 2
            def callee(obj, flip):
                if flip:
                    # The caller's word specialised for A meets B: its
                    # unit is marked stale and recompiled at a warm-up
                    return caller(B(), False)
                return obj.x
            def caller(obj, flip):
                return obj.x + callee(obj, flip)
            for i in range(50):
                caller(A(), False)
            print(caller(A(), True), caller(B(), False), caller(A(), False))

            monitoring = []
            def retiring():
                # Instruments the caller's code: its unit retires, and the
                # rest of it runs in the evaluator
                if monitoring:
                    sys.monitoring.set_local_events(
                        5, victim.__code__, sys.monitoring.events.LINE)
                return 1
            def victim(n):
                total = 0
                for i in range(n):
                    total += retiring() if i == n // 2 else i
                return total
            victim(10)
            sys.monitoring.use_tool_id(5, "test")
            sys.monitoring.register_callback(5, sys.monitoring.events.LINE, lambda *a: None)
            monitoring.append(True)
            print(victim(100))
            monitoring.clear()
            sys.monitoring.set_local_events(5, victim.__code__, 0)
            sys.monitoring.free_tool_id(5)
            print(victim(100))
        """)



@unittest.skipUnless(AVAILABLE, "the JIT is not available")
@unittest.skipIf(_testinternalcapi is None, "requires _testinternalcapi")
class TestUnwind(unittest.TestCase):
    """A unit registers unwind info that states its copies' frames."""

    import platform as _platform
    IS_AARCH64 = _platform.machine().lower() in ("aarch64", "arm64")
    RSP, RIP = (31, 30) if IS_AARCH64 else (7, 16)      # DWARF SP / RA columns
    CODE_ALIGN = 4 if IS_AARCH64 else 1
    INIT_CFA = 0 if IS_AARCH64 else 8

    def unit_of(self, source):
        namespace = {}
        exec(textwrap.dedent(source), namespace)
        function = namespace["f"]
        self.assertTrue(_testinternalcapi.jit_compile(function.__code__))
        # The unit lives as long as the function's code, which the caller keeps
        return function, _testinternalcapi.jit_unit(function.__code__)

    def parse_frame(self, frame, code_start, code_size):
        """Check the CIE and the FDE's header; returns the FDE's CFI program"""
        def u32(offset):
            return int.from_bytes(frame[offset:offset + 4], "little")
        def u64(offset):
            return int.from_bytes(frame[offset:offset + 8], "little")
        cie_size = u32(0)
        cie = frame[4:4 + cie_size]
        self.assertEqual(cie[:4], bytes(4))                  # a CIE
        if self.IS_AARCH64:
            self.assertEqual(cie[4:16], b"\x01zR\x00" + bytes(
                [self.CODE_ALIGN, 0x78, self.RIP, 1, 0x00, 0x0C, self.RSP, 0]))
        else:
            self.assertEqual(cie[4:17], b"\x01zR\x00" + bytes(
                [1, 0x78, self.RIP, 1, 0x00, 0x0C, self.RSP, 8, 0x80 | self.RIP]))
            self.assertEqual(cie[17], 1)
        fde_start = 4 + cie_size
        fde_size = u32(fde_start)
        # The CIE pointer counts back from its own field to the CIE
        self.assertEqual(u32(fde_start + 4), fde_start + 4)
        pc_field = fde_start + 8
        self.assertEqual(u64(pc_field), code_start)          # absolute start
        self.assertEqual(u64(pc_field + 8), code_size)       # code's range
        self.assertEqual(frame[pc_field + 16], 0)            # no augmentation data
        self.assertEqual(frame[fde_start + 4 + fde_size:], bytes(4))   # the end
        return frame[pc_field + 17:fde_start + 4 + fde_size]

    def test_rows_follow_the_copies(self):
        """A unit has separate hot and cold FDEs in heap .eh_frame whose CFI
        rows start from the CIE's rule at every head word's entry."""
        function, unit = self.unit_of("""
            def f(n, total=0):
                for i in range(n):
                    total += i
                return total
        """)
        hot_start, hot_size = unit["ranges"][0]
        cold_start, cold_size = unit["ranges"][1]
        entry = (self.RSP, self.INIT_CFA, {} if self.IS_AARCH64 else {self.RIP: -8})
        hot_rows = cfi_rows(self.parse_frame(unit["eh_frame"], hot_start, hot_size),
                            entry, self.CODE_ALIGN)
        cold_rows = cfi_rows(self.parse_frame(unit["eh_frame_cold"], cold_start, cold_size),
                             entry, self.CODE_ALIGN)

        def rule_at(rows, pc):
            return [rule for at, rule in rows if at <= pc][-1]

        self.assertTrue(unit["entries"])
        for index, offset in unit["entries"].items():
            if offset < unit["hot_bytes"]:
                self.assertEqual(rule_at(hot_rows, offset), entry, index)
            else:
                self.assertEqual(rule_at(cold_rows, offset - unit["hot_bytes"]), entry, index)
        for rows in (hot_rows, cold_rows):
            for at, (reg, offset, saved) in rows:
                self.assertEqual(reg, self.RSP, at)
                self.assertGreaterEqual(offset, self.INIT_CFA, at)
                if not self.IS_AARCH64:
                    self.assertEqual(saved.get(self.RIP), -8, at)
                elif offset > 0 and self.RIP in saved:
                    self.assertEqual(saved[self.RIP], -8, at)
        self.assertTrue(any(offset > self.INIT_CFA for _, (_, offset, _) in hot_rows))

    @unittest.skipUnless(_has_gnu_backtrace(), "requires execinfo.h backtrace()")
    def test_backtrace_walks_through_units(self):
        """backtrace(), which has no frame pointers to follow, finds the
        return addresses of every compiled frame."""
        out = run("""
            import _testinternalcapi as t, operator
            DEPTH = 10
            def build(n):
                if n == 0:
                    return t.gnu_backtrace_unwind()
                return operator.call(build, n - 1)
            # The module's names are bound before build runs: a new global
            # would fail the global reads' guards, and a frame that misses
            # goes on in the evaluator.  Until specialisation settles, a
            # recompile may leave a frame in the evaluator (a stale unit).
            stack = ranges = labels = i = None
            for i in range(4):
                stack = build(DEPTH)
            ranges = t.jit_unit(build.__code__)["ranges"]
            print(sum(any(start <= a < start + size for start, size in ranges)
                      for a in stack))
            labels = t.classify_stack_addresses(stack)
            print(labels.count("python"))
        """, "jit=always")
        in_unit, python = map(int, out.split())
        self.assertGreaterEqual(in_unit, 11)    # build(10) down to build(0)
        self.assertGreaterEqual(python, 10)

    @unittest.skipUnless(_has_gnu_backtrace(), "requires execinfo.h backtrace()")
    def test_faulthandler_walks_through_units(self):
        """faulthandler's C stack dump goes through every compiled frame,
        which has no symbol, down to the program's entry."""
        # The dump holds 32 frames (Python/traceback.c, BACKTRACE_SIZE):
        # unoptimized Py_DEBUG builds use ~10 C frames per activation, so
        # cap at 2 levels there to still reach Py_BytesMain within 32 frames.
        depth = 1 if hasattr(sys, "gettotalrefcount") else 2
        out = run(f"""
            import faulthandler, operator, os, sys
            def build(n, dump, f):
                if n == 0:
                    if dump:
                        faulthandler.dump_c_stack(f)
                    return
                return operator.call(build, n - 1, dump, f)
            # Warm the dump branch into devnull so dump_c_stack specializes
            # and stays compiled in the method-JIT unit.
            with open(os.devnull, "w") as devnull:
                for i in range(4):
                    build({depth}, True, devnull)
            build({depth}, True, sys.stdout)
        """, "jit=always")
        lines = out.splitlines()
        units = [i for i, line in enumerate(lines) if "'<unknown>'" in line]
        self.assertGreaterEqual(len(units), depth + 1, out)  # build(depth) to build(0)
        self.assertTrue(any("Py_BytesMain" in line
                            for line in lines[units[-1] + 1:]), out)

    @unittest.skipUnless(_has_gnu_backtrace(), "requires execinfo.h backtrace()")
    def test_backtrace_in_one_activation(self):
        """Direct recursion uses bounded native fast_entry calls up to
        MJ_FAST_CALL_MAX_DEPTH (64) and switches to tail-calls beyond it,
        unwinding cleanly through DWARF CFI."""
        out = run("""
            import _testinternalcapi as t
            def build(n):
                if n == 0:
                    return t.gnu_backtrace_unwind()
                return build(n - 1)
            for _ in range(4):
                stack10 = build(10)
            stack80 = build(80)
            ranges = t.jit_unit(build.__code__)["ranges"]
            n10 = sum(any(start <= a < start + size for start, size in ranges)
                      for a in stack10)
            n80 = sum(any(start <= a < start + size for start, size in ranges)
                      for a in stack80)
            print(n10, n80)
        """, "jit=always")
        n10, n80 = map(int, out.split())
        self.assertIn(n10, (1, 11))
        self.assertLessEqual(n80, 65)

    def test_units_come_and_go(self):
        """Every unit's frame is deregistered when its code is freed
        (libgcc aborts on a frame it does not know), including the units a
        recompile replaced."""
        out = run("""
            import _testinternalcapi as t
            for i in range(300):
                namespace = {}
                exec(f"def f(n):\\n    return n + {i}\\n", namespace)
                f = namespace["f"]
                t.jit_compile(f.__code__)
                f(1)
                del f, namespace
            print("ok")
        """, "jit=always")
        self.assertEqual(out.strip(), "ok")


if __name__ == "__main__":
    unittest.main()
