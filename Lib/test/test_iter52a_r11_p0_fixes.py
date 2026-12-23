"""Regression tests for Round-11 P0/SEV-0 fixes (Track 52A)."""

import asyncio
from collections import deque
import sys
import unittest


_BAKED_GLOBAL_SENTINEL = 12345


class TestRegCfgDeadBlockUnderflow(unittest.TestCase):
    """Opus Bug #1: multi-block unreachable except regions must not underflow."""

    def test_for_try_pass_except_return(self):
        def f():
            for i in range(1):
                try:
                    pass
                except Exception:
                    return 1
            return 2

        self.assertEqual(f(), 2)

    def test_for_try_break_and_return_variants(self):
        def f_break():
            for i in range(3):
                try:
                    break
                except Exception:
                    return 1
            return 2

        def f_return():
            for i in range(3):
                try:
                    return 7
                except Exception:
                    break
            return 2

        def f_nested_for():
            for i in range(2):
                for j in range(2):
                    try:
                        pass
                    except ValueError:
                        return 1
            return 9

        self.assertEqual(f_break(), 2)
        self.assertEqual(f_return(), 7)
        self.assertEqual(f_nested_for(), 9)

    def test_with_and_async_with_try_pass(self):
        class CM:
            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

        class ACM:
            async def __aenter__(self):
                return self

            async def __aexit__(self, *args):
                return False

        def f_with():
            with CM():
                try:
                    pass
                except Exception:
                    return 1
            return 2

        async def f_async_with():
            async with ACM():
                try:
                    pass
                except Exception:
                    return 1
            return 3

        self.assertEqual(f_with(), 2)
        self.assertEqual(asyncio.run(f_async_with()), 3)

    def test_for_try_pass_except_star(self):
        def f():
            out = 4
            for i in range(1):
                try:
                    pass
                except* ValueError:
                    out = 1
            return out

        self.assertEqual(f(), 4)


class TestMonitoringBranchErrorAttribution(unittest.TestCase):
    """Opus Bug #2: committed branch/jump callback exceptions attribute to dest."""

    TOOL_ID = 3

    def _run_one_shot(self, fn, arg, event):
        M = sys.monitoring
        M.use_tool_id(self.TOOL_ID, "iter52a_branch_attr")
        fired = False

        def cb(code, off, dst):
            nonlocal fired
            if code is fn.__code__ and not fired:
                fired = True
                raise RuntimeError("br")

        M.register_callback(self.TOOL_ID, event, cb)
        M.set_events(self.TOOL_ID, event)
        try:
            try:
                return ("RET", fn(arg), fired)
            except RuntimeError as exc:
                return ("UNCAUGHT", str(exc), fired)
        finally:
            M.set_events(self.TOOL_ID, 0)
            M.register_callback(self.TOOL_ID, event, None)
            M.free_tool_id(self.TOOL_ID)

    def test_branch_right_into_and_out_of_try(self):
        E = sys.monitoring.events

        def g():
            return 1

        def into_try_truth(x):
            if x: y = 1
            try: return g()
            except RuntimeError: return 2

        def into_try_multiline(x):
            if x:
                y = 1
            try:
                return g()
            except RuntimeError:
                return 2

        def out_of_try_truth(x):
            try:
                if x: y = 1
            except RuntimeError: return 2
            return 3

        def into_try_cmp(x):
            if x == 1: y = 1
            try: return g()
            except RuntimeError: return 2

        def out_of_try_cmp(x):
            try:
                if x == 1: y = 1
            except RuntimeError: return 2
            return 3

        self.assertEqual(
            self._run_one_shot(into_try_truth, False, E.BRANCH_RIGHT),
            ("RET", 2, True),
        )
        self.assertEqual(
            self._run_one_shot(into_try_multiline, False, E.BRANCH_RIGHT),
            ("UNCAUGHT", "br", True),
        )
        self.assertEqual(
            self._run_one_shot(out_of_try_truth, False, E.BRANCH_RIGHT),
            ("UNCAUGHT", "br", True),
        )
        self.assertEqual(
            self._run_one_shot(into_try_cmp, 0, E.BRANCH_RIGHT),
            ("RET", 2, True),
        )
        self.assertEqual(
            self._run_one_shot(out_of_try_cmp, 0, E.BRANCH_RIGHT),
            ("UNCAUGHT", "br", True),
        )

    def test_branch_left_jump_and_foriter_exhaustion(self):
        E = sys.monitoring.events

        def g():
            return 1

        def bl_into_try(x):
            if x:
                try: return g()
                except RuntimeError: return 2
            return 3

        def bl_inside_try_pass(x):
            try:
                if x:
                    pass
            except RuntimeError:
                return 2
            return 3

        def jmp_into_try(x):
            if x:
                y = 1
            else:
                y = 2
            try: return g()
            except RuntimeError: return 2

        def jmp_out_of_try(x):
            while x:
                try:
                    x = 0
                    continue
                except RuntimeError:
                    return 2
            return 3

        def for_exhaust_into_try(seq):
            for _ in seq:
                pass
            try: return g()
            except RuntimeError: return 2

        def for_exhaust_out_of_try(seq):
            try:
                for _ in seq:
                    pass
            except RuntimeError:
                return 2
            return 3

        self.assertEqual(
            self._run_one_shot(bl_into_try, True, E.BRANCH_LEFT),
            ("RET", 2, True),
        )
        self.assertEqual(
            self._run_one_shot(bl_inside_try_pass, True, E.BRANCH_LEFT),
            ("RET", 2, True),
        )
        self.assertEqual(
            self._run_one_shot(jmp_into_try, True, E.JUMP),
            ("RET", 2, True),
        )
        self.assertEqual(
            self._run_one_shot(jmp_out_of_try, 1, E.JUMP),
            ("UNCAUGHT", "br", True),
        )
        self.assertEqual(
            self._run_one_shot(for_exhaust_into_try, (), E.BRANCH_RIGHT),
            ("RET", 2, True),
        )
        self.assertEqual(
            self._run_one_shot(for_exhaust_out_of_try, (), E.BRANCH_RIGHT),
            ("UNCAUGHT", "br", True),
        )


