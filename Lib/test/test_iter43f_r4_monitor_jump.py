"""Behavioral regression tests for Iter 43 Track 43F (Round 4 frame_jump & monitoring fixes).

Covers all Round 4 frame.f_lineno and sys.monitoring parity bug families:
  - R4-Opus-1 / R4-Astra-1a,1b,1c: frame.f_lineno jumps inside/out of for/with/try-else/except/pass
  - R4-Astra-2: frame.f_lineno jump onto source-only pass preserves next line event
  - R4-Opus-2: same-line frame.f_lineno jump binds unbound locals to None + RuntimeWarning
  - R4-Opus-3: backward frame.f_lineno jump from inside with/match to enclosing for header
  - R4-Opus-4 / R4-Astra-3: enabling sys.monitoring inside dunder/slot/C-callback switches immediately
  - R4-Opus-5: no spurious JUMP event on except -> finally (JUMP_BACKWARD_NO_INTERRUPT)
  - R4-Opus-6: one-line function LINE parity (E.LINE vs E.LINE|E.PY_START vs settrace)
  - R4-Astra-4: BRANCH_RIGHT / BRANCH_LEFT / JUMP exact bytecode destination offsets
  - R4-Astra-5: RAISE offset on failing CALL / caching ops matches upstream lasti
"""

import contextlib
import dis
import sys
import unittest
import warnings


