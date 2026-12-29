"""The trace manager (Python/trace_manager.c): the backedge counter in the
baseline's Jump.Warm copy, the trace table and its policy, linking and
unlinking, and reclamation.

Recording is the recorder's (Python/trace_record.c): a loop that the counter
starts is recorded for real, and its closed log is compiled
(Python/trace_loop.c) and installed, or refused with the cause
"refused".  The traces that these tests link are compiled by the backend
(trace_compile): one that exits to the loop header at once, so that the
loop goes on as it would without it, and its exits count the entries.

Each case runs a script in a subprocess and checks what it prints."""

import ast
import sys
import textwrap
import unittest
from test import support
from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None
INT_MAX = 2**31 - 1

# The states of an entry (_PyTraceState) and the causes of an unlink
COUNTING, RECORDING, COMPILED, BLACKLISTED = range(4)
ROOT_DEAD, INLINED_OBSERVED, SUPERSEDED, EXITS = range(4)
# The retirements after which the thrash rule blacklists a loop
# (_PyTRACE_MAX_RETIREMENTS)
MAX_RETIREMENTS = 2
# The causes of an abort (_PyTraceStatus) that these tests use
RETURN, OBSERVED, DECLINED = 2, 5, 11
# The aborts in a row at a return that blacklist a loop in the default mode
# (_PyTRACE_MAX_RETURN_ABORTS)
MAX_RETURN_ABORTS = 2
# The aborts that blacklist a loop (_PyTRACE_MAX_ABORTS)
MAX_ABORTS = 4

PRELUDE = """
    import _testinternalcapi as t

    # A while loop, whose words keep their arms (a call to range()
    # re-specialises from time to time, which makes the unit stale)
    def loop(n):
        s = 0
        i = 0
        while i < n:
            s += i
            i += 1
        return s

    # The same loop with a word whose arm has no traceable template
    # (CellDelete.Unbind): the log compiler refuses its closed logs, each an
    # abort
    def refused(n):
        s = 0
        i = 0
        cell = 0
        def _keep():
            return cell
        while i < n:
            cell = i
            s += i
            del cell
            i += 1
        return s

    def entry(fn=loop):
        # the one backedge of fn: (word, state, aborts, threshold, linked,
        # has_trace, count)
        (e,) = t.trace_entries(fn.__code__)
        return e

    def hot(n):
        # run loop(n) and check the result
        assert loop(n) == n * (n - 1) // 2

    def cold(n):
        assert refused(n) == n * (n - 1) // 2

    def prepare(threshold, fn=loop, call=hot):
        # Warm fn up until its unit is steady (the first compiles follow
        # the specialisation of its words), then stop recompiles, which
        # would re-arm the counter, and arm the backedge's counter.  The
        # installed traces grow no side traces (test_trace_side's topic).
        t.trace_configure(10**6, 0)
        steady = last = 0
        for i in range(2000):
            call((100, 49, 1, 10, 1000)[i % 5])
            unit = t.jit_unit(fn.__code__)
            compiles = unit["compiles"] if unit else 0
            valid = unit is not None and unit["invalid"] == 0
            steady = steady + 1 if compiles == last and valid else 0
            last = compiles
            if steady == 80:
                break
        assert steady == 80, "the unit does not settle"
        t.set_jit_warmup(2**32 - 1)
        (e,) = t.trace_entries(fn.__code__)
        t.trace_arm(fn.__code__, e[0], threshold)

    def install(fn=loop, inlined=()):
        # Link a compiled trace at fn's backedge, as the end of a recording
        # does: it exits to the loop's header (the first test) at once
        (e,) = t.trace_entries(fn.__code__)
        t.trace_start(fn.__code__, e[0])
        words = [w[0] for w in t.get_ir(fn.__code__, True)]
        head = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
        trace = t.trace_compile([dict(op="core.Frame"), dict(op="trace.Exit", snap=0)],
                                [dict(kind="before", word=head)], fn.__code__, head)
        t.trace_install(trace, fn.__code__, e[0], inlined)
"""