class TestFuncVersionClearedRejected(unittest.TestCase):
    """Astra Bug #1: FUNC_VERSION_CLEARED (1) must never be admitted."""

    def test_binary_method_unprepared_code_replacement(self):
        class A:
            def __add__(self, other):
                return other + 10

        def replacement(self):
            return 999

        def add(a, b):
            return a + b

        a = A()
        A.__add__.__defaults__ = (7,)
        for i in range(200):
            self.assertEqual(add(a, i), i + 10)
        A.__add__.__code__ = replacement.__code__
        with self.assertRaises(TypeError):
            add(a, 1)

    def test_binary_method_warmed_zero_arg_code_replacement(self):
        class A:
            def __add__(self, other):
                return other + 10

        def replacement():
            return 999

        self.assertEqual(replacement(), 999)

        def add(a, b):
            return a + b

        a = A()
        A.__add__.__defaults__ = (7,)
        for i in range(200):
            self.assertEqual(add(a, i), i + 10)
        A.__add__.__code__ = replacement.__code__
        with self.assertRaises(TypeError):
            add(a, 5)

    def test_binary_method_same_arity_code_replacement(self):
        class A:
            def __add__(self, other):
                return other + 10

        def replacement(self, other):
            return other + 1000

        def add(a, b):
            return a + b

        a = A()
        A.__add__.__defaults__ = (7,)
        for i in range(200):
            self.assertEqual(add(a, i), i + 10)
        A.__add__.__code__ = replacement.__code__
        self.assertEqual(add(a, 5), 1005)

    def test_call_exact_bound_poly_getitem_iter_cleared_version(self):
        def f1(x):
            return x + 1

        def f2(x):
            return x + 2

        def repl(x):
            return x + 100

        class Box:
            def meth(self, x):
                return x + 3

            def __getitem__(self, k):
                return k + 4

            def __iter__(self):
                yield 10
                yield 20

        def repl_m(self, x):
            return x + 300

        def repl_gi(self, k):
            return k + 400

        def repl_it(self):
            yield 99

        f1.__defaults__ = (0,)
        Box.meth.__defaults__ = (0,)
        Box.__getitem__.__defaults__ = (0,)
        Box.__iter__.__defaults__ = ()

        def run_exact(fn, n):
            s = 0
            for i in range(n):
                s += fn(i)
            return s

        def run_bound(obj, n):
            s = 0
            for i in range(n):
                s += obj.meth(i)
            return s

        def run_poly(fns, n):
            s = 0
            for i in range(n):
                s += fns[i & 1](i)
            return s

        def run_gi(obj, n):
            s = 0
            for i in range(n):
                s += obj[i]
            return s

        def run_it(obj):
            return list(obj)

        b = Box()
        for _ in range(40):
            run_exact(f1, 10)
            run_bound(b, 10)
            run_poly((f1, f2), 10)
            run_gi(b, 10)
            self.assertEqual(run_it(b), [10, 20])

        f1.__code__ = repl.__code__
        Box.meth.__code__ = repl_m.__code__
        Box.__getitem__.__code__ = repl_gi.__code__
        Box.__iter__.__code__ = repl_it.__code__

        self.assertEqual(run_exact(f1, 3), 303)
        self.assertEqual(run_bound(b, 3), 903)
        self.assertEqual(run_poly((f1, f2), 4), 210)
        self.assertEqual(run_gi(b, 3), 1203)
        self.assertEqual(run_it(b), [99])