class TestFrameLinenoTempOwnerAndExceptExit(unittest.TestCase):
    """R4-Opus-1 & R4-Astra-1a/1b/1c: f_lineno jumps across for/with/try-else/except/pass."""

    def test_repro_01_exiting_for_with_except(self):
        def tgt(n):
            r = []
            for i in range(n):
                r.append(i)
                pass
            with contextlib.nullcontext():
                r.append('w')
            try:
                1 / 0
            except ZeroDivisionError:
                r.append('e')
            if n:
                pass
            return r

        F = tgt.__code__.co_firstlineno
        expected = {
            (4, 12): [0],
            (6, 7): [0, 1, 2, 'e'],
            (9, 13): [0, 1, 2, 'w'],
            (10, 8): [0, 1, 2, 'w', 'e'],
            (10, 13): [0, 1, 2, 'w'],
        }
        for (src, dst), want in expected.items():
            with self.subTest(src=src, dst=dst):
                done = [False]
                errs = []

                def lt(fr, ev, a):
                    if ev == 'line' and not done[0] and fr.f_lineno - F == src:
                        done[0] = True
                        try:
                            fr.f_lineno = F + dst
                        except ValueError as e:
                            errs.append(str(e))
                    return lt

                sys.settrace(lambda fr, ev, a: lt if fr.f_code is tgt.__code__ else None)
                try:
                    got = tgt(3)
                finally:
                    sys.settrace(None)
                self.assertEqual(errs, [])
                self.assertEqual(got, want)
                self.assertEqual(sys.exc_info(), (None, None, None))

    def test_exit_nested_except_restores_outer_exception(self):
        def nested():
            out = []
            try:
                raise ValueError('outer')
            except ValueError:
                out.append(('before', type(sys.exc_info()[1]).__name__))
                try:
                    raise KeyError('inner')
                except KeyError:
                    out.append(('inner', type(sys.exc_info()[1]).__name__))
                    out.append('skipped')
                out.append(('after', type(sys.exc_info()[1]).__name__))
            out.append(('done', sys.exc_info()[1]))
            return out

        F = nested.__code__.co_firstlineno
        done = [False]

        def tr(fr, ev, a):
            if ev == 'line' and fr.f_code is nested.__code__ and not done[0]:
                if fr.f_lineno == F + 10:
                    done[0] = True
                    fr.f_lineno = F + 11
            return tr

        sys.settrace(tr)
        try:
            res = nested()
        finally:
            sys.settrace(None)
        self.assertEqual(
            res,
            [('before', 'ValueError'), ('inner', 'KeyError'),
             ('after', 'ValueError'), ('done', None)],
        )

    def test_repro_1a_with_for_source_only_pass(self):
        def run(x):
            with contextlib.nullcontext():
                for j in range(2):
                    x += j   # +3
                    x += 1   # +4 (skipped)
                    pass     # +5 (source-only target)
                    x += 2   # +6
            return x

        log = []

        def tr(f, e, a):
            if f.f_code is run.__code__ and e == 'line':
                off = f.f_lineno - f.f_code.co_firstlineno
                if off == 3:
                    f.f_lineno = f.f_code.co_firstlineno + 5
                    log.append(('ok', f.f_lineno - f.f_code.co_firstlineno))
            return tr

        sys.settrace(tr)
        try:
            res = run(0)
        finally:
            sys.settrace(None)
        self.assertEqual(res, 4)
        self.assertEqual(log, [('ok', 5), ('ok', 5)])

    def test_repro_1b_with_try_to_else(self):
        log = []

        def run():
            with contextlib.nullcontext():
                try:
                    log.append(1)  # +3 -> +7
                    log.append(2)  # +4 (skipped)
                except ValueError:
                    log.append(3)
                else:
                    log.append(4)  # +7
            return log

        pending = [True]

        def tr(f, e, a):
            if (f.f_code is run.__code__ and e == 'line' and pending[0] and
                    f.f_lineno - f.f_code.co_firstlineno == 3):
                pending[0] = False
                f.f_lineno = f.f_code.co_firstlineno + 7
            return tr

        sys.settrace(tr)
        try:
            res = run()
        finally:
            sys.settrace(None)
        self.assertEqual(res, [4])

    def test_repro_1c_except_pass_to_trailing_pass(self):
        log = []

        def run():
            try:
                raise KeyError
            except KeyError:
                pass               # +4 -> +6
                log.append('skip')
                pass               # +6
            return log

        pending = [True]

        def tr(f, e, a):
            if (f.f_code is run.__code__ and e == 'line' and pending[0] and
                    f.f_lineno - f.f_code.co_firstlineno == 4):
                pending[0] = False
                f.f_lineno = f.f_code.co_firstlineno + 6
            return tr

        sys.settrace(tr)
        try:
            res = run()
        finally:
            sys.settrace(None)
        self.assertEqual(res, [])

    def test_exit_inner_for_into_outer_for(self):
        def run():
            out = []
            for i in range(3):
                for j in range(3):
                    out.append((i, j))  # +4 -> +6 on j == 0
                    out.append('skip')
                out.append(('after', i))  # +6
            return out

        F = run.__code__.co_firstlineno

        def tr(f, e, a):
            if f.f_code is run.__code__ and e == 'line' and f.f_lineno == F + 5:
                f.f_lineno = F + 6
            return tr

        sys.settrace(tr)
        try:
            res = run()
        finally:
            sys.settrace(None)
        self.assertEqual(
            res,
            [(0, 0), ('after', 0), (1, 0), ('after', 1), (2, 0), ('after', 2)],
        )

    def test_invalid_jumps_still_rejected(self):
        def into_for():
            x = 1           # +1
            for i in range(2):
                x += i      # +3
            return x

        def into_except():
            x = 1           # +1
            try:
                x += 1
            except ValueError:
                x += 2      # +5
            return x

        for fn, src_off, dst_off in ((into_for, 1, 3), (into_except, 1, 5)):
            with self.subTest(fn=fn.__name__):
                F = fn.__code__.co_firstlineno
                errs = []
                done = [False]

                def tr(fr, ev, a):
                    if ev == 'line' and fr.f_code is fn.__code__ and not done[0]:
                        if fr.f_lineno == F + src_off:
                            done[0] = True
                            try:
                                fr.f_lineno = F + dst_off
                            except ValueError as exc:
                                errs.append(exc)
                    return tr

                sys.settrace(tr)
                try:
                    fn()
                finally:
                    sys.settrace(None)
                self.assertEqual(len(errs), 1)


class TestFrameLinenoSourcePassNextLine(unittest.TestCase):
    """R4-Astra-2: jumping onto a source-only pass keeps the next statement's line event."""

    def test_pass_target_fires_next_line_real_target_does_not_double_fire(self):
        log = []

        def run():
            pass                 # +1
            pass                 # +2
            pass                 # +3
            log.append('done')   # +4
            return 0             # +5

        for dst, want in ((3, [1, 4, 'done', 5]), (4, [1, 'done', 5])):
            with self.subTest(dst=dst):
                log.clear()
                pending = [True]

                def tr(f, e, a):
                    if f.f_code is run.__code__ and e == 'line':
                        off = f.f_lineno - f.f_code.co_firstlineno
                        log.append(off)
                        if pending[0] and off == 1:
                            pending[0] = False
                            f.f_lineno = f.f_code.co_firstlineno + dst
                    return tr

                sys.settrace(tr)
                try:
                    run()
                finally:
                    sys.settrace(None)
                self.assertEqual(log, want)