def run(*sources, jit="on", trace="on", extra_env=None):
    env = {"PYTHON_TRACE": trace, "__isolated": False}
    env.update(extra_env or {})
    result = script_helper.assert_python_ok(
        "-X", f"jit={jit}", "-c",
        "\n".join(textwrap.dedent(src) for src in (PRELUDE, *sources)), **env)
    return ast.literal_eval(result.out.decode().strip())


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestCounter(unittest.TestCase):

    def test_threshold_in_baseline_code(self):
        # n backedges take the counter from 50 to 50 - n, and the call at
        # zero starts recording
        got = run("""
            prepare(50)
            before = entry()
            hot(49)
            near = entry()
            hot(1)
            print((before, near, entry()))
        """)
        before, near, after = got
        self.assertEqual(before[1:], (COUNTING, 0, 50, 0, False, 50))
        self.assertEqual(near[1:], (COUNTING, 0, 50, 0, False, 1))
        # The recorded iteration is the loop's last: the activation returns
        # and the recording fails, which doubles the threshold
        self.assertEqual(after[1:3], (COUNTING, 1))
        self.assertTrue(100 <= after[3] <= 125, after)

    def test_not_counted_in_the_interpreter(self):
        # a loop that has no unit has no entry, however long it runs
        got = run("""
            t.trace_configure(5)
            hot(5000)
            print(t.trace_entries(loop.__code__))
        """, extra_env={"PYTHON_JIT_WARMUP": "100000000"})
        self.assertEqual(got, [])

    def test_tracing_off_counts_nothing(self):
        got = run("""
            t.trace_configure(5)
            for _ in range(250):
                hot(100)
            print((t.trace_entries(loop.__code__), t.trace_info()[0],
                   t.jit_unit(loop.__code__) is not None))
        """, trace="off")
        self.assertEqual(got, ([], 0, True))


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestPolicy(unittest.TestCase):

    def test_aborts_double_the_threshold_and_the_fourth_blacklists(self):
        # Each call has enough backedges to arm the recording, record one
        # iteration and see it close
        got = run("""
            prepare(10, refused, cold)
            seen = []
            for _ in range(4):
                cold(entry(refused)[3] + 3)
                seen.append(entry(refused))
            cold(3000)
            print((seen, entry(refused), t.trace_aborts()))
        """)
        seen, final, aborts = got
        thresholds = [10] + [e[3] for e in seen[:3]]
        for before, e in zip(thresholds, seen[:3]):
            self.assertEqual(e[1], COUNTING)
            self.assertGreaterEqual(e[3], 2 * before)
            self.assertLessEqual(e[3], 2 * before + before // 2)
        self.assertEqual([e[2] for e in seen], [1, 2, 3, 4])
        self.assertEqual(seen[3][1], BLACKLISTED)
        self.assertEqual(final[1:6], (BLACKLISTED, 4, seen[3][3], 0, False))
        self.assertGreater(final[6], INT_MAX // 2)
        self.assertEqual(aborts, {"refused": 4})

    def test_aborts_are_counted_by_cause(self):
        got = run(f"""
            prepare(10)
            (e,) = t.trace_entries(loop.__code__)
            for cause in ({RETURN}, {OBSERVED}, {DECLINED}):
                t.trace_start(loop.__code__, e[0])
                t.trace_abort(loop.__code__, e[0], None, cause)
            print(t.trace_aborts())
        """)
        self.assertEqual(got, {"return": 1, "declined": 1, "observed": 1})

    def test_return_aborts_in_a_row_blacklist_in_the_default_mode(self):
        script = f"""
            prepare(10)
            (e,) = t.trace_entries(loop.__code__)
            states = []
            for cause in {{causes}}:
                t.trace_start(loop.__code__, e[0])
                t.trace_abort(loop.__code__, e[0], None, cause)
                states.append(entry()[1:3])
            print(states)
        """
        # Two in a row: the second blacklists, before the fourth abort would
        got = run(script.format(causes=[RETURN, RETURN]))
        self.assertEqual(got, [(COUNTING, 1), (BLACKLISTED, 2)])
        # Another cause between them starts the count over
        got = run(script.format(causes=[RETURN, DECLINED, RETURN]))
        self.assertEqual(got, [(COUNTING, 1), (COUNTING, 2), (COUNTING, 3)])
        # The test modes keep the fourth abort's rule
        got = run(script.format(causes=[RETURN, RETURN, RETURN]), trace="always")
        self.assertEqual(got, [(COUNTING, 1), (COUNTING, 2), (COUNTING, 3)])

    def test_residual_bit(self):
        got = run("""
            def callee():
                pass
            prepare(10)
            before = t.trace_residual(callee.__code__)
            t.trace_abort(loop.__code__, entry()[0], callee.__code__)
            print((before, t.trace_residual(callee.__code__),
                   t.trace_residual(loop.__code__)))
        """)
        self.assertEqual(got, (False, True, False))


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestDefaultModeRules(unittest.TestCase):
    """The rules of the default mode (PYTHON_TRACE=on) that stop a trace that
    would lose from running.  The test modes trace everything."""

    SHAPES = """
        def callee(x):
            return x + 1

        def calls_python(n):
            s = 0
            for i in range(n):
                s = callee(s)
            return s

        def other(x):
            return x + 2

        FUNCS = (callee, other)

        def calls_polymorphic(n):
            s = 0
            for i in range(n):
                s = FUNCS[i & 1](s)
            return s

        def calls_recursive(n):
            s = 0
            for i in range(n):
                s += fact(i % 4 + 2)
            return s

        def fact(k):
            return 1 if k < 2 else k * fact(k - 1)

        def calls_with_keyword(n):
            s = 0
            for i in range(n):
                s = callee(x=s)
            return s

        def calls_with_star(n):
            s = 0
            for i in range(n):
                s = callee(*(s,))
            return s

        class Box:
            def __init__(self, x):
                self.x = x

        def constructs(n):
            s = 0
            for i in range(n):
                s = Box(s).x + 1
            return s

        def calls_builtin(n):
            s = 0
            for i in range(n):
                s = abs(i)
            return s

        def gen():
            yield 1
            yield 2

        def enters_generator(n):
            s = 0
            for i in range(n):
                for x in gen():
                    s += x
            return s

        THIRDS = [True, False, False] * 100

        def alternates(n):
            # leaves its trace every third iteration
            s = 0
            k = 0
            for i in range(n):
                if THIRDS[i]:
                    k = i
                s = k
            return s

        def steady(n):
            k = 0
            for i in range(n):
                k = i
            return k

        def quarter(n):
            # leaves its trace every fourth iteration, always at the same
            # branch: the exit grows a side trace that links
            s = 0
            for i in range(n):
                if i & 3 == 0:
                    k = 2
                else:
                    k = 1
                s += k
            return s

        def sixty_fourth(n):
            # the same branch, taken one iteration in 64
            s = 0
            for i in range(n):
                if i & 63 == 0:
                    k = 2
                else:
                    k = 1
                s += k
            return s

        PAIR = (1, 2)
        PAIR_LIST = [1, 2]

        def unpacks(n, pair):
            # one receiver type per call; the calls alternate the types
            a = b = 0
            for i in range(n):
                a, b = pair
            return a + b

        def alternating_receivers(rounds, n=300):
            # the entry's states over a run, and the linked exits of the
            # side traces at the end of each round
            t.trace_configure(10, 4)
            before = t.trace_aborts().get("thrash", 0)
            linked = []
            for _ in range(rounds):
                unpacks(n, PAIR)
                unpacks(n, PAIR_LIST)
                linked.append(t.trace_side_stats()["exits_linked"])
            entries = [(e[1], e[5]) for e in t.trace_entries(unpacks.__code__)]
            return entries, t.trace_aborts().get("thrash", 0) - before, linked

        def trajectory(fn, n, rounds, t_side=0):
            # the distinct (state, threshold) of fn's backedges that a run
            # passes through, in order, and the thrash retirements
            t.trace_configure(10, t_side)
            before = t.trace_aborts().get("thrash", 0)
            seen = []
            for _ in range(rounds):
                fn(n)
                point = tuple((e[1], e[3]) for e in t.trace_entries(fn.__code__))
                if not seen or seen[-1] != point:
                    seen.append(point)
            return seen, t.trace_aborts().get("thrash", 0) - before

        def floor_division(n):
            s = 0
            for i in range(n):
                s += i // 3
            return s

        def drive(fn, rounds=100):
            t.trace_configure(10, 0)
            before = t.trace_aborts()
            for _ in range(rounds):
                fn(300)
            after = t.trace_aborts()
            entries = [(e[1], e[2], e[5]) for e in t.trace_entries(fn.__code__)]
            return entries, {k: v - before.get(k, 0) for k, v in after.items()
                             if v != before.get(k, 0)}
    """

    def test_an_inlinable_call_is_recorded_through(self):
        # An exact call, a keyword call that the site's plan binds, and a
        # class whose __init__ the compiler inlines, with the call's
        # completion after it: the recording goes on in the callee, and the loop compiles.
        # Under default trace="on", keyword calls bound by a virtualized
        # PushPlan frame stay frameless and compile, whereas class construction
        # (Call.ClassInit) still materializes __init__'s frame and is declined
        # by L3; trace="always" verifies both end-to-end.
        got = run(self.SHAPES, """
            print((drive(calls_python), drive(calls_builtin), drive(calls_with_keyword),
                   drive(constructs)))
        """, jit="always", trace="on")
        ((entries, aborts), (builtin_entries, builtin_aborts), (kw_entries, kw_aborts),
         (init_entries, init_aborts)) = got
        self.assertEqual(entries, [(COMPILED, 0, True)])
        self.assertNotIn("call", aborts)
        self.assertNotIn("call", kw_aborts)
        self.assertEqual(kw_entries, [(COMPILED, 0, True)])
        self.assertNotIn("declined", kw_aborts)
        self.assertNotIn("call", init_aborts)
        self.assertEqual(init_entries, [(BLACKLISTED, 0, False)])
        self.assertGreaterEqual(init_aborts.get("declined", 0), 1)
        # A call to a C function stays in the trace
        self.assertEqual(builtin_entries, [(COMPILED, 0, True)])
        self.assertNotIn("call", builtin_aborts)
        ((kw_always_entries, kw_always_aborts),
         (init_always_entries, init_always_aborts)) = run(self.SHAPES, """
            print((drive(calls_with_keyword), drive(constructs)))
        """, jit="always", trace="always")
        self.assertEqual(kw_always_entries, [(COMPILED, 0, True)])
        self.assertNotIn("call", kw_always_aborts)
        self.assertEqual(init_always_entries, [(COMPILED, 0, True)])
        self.assertNotIn("call", init_always_aborts)

    def test_another_call_into_python_stays_opaque(self):
        # A recursive callee: the recording does not follow the callee, and
        # the loop compiles with a residual call
        entries, aborts = run(self.SHAPES, """
            print(drive(calls_recursive))
        """, jit="always", trace="on")
        self.assertEqual(entries, [(COMPILED, 0, True)])
        self.assertNotIn("call", aborts)

    def test_a_polymorphic_call_is_inlined_by_its_logged_callee(self):
        # The site calls two functions in turn; each recording enters one of
        # them, which the trace inlines behind a guard on its version.  The
        # recording is not aborted at the call, and the loop compiles; the
        # thrash rule then retires the tree, which leaves every other pass
        entries, aborts = run(self.SHAPES, """
            print(drive(calls_polymorphic))
        """, jit="always", trace="on")
        self.assertNotIn("call", aborts)
        self.assertNotIn("refused", aborts)
        self.assertGreaterEqual(aborts.get("thrash", 0), 1)

    def test_a_call_with_star_has_no_residual_form(self):
        # CALL_FUNCTION_EX compiles cleanly via its residual form.
        entries, aborts = run(self.SHAPES, """
            print(drive(calls_with_star))
        """, jit="always", trace="on")
        self.assertEqual(entries, [(COMPILED, 0, True)])
        self.assertNotIn("refused", aborts)

    def test_a_residual_code_is_called_opaquely(self):
        # The manager's residual mark on the callee: the recorder does not
        # record through it (no "call" abort). Under default trace="on",
        # Iter 32B L3 declines replacing Method-JIT's frameless inline with an
        # opaque residual call; trace="always" compiles the opaque call.
        entries, aborts = run(self.SHAPES, """
            t.trace_residual(callee.__code__, True)
            print(drive(calls_python))
        """, jit="always", trace="on")
        self.assertNotIn("call", aborts)
        self.assertEqual(entries, [(BLACKLISTED, 0, False)])
        self.assertGreaterEqual(aborts.get("declined", 0), 1)
        always_entries, always_aborts = run(self.SHAPES, """
            t.trace_residual(callee.__code__, True)
            print(drive(calls_python))
        """, jit="always", trace="always")
        self.assertEqual(always_entries, [(COMPILED, 0, True)])
        self.assertNotIn("call", always_aborts)

    def test_the_test_modes_trace_calls(self):
        for trace in ("always", "exits", "deopt"):
            with self.subTest(trace=trace):
                got = run(self.SHAPES, """
                    print(drive(calls_python))
                """, jit="always", trace=trace)
                entries, aborts = got
                self.assertEqual(entries, [(COMPILED, 0, True)])
                self.assertNotIn("call", aborts)

    def test_a_generator_blacklists_the_loop_at_the_first_abort(self):
        got = run(self.SHAPES, """
            print(drive(enters_generator))
        """, jit="always", trace="on")
        entries, aborts = got
        self.assertEqual({(state, has_trace) for state, _, has_trace in entries},
                         {(BLACKLISTED, False)})
        # One attempt per backedge of the loop: not four
        self.assertEqual(aborts.get("generator"), len(entries))

    def test_a_generator_abort_leaves_the_loop_in_its_unit(self):
        # The recording that meets the generator ends there.  The loop's
        # frame must not stay in the observing evaluator: once every
        # backedge is blacklisted, the loop runs in its compiled Method JIT
        # unit (where sys._jit.is_active() is True, with native generator
        # enter/yield/return avoiding evaluator hand-offs).
        for trace in ("on", "always"):
            with self.subTest(trace=trace):
                got = run(self.SHAPES, """
                    import sys
                    def enters_generator_checked(n):
                        s = 0
                        active = 0
                        for i in range(n):
                            if sys._jit.is_active():
                                active += 1
                            for x in gen():
                                s += x
                        return s, active

                    t.trace_configure(10, 0)
                    def states():
                        return {e[1] for e in t.trace_entries(enters_generator_checked.__code__)}
                    calls = 0
                    while states() != {%d} and calls < 1000:
                        enters_generator_checked(100)
                        calls += 1
                    blacklisted = states()
                    s, active = enters_generator_checked(500)
                    print((blacklisted, s, active))
                """ % BLACKLISTED, jit="always", trace=trace)
                blacklisted, total, active = got
                self.assertEqual(blacklisted, {BLACKLISTED})
                self.assertEqual(total, 1500)
                self.assertEqual(active, 500)

    def test_the_test_modes_retry_a_generator(self):
        got = run(self.SHAPES, """
            print(drive(enters_generator))
        """, jit="always", trace="always")
        entries, aborts = got
        self.assertGreaterEqual(aborts.get("generator"), 4)

    def test_a_tree_that_exits_more_than_it_iterates_is_retired(self):
        got = run(self.SHAPES, """
            print((drive(alternates), drive(steady)))
        """, jit="always", trace="on")
        (entries, aborts), (steady_entries, steady_aborts) = got
        # A third of the iterations leave the trace: its window of 1024
        # exits spans about 3000 passes, under 8 per exit.  Each retirement
        # is a thrash, and the last blacklists the loop
        self.assertEqual(entries, [(BLACKLISTED, 0, False)])
        self.assertEqual(aborts.get("thrash"), MAX_RETIREMENTS)
        # A loop that runs hundreds of iterations per exit keeps its trace
        self.assertEqual(steady_entries, [(COMPILED, 0, True)])
        self.assertNotIn("thrash", steady_aborts)

    def test_a_retired_loop_counts_again_after_twice_its_warm_up(self):
        got = run(self.SHAPES, """
            print(trajectory(alternates, 300, 100))
        """, jit="always", trace="on")
        seen, thrash = got
        self.assertEqual(thrash, MAX_RETIREMENTS)
        # The loop's threshold doubles at each retirement (10, 20), it
        # compiles again, and the last retirement blacklists it
        thresholds = [point[0][1] for point in seen]
        self.assertEqual(sorted(set(thresholds)), [10, 20])
        self.assertEqual(thresholds, sorted(thresholds))
        self.assertEqual(seen[-1][0][0], BLACKLISTED)
        self.assertEqual([point[0][0] for point in seen if point[0][1] == 20],
                         [COMPILED, BLACKLISTED])

    def test_round_trips_through_a_linked_side_trace_do_not_thrash(self):
        # A branch taken one time in four: every fourth iteration goes
        # through the parent's exit into the linked side trace and back to
        # the root.  Linked transitions stay in compiled code and do not
        # charge thrash, so the loop stays compiled.
        got = run(self.SHAPES, """
            seen, thrash = trajectory(quarter, 300, 100, t_side=4)
            print((seen[-1][0][0], thrash, t.trace_side_stats()["exits_linked"]))
        """, jit="always", trace="on")
        state, thrash, linked = got
        self.assertEqual((state, thrash), (COMPILED, 0))
        self.assertGreater(linked, 100)

    def test_a_loop_with_a_rare_linked_side_trace_is_kept(self):
        got = run(self.SHAPES, """
            seen, thrash = trajectory(sixty_fourth, 300, 300, t_side=4)
            entries = t.trace_entries(sixty_fourth.__code__)
            sides = [len(t.trace_side_info(sixty_fourth.__code__, e[0]) or []) for e in entries]
            print((seen[-1], thrash, sides, t.trace_side_stats()["exits_linked"]))
        """, jit="always", trace="on")
        last, thrash, sides, linked = got
        self.assertEqual(thrash, 0)
        self.assertEqual(last, ((COMPILED, 10),))
        self.assertEqual(sides, [2])
        self.assertGreater(linked, 1000)

    def test_a_loop_that_alternates_receiver_types_stays_compiled(self):
        # Each call has one type, so the side trace for the second receiver
        # type links and stays compiled without thrashing back to baseline.
        got = run(self.SHAPES, """
            print(alternating_receivers(40))
        """, jit="always", trace="on")
        entries, thrash, linked = got
        self.assertEqual(entries, [(COMPILED, True)])
        self.assertEqual(thrash, 0)
        self.assertGreater(linked[-1], linked[-20])

    def test_every_mode_keeps_a_trace_of_floor_division(self):
        for trace in ("on", "always"):
            with self.subTest(trace=trace):
                entries, _ = run(self.SHAPES, """
                    print(drive(floor_division))
                """, jit="always", trace=trace)
                self.assertEqual(entries, [(COMPILED, 0, True)])

    def test_the_test_modes_keep_a_tree_that_exits(self):
        got = run(self.SHAPES, """
            print(drive(alternates))
        """, jit="always", trace="always")
        entries, aborts = got
        self.assertEqual(entries, [(COMPILED, 0, True)])
        self.assertNotIn("thrash", aborts)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestEndToEnd(unittest.TestCase):
    """A counted loop is recorded by the recorder and its end reported to the
    manager: a closed log that compiles is installed, and one that the log
    compiler refuses is an abort"""

    def test_recorded_loop_compiles_and_runs_its_trace(self):
        got = run("""
            def exits():
                return sum(t.trace_installed_exits(loop.__code__, entry()[0]))
            hot(3)
            first = entry()
            before = exits()
            for _ in range(40):
                hot(1000)
            print((first, entry(), exits() - before))
        """, jit="always", trace="always")
        first, final, entered = got
        # Backedge 1 arms the recording, backedge 2 closes it and its trace
        # is linked; the results are the interpreter's (hot() checks them)
        self.assertEqual(first[1:3], (COMPILED, 0))
        self.assertEqual(first[4:6], (1, True))
        self.assertEqual(final[1:6], first[1:6])
        # A run that reaches the copy's jump enters the trace and leaves it
        # once, when the loop ends.  (A few short runs of 100 iterations
        # never reach it, and run in the evaluator: the loop is long here)
        self.assertGreaterEqual(entered, 30)
        self.assertLessEqual(entered, 40)

    def test_a_recording_that_leaves_its_loop_aborts_and_the_loop_compiles(self):
        # The counter fires at a backedge, and the loop's header may take its
        # exit: the recording then runs through the enclosing iteration to
        # the header, which it reaches by a word that is no backedge.  It
        # ends at the first word before the loop (cause "leaves"), and the
        # loop's later recordings, which stay in it, compile.
        got = run("""
            def nested(n, k):
                s = 0
                for i in range(n):
                    for y in range(k):
                        s += y
                    s -= 1
                return s

            def counts():
                aborts = t.trace_aborts()
                return aborts.get("leaves", 0), aborts.get("refused", 0)

            before = counts()
            # The driver's own loops iterate ranges: a tuple's IterOpen
            # adapts to IterOpen.Indexed, whose admission is not declared
            # (iter_by_index decides nothing), and a log of its generic word
            # taken before it adapts is refused
            for _ in range(60):
                for k in range(1, 4):
                    assert nested(10, k) == 10 * (k * (k - 1) // 2 - 1)
            after = counts()
            print((after[0] - before[0], after[1] - before[1],
                   [e[1] for e in t.trace_entries(nested.__code__)]))
        """, jit="always", trace="always")
        leaves, refused, states = got
        self.assertGreaterEqual(leaves, 1)
        self.assertEqual(refused, 0)
        self.assertEqual(states, [COMPILED] * 2)

    def test_refused_loop_returns_to_counting_and_the_fourth_end_blacklists(self):
        # (Loops of the start-up code were recorded too: count the aborts of
        # the cause that this loop's closed logs give)
        got = run("""
            def refusals():
                return t.trace_aborts().get("refused", 0)
            start = refusals()
            cold(3)
            first = entry(refused)
            after_first = refusals() - start
            for _ in range(40):
                cold(100)
            print((first, after_first, entry(refused), refusals() - start))
        """, jit="always", trace="always")
        first, after_first, final, total = got
        # Backedge 1 arms the recording, backedge 2 closes it: one abort,
        # the threshold 1 doubled, and the loop counting again
        self.assertEqual(first[1:3], (COUNTING, 1))
        self.assertEqual(first[3], 2)
        self.assertEqual(after_first, 1)
        # The fourth end blacklists the loop; the results were the
        # interpreter's all along (cold() checks them)
        self.assertEqual(final[1:6], (BLACKLISTED, 4, final[3], 0, False))
        self.assertGreater(final[6], INT_MAX // 2)
        self.assertGreaterEqual(total, 4)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestInstalledTrace(unittest.TestCase):

    SETUP = """
        prepare(10)
        install()
    """

    def test_entered_at_the_backedge(self):
        got = run(self.SETUP, """
            before = t.trace_entered()
            hot(1000)
            print((entry(), t.trace_entered() - before))
        """)
        e, entered = got
        self.assertEqual(e[1:6], (COMPILED, 0, 10, 1, True))
        self.assertEqual(entered, 1000)

    def test_unlinking_restores_the_plain_jump(self):
        got = run(self.SETUP, """
            hot(100)
            t.trace_unlink(loop.__code__, entry()[0], 3)
            after = entry()
            gone = t.trace_entered()
            hot(100)
            print((after, t.trace_entered() - gone))
        """)
        e, entered = got
        self.assertEqual(e[1:6], (COUNTING, 0, 10, 0, False))
        self.assertEqual(entered, 0)

    def test_recompile_rebinds_the_trace(self):
        # a new unit's copy is patched to the existing trace
        got = run(self.SETUP, """
            assert t.jit_compile(loop.__code__)
            before = t.trace_entered()
            hot(100)
            print((entry(), t.trace_entered() - before, t.trace_info()[2]))
        """)
        e, entered, dead = got
        self.assertEqual(e[1:6], (COMPILED, 0, 10, 1, True))
        self.assertEqual((entered, dead), (100, 0))

    def test_finalization_with_the_last_reference_of_an_inlined_code(self):
        # A trace holds the only reference to the code it inlines (made by a
        # compile that nothing keeps), whose loops have entries, and its
        # root code lives until the manager is finalized (a count that
        # nothing drops).  The trace's free there deallocates the callee's
        # code, whose death finds no manager, rather than the entries that
        # finalization has freed (filled by the debug allocator).
        got = run("""
            import ctypes
            t.trace_configure(-1, 1 << 30)
            loops = "".join(f"        for i{k} in range(3):\\n            x -= 1\\n"
                            for k in range(8))
            exec(compile("def f(x):\\n    if x < 0:\\n" + loops + "    return x + 1\\n",
                         "<f>", "exec"))
            f(-1)
            def calls(n):
                s = 0
                for i in range(n):
                    s = f(s)
                return s
            result = calls(500)
            last = t.trace_compile_last()
            inlined = last["trace"] is not None and len(last["lframes"]) > 1
            ctypes.pythonapi.Py_IncRef(ctypes.py_object(calls.__code__))
            entries = len(t.trace_entries(f.__code__))
            del f
            # A later recording replaces the thread's last log, which holds
            # its codes
            cold(10)
            print((result, inlined, entries))
        """, jit="always", trace="always", extra_env={
            "PYTHONMALLOC": "mimalloc_debug" if support.Py_REQUIRES_MIMALLOC else "malloc_debug",
        })
        self.assertEqual(got, (500, True, 8))


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestUnlinking(unittest.TestCase):

    SETUP = TestInstalledTrace.SETUP

    def test_every_cause_unlinks(self):
        for cause in (ROOT_DEAD, INLINED_OBSERVED, SUPERSEDED, EXITS):
            with self.subTest(cause=cause):
                got = run(self.SETUP, f"""
                    t.trace_unlink(loop.__code__, entry()[0], {cause})
                    before = t.trace_info()
                    t.trace_reclaim()
                    print((entry(), before[2], t.trace_info()[2:]))
                """)
                e, dead, (dead_after, freed) = got
                self.assertEqual(e[1:6], (COUNTING, 0, 10, 0, False))
                self.assertEqual((dead, dead_after, freed), (1, 0, 1))

    def test_root_code_dies(self):
        got = run("""
            import gc, weakref
            def make():
                ns = {}
                exec("def f(n):\\n s = i = 0\\n while i < n:\\n  s += i\\n  i += 1\\n return s", ns)
                return ns["f"]
            f = make()
            ref = weakref.ref(f.__code__)
            def call(n):
                f(n)
            prepare(10, fn=f, call=call)
            install(f)
            call(50)
            entered = t.trace_entered()
            del f
            gc.collect()
            dead = t.trace_info()[2]
            t.trace_reclaim()
            print((ref() is None, entered, dead, t.trace_info()[2:]))
        """)
        collected, entered, dead, (dead_after, freed) = got
        self.assertTrue(collected)
        self.assertGreaterEqual(entered, 50)
        self.assertEqual((dead, dead_after, freed), (1, 0, 1))

    def test_inlined_code_observed(self):
        got = run("""
            import sys
            def inlined():
                pass
            def other():
                pass
            prepare(10)
            install(loop, (inlined.__code__,))
            sys.monitoring.use_tool_id(3, "tm")
            ev = sys.monitoring.events
            sys.monitoring.set_local_events(3, other.__code__, ev.LINE)
            unrelated = entry()[1:6]
            sys.monitoring.set_local_events(3, inlined.__code__, ev.LINE)
            print((unrelated, entry()[1:6], t.trace_info()[2]))
            sys.monitoring.set_local_events(3, inlined.__code__, 0)
            sys.monitoring.set_local_events(3, other.__code__, 0)
            sys.monitoring.free_tool_id(3)
        """)
        unrelated, e, dead = got
        self.assertEqual(unrelated, (COMPILED, 0, 10, 1, True))
        self.assertEqual(e, (COUNTING, 0, 10, 0, False))
        self.assertEqual(dead, 1)

    def test_root_code_observed(self):
        got = run(self.SETUP, """
            import sys
            sys.monitoring.use_tool_id(3, "tm")
            sys.monitoring.set_local_events(3, loop.__code__, sys.monitoring.events.LINE)
            print((entry()[1:6], t.trace_info()[2]))
            sys.monitoring.set_local_events(3, loop.__code__, 0)
            sys.monitoring.free_tool_id(3)
        """)
        e, dead = got
        self.assertEqual(e, (COUNTING, 0, 10, 0, False))
        self.assertEqual(dead, 1)

    def test_per_code_chain_lifecycle_across_recompile_observe_and_death(self):
        # Multiple loops on one code object plus an inlined callee: verify
        # per-exec entry chains stay consistent across recompile (superseded/bound),
        # monitoring observation of an inlined callee, and root code death.
        got = run("""
            import gc, sys, weakref

            def callee(x):
                return x + 1

            def make():
                ns = {"callee": callee}
                exec(
                    "def multi(n):\\n"
                    "    a = 0\\n"
                    "    for i in range(n):\\n"
                    "        a = callee(a)\\n"
                    "    b = 0\\n"
                    "    for j in range(n):\\n"
                    "        b += j\\n"
                    "    return a, b\\n",
                    ns,
                )
                return ns["multi"]

            f = make()
            ref = weakref.ref(f.__code__)
            assert f(600) == (600, 600 * 599 // 2)
            assert f(600) == (600, 600 * 599 // 2)
            entries_before = sorted(e[1] for e in t.trace_entries(f.__code__))
            # Recompile unit -> exercises _PyTrace_UnitSuperseded & _PyTrace_UnitBound
            assert t.jit_compile(f.__code__)
            assert f(600) == (600, 600 * 599 // 2)
            entries_rebound = sorted(e[1] for e in t.trace_entries(f.__code__))
            # Observe inlined callee -> unlinks only the loop that inlined callee
            sys.monitoring.use_tool_id(3, "tm")
            sys.monitoring.set_local_events(3, callee.__code__, sys.monitoring.events.LINE)
            entries_observed = sorted(e[1] for e in t.trace_entries(f.__code__))
            sys.monitoring.set_local_events(3, callee.__code__, 0)
            sys.monitoring.free_tool_id(3)
            # Kill root code -> unlinks and removes all per-exec entries
            del f
            gc.collect()
            t.trace_reclaim()
            print((entries_before, entries_rebound, entries_observed,
                   ref() is None, t.trace_info()[2]))
        """, jit="always", trace="always")
        before, rebound, observed, collected, dead = got
        self.assertEqual(before, [COMPILED, COMPILED])
        self.assertEqual(rebound, [COMPILED, COMPILED])
        self.assertEqual(observed, [COUNTING, COMPILED])
        self.assertTrue(collected)
        self.assertEqual(dead, 0)

    def test_intrusive_list_head_middle_tail_unlink_reinstall_and_death(self):
        # Exercise _PyListHead (mgr->active_roots) and _Py_DLIST_* (per-exec
        # trace_entries doubly-linked chain) across head, middle, and tail
        # removals, re-installations, and code-object deaths under debug asserts.
        got = run("""
            import gc, weakref

            def make_multi(tag):
                ns = {}
                exec(
                    f"def f_{tag}(n):\\n"
                    f"    a = b = c = 0\\n"
                    f"    for i in range(n):\\n"
                    f"        a += i + {tag}\\n"
                    f"    for j in range(n):\\n"
                    f"        b += j + {tag}\\n"
                    f"    for k in range(n):\\n"
                    f"        c += k + {tag}\\n"
                    f"    return a + b + c\\n",
                    ns,
                )
                return ns[f"f_{tag}"]

            funcs = [make_multi(i) for i in range(3)]
            refs = [weakref.ref(fn.__code__) for fn in funcs]
            for fn in funcs:
                for _ in range(5):
                    fn(100)
            states_compiled = [
                [e[1] for e in t.trace_entries(fn.__code__)] for fn in funcs
            ]
            del fn
            active_all = t.trace_summary()["active_trees"]

            # Unlink middle, tail, then head of funcs[1]'s 3 loops.
            words = [e[0] for e in t.trace_entries(funcs[1].__code__)]
            assert len(words) == 3
            t.trace_unlink(funcs[1].__code__, words[1], EXITS)
            c1 = t.trace_summary()["active_trees"] - active_all
            t.trace_unlink(funcs[1].__code__, words[2], EXITS)
            c2 = t.trace_summary()["active_trees"] - active_all
            t.trace_unlink(funcs[1].__code__, words[0], EXITS)
            c3 = t.trace_summary()["active_trees"] - active_all
            counts = [c1, c2, c3]

            # Recompile funcs[1]: all 3 roots re-insert into active_roots.
            funcs[1](100)
            funcs[1](100)
            funcs[1](100)
            funcs[1](100)
            funcs[1](100)
            # Clear the thread's last_log reference to funcs[1].__code__.
            cold(10)
            after_reinstall = t.trace_summary()["active_trees"] - active_all

            # Drop code objects in middle, tail, head order -> exercises
            # _Py_DLIST_REMOVE on multi-entry exec->trace_entries chains.
            del funcs[1]
            gc.collect()
            t.trace_reclaim()
            after_drop_mid = t.trace_summary()["active_trees"] - active_all

            del funcs[1]
            gc.collect()
            t.trace_reclaim()
            after_drop_tail = t.trace_summary()["active_trees"] - active_all

            del funcs[0]
            del funcs
            gc.collect()
            t.trace_reclaim()
            after_drop_all = t.trace_summary()["active_trees"] - active_all

            print((states_compiled, counts, after_reinstall,
                   after_drop_mid, after_drop_tail, after_drop_all,
                   [r() is None for r in refs], t.trace_info()[2]))
        """.replace("EXITS", str(EXITS)), jit="always", trace="always")
        (states_compiled, counts, after_reinstall,
         after_drop_mid, after_drop_tail, after_drop_all,
         collected, dead) = got
        self.assertEqual(states_compiled, [[COMPILED] * 3] * 3)
        self.assertEqual(counts, [-1, -2, -3])
        self.assertEqual(after_reinstall, 0)
        self.assertEqual(after_drop_mid, -3)
        self.assertEqual(after_drop_tail, -6)
        self.assertEqual(after_drop_all, -9)
        self.assertEqual(collected, [True, True, True])
        self.assertEqual(dead, 0)

    def test_reclamation_waits_for_a_thread_in_the_trace(self):
        # the worker blocks in a C call from the root's frame, as a thread
        # does that calls out of a trace: it is inside the trace
        got = run("""
            import sys, threading, time
            gate = threading.Lock()
            def slow(n, block):
                s = i = 0
                while i < n:
                    if block and i == 50:
                        gate.acquire()
                        gate.release()
                    s += i
                    i += 1
                return s
            def call(n):
                slow(n, False)
            prepare(10, fn=slow, call=call)
            (e,) = t.trace_entries(slow.__code__)
            install(slow)
            gate.acquire()
            worker = threading.Thread(target=slow, args=(100, True))
            worker.start()
            deadline = time.monotonic() + 30
            while sys._current_frames()[worker.ident].f_code is not slow.__code__:
                assert time.monotonic() < deadline
                time.sleep(0.01)
            t.trace_unlink(slow.__code__, e[0], 3)
            t.trace_reclaim()
            while_inside = t.trace_info()[2:]
            gate.release()
            worker.join()
            t.trace_reclaim()
            print((while_inside, t.trace_info()[2:]))
        """)
        while_inside, after = got
        self.assertEqual(while_inside, (1, 0))
        self.assertEqual(after, (0, 1))

    def test_dead_traces_are_reclaimed_while_the_thread_runs(self):
        # The main thread never leaves its outermost activation here, so
        # the dead list drains only where recordings start.  Rounds of
        # fresh functions with hot loops, each round dropped and collected:
        # the list holds about a round's traces, not every round's.
        got = run("""
            import gc
            SRC = (
                "def f(n, lst):\\n"
                "    s = 0\\n"
                "    for i in range(n):\\n"
                "        s += i\\n"
                "        if i % 3 == 0:\\n"
                "            s += lst[i % 4]\\n"
                "    return s\\n"
            )

            def one_round():
                spaces = []
                for _ in range(20):
                    ns = {}
                    exec(SRC, ns)
                    for _ in range(30):
                        ns["f"](50, [1, 2, 3, 4])
                    spaces.append(ns)
                del spaces, ns
                gc.collect()
                return t.trace_info()[2]

            dead = [one_round() for _ in range(8)]
            print((dead[0], dead[-1]))
        """, trace="always", jit="always")
        first, last = got
        self.assertGreater(first, 0)
        self.assertLessEqual(last, 2 * first)

    def test_a_running_frames_dead_trace_survives_a_recording_in_a_callee(self):
        # f's loop is linked.  A finalizer that f's loop runs rebinds a
        # global, unlinks f's trace and then starts a recording of a fresh
        # loop, which drains the dead list while f's frame is still an
        # activation's running frame.  The trace stays on the list until f
        # returns.
        for jit in ("on", "always"):
            with self.subTest(jit=jit):
                got = run("""
                    G = 0
                    seen = []

                    class D:
                        def __del__(self):
                            global G
                            G += 1
                            entries = t.trace_entries(f.__code__)
                            if len(entries) == 1 and not seen:
                                e = entries[0]
                                if e[1] == COMPILED and e[4]:
                                    t.trace_unlink(f.__code__, e[0], SUPERSEDED)
                                    seen.append(t.trace_info()[2])
                                    # Keep the fresh code object alive across the
                                    # dead-list check now that the recorder drops
                                    # code refs at end_recording().
                                    fresh = compile("for i in range(5): pass", "<fresh>", "exec")
                                    exec(fresh)
                                    seen.append(t.trace_info()[2])

                    def f(n):
                        s = 0
                        for i in range(n):
                            x = D()
                            s += i + G
                        return s

                    result = f(2000)
                    t.trace_reclaim()
                    print((result, seen, t.trace_info()[2]))
                """.replace("COMPILED", str(COMPILED)).replace("SUPERSEDED", str(SUPERSEDED)),
                    trace="always", jit=jit)
                result, seen, dead = got
                self.assertEqual(seen, [1, 1])
                self.assertEqual(dead, 0)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMode(unittest.TestCase):

    def mode(self, *args, trace=None, jit="on"):
        env = {"__isolated": False}
        if trace is not None:
            env["PYTHON_TRACE"] = trace
        result = script_helper.assert_python_ok(
            "-X", f"jit={jit}", *args, "-c",
            "import _testinternalcapi as t; print(t.trace_info()[:2])", **env)
        return ast.literal_eval(result.out.decode())

    def test_default_is_on(self):
        self.assertEqual(self.mode()[0], 1)
        self.assertEqual(self.mode(jit="off")[0], 0)

    def test_values(self):
        self.assertEqual(self.mode(trace="off"), (0, 500))
        self.assertEqual(self.mode(trace="on"), (1, 500))
        self.assertEqual(self.mode(trace="always"), (2, 1))

    def test_x_option(self):
        self.assertEqual(self.mode("-X", "trace=always"), (2, 1))
        self.assertEqual(self.mode("-X", "trace=on", trace="always"), (1, 500))

    def test_unknown_value(self):
        rc, _, err = script_helper.assert_python_failure(
            "-X", "jit=on", "-c", "pass", PYTHON_TRACE="sometimes")
        self.assertIn(b"PYTHON_TRACE", err)
        rc, _, err = script_helper.assert_python_failure(
            "-X", "jit=on", "-X", "trace=sometimes", "-c", "pass")
        self.assertIn(b"-X trace", err)

    def test_needs_the_baseline(self):
        for value in ("on", "always"):
            with self.subTest(value=value):
                self.assertEqual(self.mode(trace=value, jit="off")[0], 0)

    def test_always_arms_every_threshold_at_one(self):
        got = run("""
            for _ in range(8):
                cold(100)
            cold(1000)
            print(entry(refused))
        """, trace="always")
        # every closed log of this loop is refused, and the penalties double
        # the threshold from 1
        self.assertEqual(got[1:3], (BLACKLISTED, 4))


if __name__ == "__main__":
    unittest.main()