class TestViterSnapshotSemantics(unittest.TestCase):
    """Astra Bug #2: mutable lists in adj_zip and slice must snapshot."""

    def test_adj_zip_flocals_clear_and_extend(self):
        class ClearTrigger:
            def __del__(self):
                sys._getframe(1).f_locals["a"].clear()

        class ExtendTrigger:
            def __del__(self):
                sys._getframe(1).f_locals["a"].extend([50, 60])

        def hot(trigger):
            a = [10, 20, 30, 40]
            res = []
            for x, y in zip(a[:-1], a[1:]):
                trigger = None
                res.append((x, y))
            return res

        for _ in range(2000):
            hot(None)
        expected = [(10, 20), (20, 30), (30, 40)]
        self.assertEqual(hot(ClearTrigger()), expected)
        self.assertEqual(hot(ExtendTrigger()), expected)

    def test_adj_zip_pure_numeric_body_loop_target_del(self):
        class ClearTrigger:
            def __del__(self):
                fr = sys._getframe(1)
                if "a" in fr.f_locals:
                    fr.f_locals["a"].clear()

        def hot(x):
            a = [10, 20, 30, 40]
            s = 0
            for x, y in zip(a[:-1], a[1:]):
                s += x + y
            return s

        for _ in range(2000):
            hot(0)
        self.assertEqual(hot(ClearTrigger()), 150)

    def test_slice_flocals_mutation(self):
        class MutateTrigger:
            def __del__(self):
                sys._getframe(1).f_locals["a"][:] = [999]

        def hot(trigger):
            a = [10, 20, 30, 40, 50]
            res = []
            for x in a[1:-1]:
                trigger = None
                res.append(x)
            return res

        for _ in range(2000):
            hot(None)
        self.assertEqual(hot(MutateTrigger()), [20, 30, 40])

    def test_immutable_tuple_and_str_fast_paths(self):
        def sum_adj(t):
            s = 0
            for x, y in zip(t[:-1], t[1:]):
                s += x * y
            return s

        def collect_slice(s):
            out = []
            for ch in s[1:-1]:
                out.append(ch)
            return out

        for _ in range(500):
            self.assertEqual(sum_adj((2, 3, 5, 7)), 6 + 15 + 35)
            self.assertEqual(collect_slice("abcdef"), ["b", "c", "d", "e"])
            self.assertEqual(collect_slice((1, 2, 3, 4)), [2, 3])