class TestFrameLinenoSelfJumpUnboundLocals(unittest.TestCase):
    """R4-Opus-2: same-line f_lineno jump warns and binds unbound locals to None."""

    def test_self_jump_binds_unbound_locals_and_warns(self):
        def f():
            x = 1
            if False:
                y = 2
            return x, y

        done = [False]

        def tr(fr, ev, a):
            if ev == 'line' and fr.f_code is f.__code__ and not done[0]:
                done[0] = True
                fr.f_lineno = fr.f_lineno
            return tr

        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter('always')
            sys.settrace(tr)
            try:
                res = f()
            finally:
                sys.settrace(None)
        self.assertEqual(res, (1, None))
        self.assertEqual(len(caught), 1)
        self.assertIs(caught[0].category, RuntimeWarning)
        self.assertIn("assigning None to 2 unbound locals", str(caught[0].message))

    def test_self_jump_warning_as_error_does_not_bind(self):
        def f():
            x = 1
            if False:
                y = 2
            return x, y

        done = [False]

        def tr(fr, ev, a):
            if ev == 'line' and fr.f_code is f.__code__ and not done[0]:
                done[0] = True
                fr.f_lineno = fr.f_lineno
            return tr

        with warnings.catch_warnings():
            warnings.simplefilter('error', RuntimeWarning)
            sys.settrace(tr)
            try:
                with self.assertRaises(RuntimeWarning):
                    f()
            finally:
                sys.settrace(None)


class TestFrameLinenoNestedToForHeader(unittest.TestCase):
    """R4-Opus-3: backward jump from with/match to enclosing for header matches upstream."""

    def test_jump_from_with_to_enclosing_for_header(self):
        def f():
            out = []
            for i in range(3):
                out.append(('top', i))
                with contextlib.nullcontext(i) as c:
                    out.append(('in', c))
            return out

        F = f.__code__.co_firstlineno
        done = [False]
        trace = []

        def tr(fr, ev, a):
            if ev == 'line' and fr.f_code is f.__code__:
                trace.append(fr.f_lineno - F)
                if not done[0] and fr.f_lineno == F + 5:
                    done[0] = True
                    fr.f_lineno = F + 2
                    trace.append(('after_set', fr.f_lineno - F))
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(res, [('top', 0)])
        self.assertEqual(trace, [1, 2, 3, 4, 5, ('after_set', 2), 6])

    def test_jump_from_match_with_subject_to_enclosing_for_header(self):
        def f():
            out = []
            for i in range(3):
                out.append(('top', i))
                match (i, 1):
                    case (0, x):
                        out.append(('m', x))
                    case (1, x):
                        out.append(('m1', x))
            return out

        F = f.__code__.co_firstlineno
        done = [False]

        def tr(fr, ev, a):
            if ev == 'line' and fr.f_code is f.__code__ and not done[0]:
                if fr.f_lineno == F + 6:
                    done[0] = True
                    fr.f_lineno = F + 2
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(res, [('top', 0)])

    def test_jump_from_plain_for_body_restarts_loop(self):
        def f():
            out = []
            for i in range(3):
                out.append(('top', i))
                out.append(('mid', i))
            return out

        F = f.__code__.co_firstlineno
        done = [False]

        def tr(fr, ev, a):
            if ev == 'line' and fr.f_code is f.__code__ and not done[0]:
                if fr.f_lineno == F + 4:
                    done[0] = True
                    fr.f_lineno = F + 2
            return tr

        sys.settrace(tr)
        try:
            res = f()
        finally:
            sys.settrace(None)
        self.assertEqual(
            res,
            [('top', 0), ('top', 0), ('mid', 0), ('top', 1), ('mid', 1), ('top', 2), ('mid', 2)],
        )


