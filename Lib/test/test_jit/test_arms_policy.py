import unittest
from test.test_jit._support import *
from test.test_jit._support import _testinternalcapi, _has_gnu_backtrace



@unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
class TestCompiledArms(JitTestCase):
    """Words of arms that miss, release and specialise, compiled by copying
    their stencils: a hit, a miss to the family's generic arm and the
    generic arm itself give the interpreter's results, exceptions, slots and
    counts, and a finalizer that a release runs sees its events from the
    next word on."""

    def test_resume_check_arm_and_generic(self):
        # RESUME's words are copies of the Resume.Poll stencil.  A pending
        # signal, or monitoring turned on between calls, misses to the
        # generic RESUME arm, which polls or instruments (and retires the
        # unit).  A frame with cells reaches its RESUME inside the unit,
        # after the words that make the cells.
        self.check_same("""
            import signal, sys
            hits = []
            signal.signal(signal.SIGUSR1, lambda *a: hits.append("signal"))
            def cells(a):
                def g():
                    return a
                return g() + 1
            def plain(a):
                return a + 1
            def calls(n):
                return [cells(i) + plain(i) for i in range(n)]
            for i in range(20):
                calls(3)
            print(calls(5))
            # Pending at the next check: an entry's RESUME_CHECK misses and
            # the generic polls, which runs the handler
            signal.raise_signal(signal.SIGUSR1)
            print(calls(2), hits)
            seen = []
            sys.monitoring.use_tool_id(3, "test")
            sys.monitoring.register_callback(
                3, sys.monitoring.events.PY_START,
                lambda code, offset: seen.append(code.co_name))
            sys.monitoring.set_events(3, sys.monitoring.events.PY_START)
            print(calls(2), seen)
            sys.monitoring.set_events(3, 0)
            sys.monitoring.free_tool_id(3)
            print(calls(2))
        """)

    def test_unpack_arms_and_generic(self):
        # Lists, tuples, other iterables, length failures and non-iterables
        # at one site: the list and tuple arms, their misses to the generic
        # arm, and the generic's raise
        self.check_same("""
            import sys
            def f(seqs):
                out = []
                for s in seqs:
                    try:
                        a, b = s
                        out.append((a, b))
                    except (ValueError, TypeError) as e:
                        out.append(type(e).__name__ + ": " + str(e))
                return out
            seqs = [[1, 2], (3, 4), [5, 6, 7], (8,), "xy", iter([9, 10]),
                    {11: 0, 12: 0}, 13, None, [14], ([15], (16,))]
            for i in range(30):
                f(seqs[:2] * 5)
            print(f(seqs))
            print(f(seqs[::-1]))
        """)

    def test_list_slice_misses_to_a_frame_entering_generic(self):
        # GetItem.Generic can enter a __getitem__ frame: a word adapted to
        # GetItem.ListSlice runs ListSlice, whose miss on a str, a tuple or a
        # class with __getitem__ goes on in the generic arm
        self.check_same("""
            class G:
                def __getitem__(self, k):
                    return ("G", k.step)
            def rev(xs):
                return xs[::-1]
            out = []
            for i in range(50):
                out.append(rev([i, 1, 2]))
            print(out[-1])
            for xs in ([1, 2], "abc", (3, 4), G(), b"xy"):
                print(rev(xs))
            for i in range(20):
                for xs in ([1, 2], "abc", G()):
                    out.append(rev(xs))
            print(out[-6:])
        """)

    def test_unpack_into_locals_and_temporaries(self):
        # The elements go to locals (the direct form) or to temporaries; the
        # destination aliases the sequence's own local; the counts of the
        # elements are the interpreter's
        self.check_same("""
            import sys
            class O: pass
            x, y = O(), O()
            def f(n, l, t):
                for i in range(n):
                    a, b, c = l
                    k, m = t
                    t = (k, m)
                    t, m = t, t
                    d = {}
                    e = [a, c]
                    d["p"], d["q"] = e
                return a, b, c, k, m, sorted(d.items(), key=str)
            for i in range(5):
                r = f(10, [x, y, 3], (x, [y]))
            print([type(v).__name__ for v in r[:5]])
            del r
            print(sys.getrefcount(x), sys.getrefcount(y))
        """)

    def test_unpack_element_finalizers(self):
        # Displaced locals die in the unpack, in the interpreter's order
        self.check_same("""
            order = []
            class D:
                def __init__(self, n): self.n = n
                def __del__(self): order.append(self.n)
            def f(n):
                a = b = None
                for i in range(n):
                    seq = [D(2 * i), D(2 * i + 1)]
                    a, b = seq
                return a.n, b.n
            for i in range(4):
                order.clear()
                r = f(5)
            print(r, order)
        """)

    def test_binary_op_arms_and_generic(self):
        # The add arms, their misses to BINARY_OP's generic arm (the
        # operation from the word's entry: + and +=), overflow, and the
        # generic arm's results and raises for other operations
        self.check_same("""
            class V:
                def __init__(self, v): self.v = v
                def __add__(self, o): return V(self.v + getattr(o, "v", o))
                def __repr__(self): return f"V({self.v})"
            def f(pairs):
                out = []
                for a, b in pairs:
                    try:
                        x = a + b
                        a += b
                        out.append((x, a, a * 2, a - b if not isinstance(a, str) else a))
                    except TypeError as e:
                        out.append(str(e))
                return out
            ints = [(i, i * 3) for i in range(10)]
            mixed = ints + [(2**62, 2**62), (1.5, 2), (2.5, 0.5), ("a", "b"),
                            (V(1), 2), (1, "x"), (None, 1), (-2**62, -2**62)]
            for i in range(30):
                f(ints)
            print(f(mixed))
            print(f(ints))
        """)

    def test_monitoring_enabled_by_a_finalizer(self):
        # A __del__ turns LINE events on: run by the generic unpack arm's
        # release of its iterable, by the close of a local that an unpack's
        # store displaces, and by an add's displaced local.  The compiled
        # code leaves at the next word and the events are the interpreter's
        # from there.
        self.check_same("""
            import sys
            mon = sys.monitoring
            E = mon.events
            TOOL = 3
            events = []
            mon.use_tool_id(TOOL, "test")
            mon.register_callback(TOOL, E.LINE,
                lambda code, line: events.append((code.co_name, line)))
            class D:
                def __del__(self):
                    mon.set_events(TOOL, E.LINE)
            class It:
                def __init__(self, die): self.die = die
                def __iter__(self): return iter((1, 2))
                def __del__(self):
                    if self.die:
                        mon.set_events(TOOL, E.LINE)
            def generic(n, at):
                s = 0
                for i in range(n):
                    a, b = It(i == at)
                    s += a + b
                return s
            def unpack(n, at):
                s = 0
                a = None
                for i in range(n):
                    if i == at:
                        a = D()
                    seq = [i, 1]
                    a, b = seq
                    s += a
                return s
            def add(n, at):
                s = 0
                x = None
                for i in range(n):
                    if i == at:
                        x = D()
                    x = i + 1
                    s += x
                return s
            for f in (generic, unpack, add):
                for i in range(5):
                    f(6, -1)
                events.clear()
                r = f(6, 2)
                mon.set_events(TOOL, 0)
                print(f.__name__, r, events)
        """)

    def test_settrace_enabled_by_a_finalizer(self):
        # The same with sys.settrace, from a displaced local's close and from
        # the release of an unpacked iterable (the generic arm).  The
        # finalizer also traces the running frame, whose next line events
        # then show where compiled code left.
        self.check_same("""
            import sys
            events = []
            def tracer(frame, event, arg):
                events.append((frame.f_code.co_name, event, frame.f_lineno))
                return tracer
            def trace_caller():
                sys.settrace(tracer)
                sys._getframe(2).f_trace = tracer
            class D:
                def __del__(self):
                    trace_caller()
            class It:
                def __init__(self, die): self.die = die
                def __iter__(self): return iter((1, 2))
                def __del__(self):
                    if self.die:
                        trace_caller()
            def unpack(n, at):
                s = 0
                a = None
                for i in range(n):
                    if i == at:
                        a = D()
                    seq = (i, 1)
                    a, b = seq
                    s += a
                return s
            def generic(n, at):
                s = 0
                for i in range(n):
                    a, b = It(i == at)
                    s += a + b
                return s
            def add(n, at):
                s = 0
                x = None
                for i in range(n):
                    if i == at:
                        x = D()
                    x = i + 1
                    s += x
                return s
            for f in (unpack, generic, add):
                for i in range(5):
                    f(6, -1)
                events.clear()
                r = f(6, 2)
                sys.settrace(None)
                print(f.__name__, r, events)
        """)

    def test_specialization_reruns_the_word(self):
        # The generic arm specializes its word inside the unit (AGAIN): the
        # word runs again through the generic arm with the right result,
        # the unit is marked stale and recompiles at the next warm-up event,
        # and the second compile plans the specialized arm
        out = run("""
            import _testinternalcapi as t
            def f(n, l):
                s = 0
                for i in range(n):
                    a, b = l
                    s += a * b
                return s
            print(f(200, [3, 4]))
            names = [w[0] for w in t.get_ir(f.__code__, True)]
            print([n for n in names if n.startswith("Unpack.")])
            u = t.jit_unit(f.__code__)
            print(u["compiles"], u["invalid"])
            print(f(3, [5, 6]), t.jit_unit(f.__code__)["compiles"])
        """, "jit=always")
        lines = out.splitlines()
        self.assertEqual(lines[0], str(200 * 12))
        self.assertEqual(lines[1], "['Unpack.List']")
        # The rewrites recompiled the code within the call (words that run
        # once per call, such as the call of range, specialize later)
        compiles, invalid = map(int, lines[2].split())
        self.assertGreaterEqual(compiles, 2)
        self.assertLess(compiles, 8)
        self.assertEqual(invalid, 0)
        self.assertEqual(lines[3].split()[0], "90")

    def test_misses_do_not_mark_unchanged_words(self):
        # A guard miss whose generic run leaves the word as it is makes the
        # unit stale once, for the recompile that gives the word its miss
        # copy (_PyJIT_MAX_MISS_RECOMPILES); once the words settle, misses
        # mark nothing
        out = run("""
            import _testinternalcapi as t
            def f(n, l):
                s = 0
                for i in range(n):
                    a, b = l[i % 2]
                    s += a + b
                return s
            seqs = [[1, 2], [3, 4]]
            for i in range(10):
                f(20, seqs)
            mixed = [(1, 2), [3, 4]]
            print(f(20, mixed))
            u = t.jit_unit(f.__code__)
            print(u["miss_recompiles"], u["miss_copies"] > 0)
            for i in range(10):
                f(20, mixed)
            settled = t.jit_unit(f.__code__)["compiles"]
            for i in range(10):
                f(20, mixed)
            u = t.jit_unit(f.__code__)
            print(u["compiles"] == settled, u["invalid"], u["miss_recompiles"])
        """, "jit=always")
        lines = out.splitlines()
        self.assertEqual(lines[0], str(10 * 3 + 10 * 7))
        self.assertEqual(lines[1], "1 True")
        self.assertEqual(lines[2], "True 0 1")

    def test_capped_units_are_not_marked(self):
        # A unit compiled at the recompile cap carries no mark: a plan change
        # leaves it valid, and the code compiles no more
        out = run("""
            import _testinternalcapi as t
            def f(n, l):
                s = 0
                for i in range(n):
                    a, b = l
                    s += a * b
                return s
            f(1, [1, 2])
            for i in range(8):
                t.jit_compile(f.__code__)
            print(t.jit_unit(f.__code__)["compiles"])
            print(f(200, [3, 4]))
            names = [w[0] for w in t.get_ir(f.__code__, True)]
            print([n for n in names if n.startswith("Unpack.")])
            u = t.jit_unit(f.__code__)
            print(u["compiles"], u["invalid"])
        """, "jit=always")
        lines = out.splitlines()
        self.assertGreaterEqual(int(lines[0]), 8)
        self.assertEqual(lines[1], str(200 * 12))
        self.assertEqual(lines[2], "['Unpack.List']")
        compiles, invalid = map(int, lines[3].split())
        self.assertEqual(compiles, int(lines[0]))
        self.assertEqual(invalid, 0)



