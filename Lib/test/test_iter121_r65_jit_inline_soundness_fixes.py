"""Regression tests for Round-65 Method JIT inline commit-tail & soundness fixes (Iter 121A)."""

import asyncio
from collections import deque
import gc
import sys
import unittest


class TestMode0CommitTailSideEntry(unittest.TestCase):
    """Opus R65 Bug 1: Mode-0 commit tail must reject side-entries into interior words."""

    def test_if_else_side_entry_into_multi_write_tail(self):
        class P:
            def __init__(self):
                self.x = self.z = self.w = 0

            def f(self, c, v):
                if c:
                    t = 1
                else:
                    self.x = v
                self.z = v
                self.w = v
                return self.w

        def drive(p, n):
            for i in range(n):
                c = (i & 1) == 0
                old = p.x
                r = p.f(c, i)
                want = (old if c else i, i, i, i)
                got = (p.x, p.z, p.w, r)
                self.assertEqual(got, want)

        p = P()
        for _ in range(25):
            drive(p, 200)

    def test_if_else_side_entry_into_trailing_getattr(self):
        class P:
            def __init__(self):
                self.x = 0
                self.w = 7

            def f(self, c, v):
                if c:
                    t = v + 1
                else:
                    self.x = v
                return self.w

        def drive(p, n):
            acc = 0
            for i in range(n):
                c = (i & 1) == 0
                old = p.x
                r = p.f(c, i)
                self.assertEqual(r, 7)
                self.assertEqual(p.x, old if c else i)
                acc += r
            return acc

        p = P()
        for _ in range(25):
            self.assertEqual(drive(p, 200), 1400)

    def test_if_elif_else_nested_side_entry_into_commit_tail(self):
        class Q:
            def __init__(self):
                self.a = self.b = self.c = self.d = 0

            def f(self, k, v):
                if k == 0:
                    tmp = v
                elif k == 1:
                    self.a = v
                else:
                    self.b = v
                self.c = v
                self.d = v
                return self.d

        def drive(q, n):
            for i in range(n):
                k = i % 3
                old_a, old_b = q.a, q.b
                r = q.f(k, i)
                want_a = i if k == 1 else old_a
                want_b = i if k == 2 else old_b
                self.assertEqual((q.a, q.b, q.c, q.d, r), (want_a, want_b, i, i, i))

        q = Q()
        for _ in range(25):
            drive(q, 180)

    def test_slots_side_entry_into_commit_tail(self):
        class S:
            __slots__ = ("x", "y", "z")

            def __init__(self):
                self.x = self.y = self.z = 0

            def f(self, c, v):
                if c:
                    t = 1
                else:
                    self.x = v
                self.y = v
                self.z = v
                return self.z

        def drive(s, n):
            for i in range(n):
                c = (i & 1) == 0
                old = s.x
                r = s.f(c, i)
                self.assertEqual((s.x, s.y, s.z, r), (old if c else i, i, i, i))

        s = S()
        for _ in range(25):
            drive(s, 200)

    def test_deque_commit_tail_with_branch_side_entry(self):
        class D:
            def __init__(self):
                self.q = deque()

            def push_maybe(self, c, v):
                if c:
                    return 0
                else:
                    self.q.append(v)
                return 1

            def push_or_skip(self, c, v):
                if c:
                    t = 1
                else:
                    self.q.append(v)
                return None

        def drive(d, n):
            for i in range(n):
                c = (i & 1) == 0
                r1 = d.push_maybe(c, i)
                self.assertEqual(r1, 0 if c else 1)
                r2 = d.push_or_skip(c, i)
                self.assertIsNone(r2)
                if not c:
                    self.assertEqual(d.q.popleft(), i)
                    self.assertEqual(d.q.popleft(), i)
            self.assertEqual(len(d.q), 0)

        d = D()
        for _ in range(25):
            drive(d, 150)

    def test_commit_tail_with_trailing_raise_arm(self):
        class R:
            def __init__(self):
                self.x = 0

            def f(self, c, v):
                if c:
                    self.x = v
                    return v
                raise ValueError("bad")

        def drive(r, n):
            for i in range(n):
                out = r.f(True, i)
                self.assertEqual(out, i)
                self.assertEqual(r.x, i)

        r = R()
        for _ in range(25):
            drive(r, 150)
        with self.assertRaises(ValueError):
            r.f(False, 999)

    def test_loop_and_branch_joining_into_commit_tail(self):
        class L:
            def __init__(self):
                self.x = self.y = 0

            def f(self, n, c, v):
                s = 0
                for j in range(n):
                    s += j
                if c:
                    t = s
                else:
                    self.x = v + s
                self.y = v + s
                return self.y

        def drive(obj):
            for i in range(120):
                c = (i & 1) == 0
                old_x = obj.x
                res = obj.f(3, c, i)
                want_y = i + 3
                want_x = old_x if c else want_y
                self.assertEqual((obj.x, obj.y, res), (want_x, want_y, want_y))

        obj = L()
        for _ in range(20):
            drive(obj)

    def test_nested_inline_callee_with_side_entry_commit_tail(self):
        class Inner:
            def __init__(self):
                self.x = self.z = self.w = 0

            def leaf(self, c, v):
                if c:
                    t = 1
                else:
                    self.x = v
                self.z = v
                self.w = v
                return self.w

            def mid(self, c, v):
                return self.leaf(c, v) + 1

        def drive(obj, n):
            for i in range(n):
                c = (i & 1) == 0
                old_x = obj.x
                r = obj.mid(c, i)
                self.assertEqual((obj.x, obj.z, obj.w, r),
                                 (old_x if c else i, i, i, i + 1))

        obj = Inner()
        for _ in range(25):
            drive(obj, 150)

    def test_clean_diamond_joining_at_commit_start(self):
        class D:
            def __init__(self):
                self.x = self.y = 0

            def f(self, c, v):
                if c:
                    a = v + 1
                else:
                    a = v + 2
                self.x = a
                self.y = a
                return self.y

        def drive(d, n):
            for i in range(n):
                c = (i & 1) == 0
                r = d.f(c, i)
                want = i + (1 if c else 2)
                self.assertEqual((d.x, d.y, r), (want, want, want))

        d = D()
        for _ in range(25):
            drive(d, 150)