class TestMonitoringEnableMidSlotAndCall(unittest.TestCase):
    """R4-Opus-4 & R4-Astra-3: enabling monitoring inside any dunder/slot/C-call switches immediately."""

    def setUp(self):
        self.M = sys.monitoring
        self.E = self.M.events
        self.tool = 3
        self.M.use_tool_id(self.tool, 'test_iter43f')

    def tearDown(self):
        self.M.set_events(self.tool, 0)
        for ev in (self.E.LINE, self.E.JUMP, self.E.BRANCH_RIGHT, self.E.BRANCH_LEFT):
            self.M.register_callback(self.tool, ev, None)
        self.M.free_tool_id(self.tool)

    def test_enable_global_line_in_eq_slot(self):
        M, E, tool = self.M, self.E, self.tool
        events = []

        class Toggle:
            def __eq__(self, other):
                M.set_events(tool, E.LINE)
                return False

        def run(a):
            v = (a == 1)
            x = 1
            y = 2
            return x + y

        M.register_callback(
            tool, E.LINE,
            lambda c, ln: events.append(ln - c.co_firstlineno) if c is run.__code__ else None,
        )
        self.assertEqual(run(Toggle()), 3)
        self.assertEqual(events, [2, 3, 4])

    def test_enable_global_line_in_contains_getattr_add(self):
        M, E, tool = self.M, self.E, self.tool

        class Box:
            def __init__(self, mode):
                self.mode = mode

            def __contains__(self, item):
                if self.mode == 'contains':
                    M.set_events(tool, E.LINE)
                return True

            def __getattr__(self, name):
                if self.mode == 'getattr':
                    M.set_events(tool, E.LINE)
                return 10

            def __add__(self, other):
                if self.mode == 'add':
                    M.set_events(tool, E.LINE)
                return other + 1

        def run(b):
            r1 = (1 in b)
            r2 = b.val
            r3 = b + 5
            return (r1, r2, r3)

        for mode, want in (('contains', [2, 3, 4]), ('getattr', [3, 4]), ('add', [4])):
            with self.subTest(mode=mode):
                events = []
                M.set_events(tool, 0)
                M.register_callback(
                    tool, E.LINE,
                    lambda c, ln: events.append(ln - c.co_firstlineno) if c is run.__code__ else None,
                )
                self.assertEqual(run(Box(mode)), (True, 10, 6))
                self.assertEqual(events, want)

    def test_enable_local_events_mid_loop_across_slots_and_sorted_key(self):
        M, E, tool = self.M, self.E, self.tool
        log = []
        on = [False]

        def loop(objs, lim):
            s = 0
            for o in objs:
                s = o + s
                if o < lim: s += 1
                s += o[1]
                s += sorted([3, 1, 2], key=o)[0]
            return s

        F = loop.__code__.co_firstlineno

        class A:
            def __init__(self, v, w):
                self.v, self.w = v, w

            def hit(self, w):
                if self.w == w and not on[0]:
                    on[0] = True
                    M.set_local_events(tool, loop.__code__, E.LINE | E.JUMP)

            def __add__(self, o):
                self.hit(1)
                return self.v + o

            def __lt__(self, o):
                self.hit(2)
                return self.v < o

            def __getitem__(self, i):
                self.hit(3)
                return self.v * i

            def __call__(self, x):
                self.hit(4)
                return -x

        M.register_callback(tool, E.LINE, lambda c, l: log.append(l - F))
        M.register_callback(tool, E.JUMP, lambda c, a, b: log.append(-1))

        expected = {
            1: (300, [4, 5, 6, -1, 2, 3]),
            2: (299, [5, 6, -1, 2, 3, 4]),
            3: (298, [6, -1, 2, 3, 4, 5]),
            4: (297, [-1, 2, 3, 4, 5, 6]),
        }
        for w, (want_len, want_first6) in expected.items():
            with self.subTest(w=w):
                on[0] = False
                log.clear()
                loop([A(i % 7, w if i == 250 else 0) for i in range(300)], 3)
                M.set_local_events(tool, loop.__code__, 0)
                self.assertEqual(len(log), want_len)
                self.assertEqual(log[:6], want_first6)