class TestCompilePolicy(JitTestCase):
    """What and when the default mode (on) compiles (Python/jit.c): a word
    that has not run compiles as a stub, a site that flips back goes
    generic, and recompiles back off."""

    def test_a_word_that_missed_misses_to_a_generic_copy(self):
        # The float at the end misses TestBranch.Int and BranchTruth.Int.
        # A compile after that gives each word a cold generic fallback in
        # the M8 unit: the frame stays in compiled code, and no miss leaves
        # for the evaluator.
        src = """
            import sys, _testinternalcapi as t
            def f(xs):
                c = 0
                for x in xs:
                    if x == 1:
                        c += 1
                    if x:
                        c += 2
                return c
            ints = list(range(50))
            for _ in range(10):
                f(ints)
            if sys._jit.is_enabled():
                t.jit_compile(f.__code__)
                before = t.jit_unit(f.__code__)["miss_copies"]
            print(f(ints + [1.5]))
            if sys._jit.is_enabled():
                t.jit_compile(f.__code__)
                after = t.jit_unit(f.__code__)["miss_copies"]
                misses = t.jit_stats()["exits"]["miss"]
            print([f(ints + [1.5]) for _ in range(5)])
            if sys._jit.is_enabled():
                print(before, after, t.jit_stats()["exits"]["miss"] - misses)
        """
        expected = run(src, "jit=off", env={"PYTHON_TRACE": "off"})
        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                out = run(src, f"jit={mode}", env={"PYTHON_TRACE": "off"}).splitlines()
                self.assertEqual(out[:2], expected.splitlines())
                self.assertEqual(out[2], "0 2 0")

    def test_a_word_that_starts_missing_recompiles_once(self):
        # g compiles while every item is an int, so its BranchTruth.Int has
        # no generic fallback.  A string then misses in compiled code without
        # changing the word's arm: the first such miss asks for one
        # recompile (its own cap, apart from the deopts), which gives the
        # word its generic fallback, after which no miss leaves for the
        # evaluator.
        src = """
            import sys, _testinternalcapi as t
            t.set_jit_warmup(4)
            def g(xs):
                c = 0
                for x in xs:
                    if x:
                        c += 1
                return c
            a = [1] * 100
            for _ in range(10):
                g(a)
            mixed = a[:49] + ["x"] + a[:50]
            print([g(mixed) for _ in range(40)][-1])
            if sys._jit.is_enabled():
                misses = t.jit_stats()["exits"]["miss"]
            print(sum(g(mixed) for _ in range(10)))
            if sys._jit.is_enabled():
                u = t.jit_unit(g.__code__)
                print(u["miss_copies"] > 0, u["miss_recompiles"], u["deopts"],
                      t.jit_stats()["exits"]["miss"] - misses)
        """
        expected = run(src, "jit=off", env={"PYTHON_TRACE": "off"})
        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                out = run(src, f"jit={mode}", env={"PYTHON_TRACE": "off"}).splitlines()
                self.assertEqual(out[:2], expected.splitlines())
                self.assertEqual(out[2], "True 1 0 0")

    def test_a_site_that_flips_back_goes_generic(self):
        # Tuple, list, tuple: the site would go back to the arm it held
        # before, so it takes the generic arm and keeps it, in the
        # interpreter and under the JIT
        src = """
            import _testinternalcapi as t
            t.set_jit_warmup(4)
            def g(seqs):
                s = 0
                for x in seqs:
                    a, b = x
                    s += a + b
                return s
            def unpack_arm():
                return [w[0] for w in t.get_ir(g.__code__, True)
                        if w[0].startswith("Unpack.")]
            arms = []
            for k in range(8):
                print(g([(1, 2)] * 100 if k % 2 == 0 else [[1, 2]] * 100))
                arms.append(unpack_arm()[0])
            print(arms[:3])
            print(set(arms[3:]))
        """
        out = self.check_same(src, modes=("on", "always"))
        lines = out.splitlines()
        self.assertEqual(lines[-2], "['Unpack.Tuple', 'Unpack.List', 'Unpack.Generic']")
        self.assertEqual(lines[-1], "{'Unpack.Generic'}")
        out = run(src + """
            u = t.jit_unit(g.__code__)
            print([a for a, how in u["plans"].values() if a.startswith("Unpack.")],
                  u["deopts"], u["invalid"])
        """, "jit=on")
        # Tuple to list deoptimises once; the move to the generic arm is the
        # word's last and is not counted
        self.assertEqual(out.splitlines()[-1], "['Unpack.Generic'] 1 0")

    def test_words_going_generic_do_not_use_the_deopts(self):
        # Four words flip one after another, each deoptimising once: past
        # the two deopts a code has, the third and fourth stay diverted
        # until they go generic, a final move whose recompile is free, so
        # the last unit reflects all four generic arms and diverts none
        out = run("""
            import _testinternalcapi as t
            t.set_jit_warmup(4)
            def g(xs, ys, zs, ws):
                s = 0
                for i in range(len(xs)):
                    a, b = xs[i]
                    c, d = ys[i]
                    e, f = zs[i]
                    h, j = ws[i]
                    s += a + d + e + j
                return s
            T, L = [(1, 2)] * 50, [[1, 2]] * 50
            for _ in range(8):
                g(T, T, T, T)
            for k in range(4):
                for seq in (L, T):
                    args = [T] * 4
                    args[k] = seq
                    for _ in range(8):
                        g(*args)
            u = t.jit_unit(g.__code__)
            print(sorted((a, how) for a, how in u["plans"].values()
                         if a.startswith("Unpack.")), u["invalid"])
        """, "jit=on", env={"PYTHON_TRACE": "off"})
        self.assertEqual(out.splitlines()[-1],
                         str([("Unpack.Generic", "compiled")] * 4) + " 0")

    def test_words_going_polymorphic_do_not_use_the_deopts(self):
        # Three attribute reads go from one shape to two, one after
        # another: each move to the poly arm is up the lattice and free, so
        # the last unit compiles the three poly arms and diverts none
        out = run("""
            import _testinternalcapi as t
            t.set_jit_warmup(4)
            class A:
                def __init__(self): self.x = 1
            class B:
                def __init__(self): self.y = 0; self.x = 2
            def g(xs, ys, zs):
                s = 0
                for i in range(len(xs)):
                    s += xs[i].x
                    s += ys[i].x
                    s += zs[i].x
                return s
            a, b = [A()] * 50, [B()] * 50
            for _ in range(8):
                g(a, a, a)
            for k in range(3):
                args = [a] * 3
                args[k] = b
                for _ in range(8):
                    g(*args)
            u = t.jit_unit(g.__code__)
            print(sorted((a, how) for a, how in u["plans"].values()
                         if a.startswith("GetAttr.")), u["deopts"], u["invalid"])
        """, "jit=on")
        self.assertEqual(out.splitlines()[-1],
                         str([("GetAttr.PolyShape", "compiled")] * 3) + " 0 0")

    def test_call_mono_to_poly_does_not_count_deopt(self):
        # A call site moving from Call.Exact (FB_MONO) to Call.BoundExact
        # records its second observation (FB_POLY) BEFORE set_opcode() notifies
        # _PyJit_MarkWordChanged(), so the forward lattice transition does not
        # falsely increment jit_deopts.
        out = run("""
            import _testinternalcapi as t
            t.set_jit_warmup(4)
            def plain(x):
                return x + 1
            class C:
                def meth(self, x):
                    return x + 2
            bound = C().meth
            def g(fn, n):
                s = 0
                for i in range(n):
                    s += fn(i)
                return s
            for _ in range(8):
                g(plain, 60)
            for _ in range(8):
                g(bound, 60)
            u = t.jit_unit(g.__code__)
            print(u["deopts"], u["invalid"])
        """, "jit=on", env={"PYTHON_TRACE": "off"})
        self.assertEqual(out.splitlines()[-1], "0 0")

    def test_recompiles_back_off(self):
        # A word that leaves its specialised arm makes the unit stale; the
        # code recompiles once it has earned another warm-up.  The first
        # word's miss asked for that recompile (its own cap), so the deopts
        # answer the next two words, and after those the code runs on with
        # the fourth word diverted
        out = run("""
            import _testinternalcapi as t
            t.set_jit_warmup(4)
            def f(n, l1, l2, l3, l4):
                s = 0
                for i in range(n):
                    a, b = l1
                    c, d = l2
                    e, g = l3
                    h, j = l4
                    s += a + c + e + h
                return s
            T, L = (1, 2), [1, 2]
            for i in range(10):
                f(100, T, T, T, T)
            u = t.jit_unit(f.__code__)
            print(u["deopts"], u["invalid"])
            # One word changes: stale, and not recompiled within fewer events
            # than the warm-up
            t.set_jit_warmup(100)
            f(60, L, T, T, T)
            u = t.jit_unit(f.__code__)
            print(u["deopts"], u["miss_recompiles"], u["published"])
            compiles = u["compiles"]
            f(1, L, T, T, T)
            print(t.jit_unit(f.__code__)["compiles"] == compiles)
            for i in range(10):
                f(100, L, T, T, T)
            u = t.jit_unit(f.__code__)
            print(u["compiles"] > compiles, u["invalid"], u["published"])
            for i in range(10):
                f(100, L, L, T, T)
            for i in range(10):
                f(100, L, L, L, T)
            for i in range(10):
                f(100, L, L, L, L)
            u = t.jit_unit(f.__code__)
            print(u["deopts"], u["invalid"], u["diverted"] > 0)
            print(f(10, L, L, L, L))
        """, "jit=on")
        lines = out.splitlines()
        self.assertEqual(lines[0], "0 0")
        self.assertEqual(lines[1], "0 1 False")
        self.assertEqual(lines[2], "True")
        self.assertEqual(lines[3], "True 0 True")
        self.assertEqual(lines[4], "2 0 True")
        self.assertEqual(lines[5], "40")

    def test_a_construction_returns_into_compiled_code(self):
        # An object built in compiled code: __init__ returns into the
        # completion word and from it into the caller's copy, with no
        # switch to code without entries
        out = run("""
            import _testinternalcapi as t
            class P:
                def __init__(self, x):
                    self.x = x
            def build(n):
                s = 0
                for i in range(n):
                    s += P(i).x
                return s
            build(100)
            before = t.jit_stats()["exits"]["switch"]
            print(build(1000))
            print(t.jit_stats()["exits"]["switch"] - before < 10)
        """, "jit=always")
        self.assertEqual(out.splitlines(), [str(sum(range(1000))), "True"])

    def test_tail_closes_stay_in_the_unit(self):
        # A copy whose publish drops the last reference to the old value
        # closes it by a call and goes on to the next copy: a finalizer
        # runs, in order, and no close leaves for the evaluator
        out = run("""
            import _testinternalcapi as t
            log = []
            class D:
                def __init__(self, k): self.k = k
                def __add__(self, other): return D(self.k + other.k)
                def __del__(self): log.append(self.k)
            def f(n, a, b):
                x = None
                for i in range(n):
                    x = a + b
                return x
            f(50, "x", "y")
            f(50, "x", "y")
            before = t.jit_stats()["exits"]
            res = f(1000, "x", "y")
            after = t.jit_stats()["exits"]
            delta = sum(after[k] - before[k] for k in after if k != "rejoin")
            print(res)
            print(delta < 10)
            print(f(10, D(5), D(2)).k, log.count(7))
        """, "jit=always")
        self.assertEqual(out.splitlines(), ["xy", "True", "7 10"])