class TestInlineVframeDrainGuards(unittest.TestCase):
    """Astra Bug #3: Mode-0 param writes and all Mode-1 NODRAIN closes drain in callee."""

    def test_builtin_len_param_overwrite_and_flocals_mutation(self):
        seen = []
        armed = False

        class Victim:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_locals.get("stage")))
                    if fr.f_code.co_name == "inner":
                        fr.f_locals["stage"] = 40

        def inner(x, seq):
            stage = 1
            x = len(seq)
            stage += 1
            return x + stage

        def hot(box, seq, n):
            acc = 0
            for _ in range(n):
                acc += inner(box.pop(), seq)
            return acc

        seq = [1, 2, 3]
        for _ in range(500):
            hot([None] * 10, seq, 10)
        armed = True
        self.assertEqual(hot([Victim()], seq, 1), 44)
        self.assertEqual(seen, [("inner", 1)])

    def test_builtin_len_monitoring_armed_in_del(self):
        m, E, tid = sys.monitoring, sys.monitoring.events, 3
        ev = []
        armed = False

        class Victim:
            def __del__(self):
                if armed:
                    ev.append(("DEL", sys._getframe(1).f_code.co_name))
                    m.set_events(tid, E.LINE | E.PY_RETURN)

        def inner(x, seq):
            stage = 1
            x = len(seq)
            stage += 1
            return x + stage

        def hot(box, seq, n):
            acc = 0
            for _ in range(n):
                acc += inner(box.pop(), seq)
            return acc

        m.use_tool_id(tid, "iter52a_b3_mon")
        m.register_callback(
            tid, E.LINE,
            lambda c, l: ev.append(("L", l - c.co_firstlineno)) if c is inner.__code__ else None,
        )
        m.register_callback(
            tid, E.PY_RETURN,
            lambda c, o, v: ev.append(("R", v)) if c is inner.__code__ else None,
        )
        try:
            seq = [1, 2, 3]
            for _ in range(500):
                hot([None] * 10, seq, 10)
            armed = True
            self.assertEqual(hot([Victim()], seq, 1), 5)
            self.assertEqual(ev, [("DEL", "inner"), ("L", 3), ("L", 4), ("R", 5)])
        finally:
            armed = False
            m.set_events(tid, 0)
            m.free_tool_id(tid)

    def test_truth_slot_deque_and_branch(self):
        seen = []
        armed = False

        class Victim:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_locals.get("stage")))

        def inner_val(x, dq):
            stage = 1
            x = not dq
            stage += 1
            return (1 if x else 0) + stage

        def hot_val(box, dq, n):
            acc = 0
            for _ in range(n):
                acc += inner_val(box.pop(), dq)
            return acc

        dq = deque([1, 2])
        for _ in range(500):
            hot_val([None] * 10, dq, 10)
        armed = True
        self.assertEqual(hot_val([Victim()], dq, 1), 2)
        self.assertEqual(seen, [("inner_val", 1)])

    def test_baked_global_truth_plain_pointer_slot_and_generic_ops(self):
        seen = []
        armed = False

        class Victim:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_locals.get("stage")))

        class Plain:
            pass

        def inner_global(x):
            stage = 1
            x = _BAKED_GLOBAL_SENTINEL
            stage += 1
            return x + stage

        def inner_plain(x, obj):
            stage = 1
            x = not obj
            stage += 1
            return (1 if x else 0) + stage

        def inner_ptrslot(x, sl):
            stage = 1
            x = sl.start
            stage += 1
            return x + stage

        def inner_add(x, a):
            stage = 1
            x = a + 1
            stage += 1
            return x + stage

        def inner_getitem(x, seq):
            stage = 1
            x = seq[0]
            stage += 1
            return x + stage

        def hot_global(box, n):
            acc = 0
            for _ in range(n):
                acc += inner_global(box.pop())
            return acc

        def hot_plain(box, obj, n):
            acc = 0
            for _ in range(n):
                acc += inner_plain(box.pop(), obj)
            return acc

        def hot_ptrslot(box, sl, n):
            acc = 0
            for _ in range(n):
                acc += inner_ptrslot(box.pop(), sl)
            return acc

        def hot_add(box, a, n):
            acc = 0
            for _ in range(n):
                acc += inner_add(box.pop(), a)
            return acc

        def hot_getitem(box, seq, n):
            acc = 0
            for _ in range(n):
                acc += inner_getitem(box.pop(), seq)
            return acc

        p = Plain()
        sl = slice(3, 10)
        seq = [3, 4]
        for _ in range(500):
            hot_global([None] * 10, 10)
            hot_plain([None] * 10, p, 10)
            hot_ptrslot([None] * 10, sl, 10)
            hot_add([None] * 10, 2, 10)
            hot_getitem([None] * 10, seq, 10)

        armed = True
        self.assertEqual(hot_global([Victim()], 1), _BAKED_GLOBAL_SENTINEL + 2)
        self.assertEqual(hot_plain([Victim()], p, 1), 2)
        self.assertEqual(hot_ptrslot([Victim()], sl, 1), 5)
        self.assertEqual(hot_add([Victim()], 2, 1), 5)
        self.assertEqual(hot_getitem([Victim()], seq, 1), 5)
        self.assertEqual(
            seen,
            [
                ("inner_global", 1),
                ("inner_plain", 1),
                ("inner_ptrslot", 1),
                ("inner_add", 1),
                ("inner_getitem", 1),
            ],
        )

    def test_set_contains_temp_set_drain(self):
        seen = []
        armed = False

        class Victim:
            def __del__(self):
                if armed:
                    fr = sys._getframe(1)
                    seen.append((fr.f_code.co_name, fr.f_locals.get("stage")))

        def inner_set(box, k):
            stage = 1
            if k in {box.pop(), "hit"}:
                stage += 10
            return stage

        def hot_set(box, k, n):
            acc = 0
            for _ in range(n):
                acc += inner_set(box, k)
            return acc

        for _ in range(500):
            hot_set([None] * 10, "hit", 10)
        armed = True
        self.assertEqual(hot_set([Victim()], "hit", 1), 11)
        self.assertEqual(seen, [("inner_set", 1)])


if __name__ == "__main__":
    unittest.main()