class TestSoundnessFixes(unittest.TestCase):
    """Stress tests for the 6 R65 latent JIT & ceval soundness fixes."""

    def test_nested_sync_coro_inlining(self):
        async def leaf(x):
            return x + 1

        async def mid(x):
            a = await leaf(x)
            b = await leaf(a)
            return a + b

        async def top(n):
            total = 0
            for i in range(n):
                total += await mid(i)
            return total

        async def main():
            want = sum((i + 1) + (i + 2) for i in range(300))
            for _ in range(15):
                self.assertEqual(await top(300), want)

        asyncio.run(main())

    def test_dom_transfer_own_close_and_finalizers(self):
        closed = []

        class Box:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                closed.append(self.v)

        def step(out, flag, v):
            b = Box(v)
            if flag:
                out.append(b)
            # Local `b` is overwritten / closed while `out` may or may not
            # hold an extra dup'd reference.
            x = b.v
            b = None
            return x

        def drive():
            out = []
            acc = 0
            for i in range(250):
                acc += step(out, (i & 1) == 0, i)
            kept = len(out)
            out.clear()
            return acc, kept

        for _ in range(10):
            closed.clear()
            acc, kept = drive()
            gc.collect()
            self.assertEqual(acc, sum(range(250)))
            self.assertEqual(kept, 125)
            self.assertEqual(len(closed), 250)

    def test_pea_multi_guard_and_branch_scalar_replacement(self):
        class Pt:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def compute(n, mode):
            acc = 0
            for i in range(n):
                p = Pt(i, i + 1)
                if mode == 0:
                    acc += p.x + p.y
                elif mode == 1:
                    acc += p.x * 2 - p.y
                else:
                    acc += (p.x + 1) + (p.y - 1)
            return acc

        for _ in range(20):
            self.assertEqual(compute(150, 0), sum(2 * i + 1 for i in range(150)))
            self.assertEqual(compute(150, 1), sum(i - 1 for i in range(150)))
            self.assertEqual(compute(150, 2), sum(2 * i + 1 for i in range(150)))

    def test_deferred_close_observer_activation_pre_term(self):
        events = []

        def trace_fn(frame, event, arg):
            if event == "line":
                events.append(frame.f_lineno)
            return trace_fn

        class Arm:
            def __init__(self, arm):
                self.arm = arm

            def __del__(self):
                if self.arm:
                    sys.settrace(trace_fn)
                    sys._getframe(1).f_trace = trace_fn

        def target(flag, x):
            a = Arm(flag)
            a = None  # triggers __del__ -> observer before following branch/call
            if x > 0:
                return x + 1
            return x - 1

        try:
            for i in range(150):
                self.assertEqual(target(False, i), i + 1 if i > 0 else i - 1)
            events.clear()
            res = target(True, 42)
            sys.settrace(None)
            self.assertEqual(res, 43)
            self.assertGreaterEqual(len(events), 1)
        finally:
            sys.settrace(None)

    def test_rop_push_python_ex_del_mutates_callee_code(self):
        def alt(a, b=0):
            return ("alt", a, b)

        def make_callee():
            ns = {}
            exec("def fn(a, b=0):\n    return ('orig', a, b)\n", ns)
            return ns["fn"]

        class MutateCodeOnDel:
            def __init__(self, fn, new_code):
                self.fn = fn
                self.new_code = new_code

            def __del__(self):
                self.fn.__code__ = self.new_code

        def call_ex(fn, args, kw):
            return fn(*args, **kw)

        for i in range(80):
            fn = make_callee()
            # Trigger kw-dict fast path with a temporary value whose __del__
            # replaces fn.__code__ during rop_push_python_ex commit: teardown.
            def wrapper(fn, new_code):
                return call_ex(fn, (1,), {"b": 2})

            # Put MutateCodeOnDel in a temporary tuple element that dies during
            # caller operand teardown in rop_push_python_ex commit:.
            def trigger(fn, new_code):
                class KwVal:
                    def __del__(self):
                        fn.__code__ = new_code

                # Use a custom str subclass key? Even simpler: keep a KwVal as
                # an extra argument or in a fresh dict cleared during commit:.
                d = {"b": i}
                # Pass a tuple temporary containing a KwVal to a *args call?
                # Better: test both fixed-kw fast path and *args/**kwargs path
                # with a dead temporary bound in the caller expression.
                return fn(*(i,), **{"b": i + 1})

            # Directly trigger __del__ on a dict value via a temporary dict
            # where `fn` does not retain the value, or via a custom key/arg.
            def trigger_mutate(fn, new_code):
                class Key(str):
                    def __del__(self):
                        fn.__code__ = new_code

                k = Key("b")
                # Dense unicode-key dict (`str` subclass is PyUnicode_Check)
                # goes through rop_push_python_ex commit: where `ko` is closed
                # and drained before `call_commit(child)`!
                res = fn(*(i,), **{k: i + 1})
                return res

            r = trigger_mutate(fn, alt.__code__)
            self.assertEqual(r, ("orig", i, i + 1))
            # Next call sees the mutated code.
            self.assertEqual(fn(i, b=i + 1), ("alt", i, i + 1))


if __name__ == "__main__":
    unittest.main()