@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestJitPolicy(unittest.TestCase):
    def test_import_defers_jit_until_post_import_use(self):
        out = run("""
            import importlib, os, sys, tempfile, _testinternalcapi as t
            with tempfile.TemporaryDirectory() as td:
                path = os.path.join(td, "_jit_policy_mod.py")
                with open(path, "w") as f:
                    f.write(
                        "import _testinternalcapi as t\\n"
                        "def helper(x):\\n"
                        "    return x + 1\\n"
                        "acc = 0\\n"
                        "for i in range(1100):\\n"
                        "    acc += helper(i)\\n"
                        "COMPILED_DURING_IMPORT = t.jit_unit(helper.__code__) is not None\\n"
                    )
                sys.path.insert(0, td)
                try:
                    mod = __import__("_jit_policy_mod")
                    after_import = t.jit_unit(mod.helper.__code__) is not None
                    # A single post-import call must not surprise-compile from
                    # import-only heat; actual post-import warmup compiles it.
                    res = mod.helper(41)
                    after_one = t.jit_unit(mod.helper.__code__) is not None
                    for i in range(15000):
                        mod.helper(i)
                    after_hot = t.jit_unit(mod.helper.__code__) is not None
                    print(mod.COMPILED_DURING_IMPORT, after_import, after_one,
                          after_hot, res)
                finally:
                    sys.path.remove(td)
        """, "jit=on")
        self.assertEqual(out.split(), ["False", "False", "False", "True", "42"])

    def test_import_compiles_under_jit_always(self):
        out = run("""
            import importlib, os, sys, tempfile, _testinternalcapi as t
            with tempfile.TemporaryDirectory() as td:
                path = os.path.join(td, "_jit_policy_always.py")
                with open(path, "w") as f:
                    f.write(
                        "import _testinternalcapi as t\\n"
                        "def helper(x):\\n"
                        "    return x + 1\\n"
                        "helper(1)\\n"
                        "helper(2)\\n"
                        "COMPILED_DURING_IMPORT = t.jit_unit(helper.__code__) is not None\\n"
                    )
                sys.path.insert(0, td)
                try:
                    mod = importlib.import_module("_jit_policy_always")
                    print(mod.COMPILED_DURING_IMPORT)
                finally:
                    sys.path.remove(td)
        """, "jit=always")
        self.assertEqual(out.strip(), "True")

    def test_module_fast_lowering_and_hot_top_level_loop(self):
        out = run("""
            ns = {}
            exec(
                "s = 0\\n"
                "for i in range(6000):\\n"
                "    s += i\\n"
                "RESULT = s\\n",
                ns,
            )
            print(ns["RESULT"])
        """, "jit=on")
        self.assertEqual(out.strip(), str(sum(range(6000))))

    @unittest.skipIf(_testinternalcapi is None, "needs _testinternalcapi")
    def test_inlined_len_deque_and_hot_except_no_materialize_miss(self):
        out = run("""
            import collections, sys, _testinternalcapi as t

            class QueueLike:
                def __init__(self, seq):
                    self._q = seq
                    self._max = 4
                def qsize(self):
                    return len(self._q)
                def full(self):
                    if self._max <= 0:
                        return False
                    return self.qsize() >= self._max
                def check(self):
                    return self.full()

            dq = collections.deque([1, 2])
            dq.append(3)
            q_dq = QueueLike(dq)
            for _ in range(2500):
                assert q_dq.check() is False
            misses_after_dq = t.jit_stats()["exits"]["miss"]

            # Also verify bytes, bytearray, and custom __len__ frame visibility
            q_b = QueueLike(b"abcd")
            q_ba = QueueLike(bytearray(b"ab"))
            assert q_b.check() is True
            assert q_ba.check() is False

            seen_caller = []
            class CustomSeq:
                def __len__(self):
                    seen_caller.append(sys._getframe(1).f_code.co_name)
                    return 5
            q_custom = QueueLike(CustomSeq())
            assert q_custom.check() is True
            assert seen_caller == ["qsize"]

            # Hot try/except callee (Jinja2 Environment.getattr pattern):
            # must not trigger materialize_one_frame misses and must preserve
            # exception traceback frame semantics.
            def get_or_item(obj, attr):
                try:
                    return getattr(obj, attr)
                except AttributeError as e:
                    assert e.__traceback__.tb_frame.f_code.co_name == "get_or_item"
                return obj[attr]

            def render_loop(items):
                acc = 0
                for d in items:
                    acc += get_or_item(d, "v")
                return acc

            items = [{"v": i} for i in range(20)]
            for _ in range(150):
                assert render_loop(items) == 190
            misses_before_hot = t.jit_stats()["exits"]["miss"]
            for _ in range(100):
                assert render_loop(items) == 190
            misses_after_hot = t.jit_stats()["exits"]["miss"]
            print(misses_after_dq, misses_after_hot - misses_before_hot)
        """, "jit=on")
        self.assertEqual(out.split(), ["0", "0"])


if __name__ == "__main__":
    unittest.main()