class TestMonitoringEventsAndOffsetsParity(unittest.TestCase):
    """R4-Opus-5, R4-Opus-6, R4-Astra-4, R4-Astra-5: JUMP, LINE, BRANCH_*, RAISE parity."""

    def setUp(self):
        self.M = sys.monitoring
        self.E = self.M.events
        self.tool = 3
        self.M.use_tool_id(self.tool, 'test_iter43f_events')

    def tearDown(self):
        self.M.set_events(self.tool, 0)
        for ev in (self.E.LINE, self.E.JUMP, self.E.PY_START, self.E.PY_RESUME,
                   self.E.BRANCH_LEFT, self.E.BRANCH_RIGHT, self.E.CALL,
                   self.E.C_RAISE, self.E.RAISE):
            self.M.register_callback(self.tool, ev, None)
        self.M.free_tool_id(self.tool)

    def test_repro_05_no_spurious_jump_on_except_finally(self):
        M, E, tool = self.M, self.E, self.tool
        jumps = []

        def f(x):
            if x == 1:
                try:
                    r = 1 // 0
                except ZeroDivisionError:
                    r = -1
                finally:
                    pass
                return r
            return 0

        M.register_callback(
            tool, E.JUMP,
            lambda c, off, dst: jumps.append((off, dst)) if c is f.__code__ else None,
        )
        M.set_events(tool, E.JUMP)
        try:
            self.assertEqual(f(1), -1)
        finally:
            M.set_events(tool, 0)
        self.assertEqual(jumps, [])

    def test_repro_06_one_line_function_line_parity(self):
        M, E, tool = self.M, self.E, self.tool

        def one_line(): return 42
        def one_line_multi(): x = 1; return x
        def two_line():
            return 42

        # LINE only: one-line functions emit no LINE event; two_line emits its body line.
        lines = []
        M.register_callback(
            tool, E.LINE,
            lambda c, ln: lines.append((c.co_name, ln))
            if c in (one_line.__code__, one_line_multi.__code__, two_line.__code__) else None,
        )
        M.set_events(tool, E.LINE)
        try:
            one_line()
            one_line_multi()
            two_line()
        finally:
            M.set_events(tool, 0)
        self.assertEqual(lines, [('two_line', two_line.__code__.co_firstlineno + 1)])

        # LINE | PY_START: one-line functions DO emit their LINE event.
        lines.clear()
        M.register_callback(tool, E.PY_START, lambda c, off: None)
        M.set_events(tool, E.LINE | E.PY_START)
        try:
            one_line()
            one_line_multi()
            two_line()
        finally:
            M.set_events(tool, 0)
        self.assertEqual(
            lines,
            [
                ('one_line', one_line.__code__.co_firstlineno),
                ('one_line_multi', one_line_multi.__code__.co_firstlineno),
                ('two_line', two_line.__code__.co_firstlineno + 1),
            ],
        )

    def test_repro_4_branch_and_jump_destination_offsets(self):
        M, E, tool = self.M, self.E, self.tool

        def run(x):
            if x == -9223372036854775804:
                return 0, x
            elif x == -9223372036854775815:
                return 1, x
            else:
                return -1, x

        insts = list(dis.get_instructions(run))
        pop_jumps = [i for i in insts if i.opname == 'POP_JUMP_IF_FALSE']
        self.assertEqual(len(pop_jumps), 2)
        want_right = [(i.offset, i.argval) for i in pop_jumps]

        events = []
        M.register_callback(
            tool, E.BRANCH_RIGHT,
            lambda c, off, dst: events.append((off, dst)) if c is run.__code__ else None,
        )
        M.set_local_events(tool, run.__code__, E.BRANCH_RIGHT)
        try:
            self.assertEqual(run(999), (-1, 999))
        finally:
            M.set_local_events(tool, run.__code__, 0)
        self.assertEqual(events, want_right)

        # Also verify BRANCH_LEFT, FOR_ITER BRANCH_LEFT/BRANCH_RIGHT, and JUMP.
        def flow(x):
            if x == 1:
                y = x
            else:
                y = x + 1
            for i in [1]:
                y += i
            return y

        finsts = list(dis.get_instructions(flow))
        by_op = {i.opname: i for i in finsts}
        pj = by_op['POP_JUMP_IF_FALSE']
        fi = by_op['FOR_ITER']
        jf = by_op['JUMP_FORWARD']
        jb = by_op['JUMP_BACKWARD']
        not_taken_idx = next(idx for idx, i in enumerate(finsts) if i.offset > pj.offset)
        after_not_taken = finsts[not_taken_idx + 1].offset
        for_body = next(i.offset for i in finsts if i.offset > fi.offset)
        pop_iter_idx = next(idx for idx, i in enumerate(finsts) if i.opname == 'POP_ITER')
        after_pop_iter = finsts[pop_iter_idx + 1].offset

        got = []
        for name in ('BRANCH_LEFT', 'BRANCH_RIGHT', 'JUMP'):
            M.register_callback(
                tool, getattr(E, name),
                lambda c, off, dst, n=name: got.append((n, off, dst)) if c is flow.__code__ else None,
            )
        M.set_local_events(tool, flow.__code__, E.BRANCH_LEFT | E.BRANCH_RIGHT | E.JUMP)
        try:
            self.assertEqual(flow(1), 2)
            self.assertEqual(flow(2), 4)
        finally:
            M.set_local_events(tool, flow.__code__, 0)

        self.assertEqual(
            got,
            [
                ('BRANCH_LEFT', pj.offset, after_not_taken),
                ('JUMP', jf.offset, jf.argval),
                ('BRANCH_LEFT', fi.offset, for_body),
                ('JUMP', jb.offset, jb.argval),
                ('BRANCH_RIGHT', fi.offset, after_pop_iter),
                ('BRANCH_RIGHT', pj.offset, pj.argval),
                ('BRANCH_LEFT', fi.offset, for_body),
                ('JUMP', jb.offset, jb.argval),
                ('BRANCH_RIGHT', fi.offset, after_pop_iter),
            ],
        )

    def test_repro_5_raise_offset_on_failing_call_and_cached_ops(self):
        M, E, tool = self.M, self.E, self.tool

        def run():
            try:
                len(1)
            except TypeError:
                pass

        insts = list(dis.get_instructions(run))
        call_inst = next(i for i in insts if i.opname == 'CALL')
        # Upstream RAISE reports next_instr - 1 (last cache word of CALL).
        call_end = next(i.offset for i in insts if i.offset > call_inst.offset) - 2

        events = []
        for name in ('CALL', 'C_RAISE', 'RAISE'):
            M.register_callback(
                tool, getattr(E, name),
                lambda c, off, *a, n=name: events.append((n, off)) if c is run.__code__ else None,
            )
        M.set_local_events(tool, run.__code__, E.CALL | E.RAISE)
        try:
            run()
        finally:
            M.set_local_events(tool, run.__code__, 0)
        self.assertEqual(
            events,
            [('CALL', call_inst.offset), ('C_RAISE', call_inst.offset), ('RAISE', call_end)],
        )

        # Also check BINARY_OP, LOAD_ATTR, RAISE_VARARGS, LOAD_GLOBAL RAISE offsets.
        def ops(x):
            for idx in range(4):
                try:
                    if idx == 0:
                        1 / 0
                    elif idx == 1:
                        x.nope
                    elif idx == 2:
                        raise ValueError
                    elif idx == 3:
                        _nonexistent_iter43f_global  # noqa: F821
                except Exception:
                    pass

        op_insts = list(dis.get_instructions(ops))

        def last_cache_off(pred):
            idx = next(k for k, i in enumerate(op_insts) if pred(i))
            return op_insts[idx + 1].offset - 2

        want_offsets = [
            (last_cache_off(lambda i: i.opname == 'BINARY_OP'), 'ZeroDivisionError'),
            (last_cache_off(lambda i: i.opname == 'LOAD_ATTR'), 'AttributeError'),
            (last_cache_off(lambda i: i.opname == 'RAISE_VARARGS'), 'ValueError'),
            (last_cache_off(lambda i: i.opname == 'LOAD_GLOBAL' and i.argval == '_nonexistent_iter43f_global'), 'NameError'),
        ]
        got_raises = []
        M.register_callback(
            tool, E.RAISE,
            lambda c, off, exc: got_raises.append((off, type(exc).__name__)) if c is ops.__code__ else None,
        )
        M.set_local_events(tool, ops.__code__, E.RAISE)
        try:
            ops(1)
        finally:
            M.set_local_events(tool, ops.__code__, 0)
        self.assertEqual(got_raises, want_offsets)


if __name__ == '__main__':
    unittest.main()
