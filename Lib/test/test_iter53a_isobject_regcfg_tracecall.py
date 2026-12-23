"""Regression tests for Track 53A (Iter 53):
1. val.IsObject(PyValue_NULL) missing val.Present guard in Method JIT
   dom_transfer / licm / expand.
2. Unreachable except/except* handlers containing await, yield from, for,
   or comprehensions failing regcfg/ir_assemble completion validation.
3. Trace JIT residual Python calls (Call, CallKw, CallEx) retaining caller
   argument references across the call and deferring synchronous __del__.
"""

import sys
import unittest


def _drive_coro(coro):
    try:
        while True:
            coro.send(None)
    except StopIteration as e:
        return e.value


class TestValIsObjectNullGuard(unittest.TestCase):
    def test_async_for_external_entry_null_slot_rcv(self):
        # Opus Bug #1: dom_transfer external-entry adapter guarded val.IsObject
        # without val.Present on slot_rcv when entering async-for resume block.
        async def ag(n):
            for i in range(n):
                yield i

        class AIt:
            def __init__(self, n):
                self.n = n
                self.i = 0

            def __aiter__(self):
                return self

            async def __anext__(self):
                if self.i >= self.n:
                    raise StopAsyncIteration
                self.i += 1
                return self.i

        async def main(use_ait):
            t = 0
            for j in range(20):
                src = AIt(j % 4) if use_ait and j % 3 == 0 else ag(j % 6)
                async for v in src:
                    t += v
                t += sum([x async for x in ag(j % 3)])
            return t

        for _ in range(100):
            _drive_coro(main(False))
        self.assertEqual(_drive_coro(main(True)), 76)

    def test_unbound_local_at_inlined_and_leaf_call_sites(self):
        # Exercises expand.c leaf/planned call entry guards when a local slot
        # holding the callable is unbound (PyValue_NULL).
        def leaf(x):
            return x + 1

        def caller(use_fn, n):
            acc = 0
            for i in range(n):
                if use_fn:
                    fn = leaf
                acc += fn(i)
            return acc

        for _ in range(300):
            self.assertEqual(caller(True, 5), 15)
        with self.assertRaises(UnboundLocalError):
            caller(False, 1)

    def test_unbound_local_at_tuple2_return_site(self):
        # Exercises expand.c t2_emit_unpack_value guard when ret_slot is an
        # unbound local (PyValue_NULL).
        def ret_pair(bound, x):
            if bound:
                pair = (x, x + 1)
            return pair

        def driver(bound, n):
            s = 0
            for i in range(n):
                a, b = ret_pair(bound, i)
                s += a + b
            return s

        for _ in range(300):
            self.assertEqual(driver(True, 4), 16)
        with self.assertRaises(UnboundLocalError):
            driver(False, 1)

    def test_licm_mv2d_preheader_unbound_local(self):
        # Exercises licm.c mv2d preheader guard when mv_slot is unbound.
        def sum2d(bound, n):
            if bound:
                mv = memoryview(bytearray(16)).cast("B", shape=(4, 4))
            total = 0
            for i in range(n):
                total += mv[i & 3, 0]
            return total

        for _ in range(300):
            self.assertEqual(sum2d(True, 4), 0)
        self.assertEqual(sum2d(False, 0), 0)
        with self.assertRaises(UnboundLocalError):
            sum2d(False, 1)


class TestRegCfgDeadHandlers(unittest.TestCase):
    def test_dead_except_await_in_for(self):
        # Opus Bug #2a
        async def noop():
            return None

        async def f():
            for _ in range(2):
                try:
                    pass
                except Exception:
                    await noop()
            return "end"

        self.assertEqual(_drive_coro(f()), "end")

    def test_dead_except_yield_from_in_for(self):
        def f():
            for _ in range(2):
                try:
                    pass
                except Exception:
                    yield from ()
            return "end"

        g = f()
        with self.assertRaises(StopIteration) as cm:
            next(g)
        self.assertEqual(cm.exception.value, "end")

    def test_dead_except_for_in_for_with(self):
        # Opus Bug #2b
        class CM:
            def __enter__(self):
                return self

            def __exit__(self, *a):
                return False

        def f():
            for _ in range(2):
                with CM():
                    try:
                        pass
                    except Exception:
                        for q in range(3):
                            _ = q
            return "end"

        self.assertEqual(f(), "end")

    def test_dead_except_and_except_star_comprehension_nested_loops(self):
        # Astra Bug #1a & #1b
        def f_except(xs):
            for x in xs:
                for y in xs:
                    try:
                        pass
                    except ValueError:
                        _ = [i for i in xs]
            return "ok-except"

        def f_except_star(xs):
            for x in xs:
                for y in xs:
                    try:
                        pass
                    except* ValueError:
                        _ = [i for i in xs]
            return "ok-except-star"

        def f_triple_nested(xs):
            for a in xs:
                for b in xs:
                    for c in xs:
                        try:
                            pass
                        except (ValueError, TypeError):
                            _ = {i: [j for j in xs] for i in xs}
            return "ok-triple"

        self.assertEqual(f_except([1, 2]), "ok-except")
        self.assertEqual(f_except_star([1, 2]), "ok-except-star")
        self.assertEqual(f_triple_nested([1]), "ok-triple")

    def test_live_except_await_yield_from_for_and_comp_still_work(self):
        async def bump(v):
            return v + 10

        async def live_async():
            out = []
            for i in range(2):
                try:
                    raise ValueError(i)
                except ValueError:
                    out.append(await bump(i))
            return out

        def live_gen():
            for i in range(2):
                try:
                    raise ValueError(i)
                except ValueError:
                    yield from [i, i + 1]

        def live_comp(xs):
            out = []
            for x in xs:
                for y in xs:
                    try:
                        raise ValueError((x, y))
                    except ValueError:
                        out.append([i + x + y for i in xs])
            return out

        self.assertEqual(_drive_coro(live_async()), [10, 11])
        self.assertEqual(list(live_gen()), [0, 1, 1, 2])
        self.assertEqual(live_comp([1, 2]), [[3, 4], [4, 5], [4, 5], [5, 6]])


class TestTraceResidualCallOwnership(unittest.TestCase):
    def test_residual_call_synchronous_del_and_frame_mutation(self):
        # Opus Bug #3a: residual Call must steal temp arg ownership before
        # entering the Python callee so x = 0 triggers D.__del__ inside k.
        log = []

        class D:
            __slots__ = ("n",)

            def __init__(self, n):
                self.n = n

            def __del__(self):
                fr = sys._getframe(1)
                log.append((fr.f_code.co_name, fr.f_locals.get("stage")))
                if fr.f_code.co_name == "k":
                    fr.f_locals["stage"] = 40

        def k(x):
            for _ in range(2):
                pass
            stage = 1
            x = 0
            stage += 1
            return stage

        def drive(n):
            acc = 0
            for i in range(n):
                acc += k(D(i))
            return acc

        res = 0
        for _ in range(10):
            log.clear()
            res = drive(400)
        self.assertEqual(res, 16400)
        self.assertEqual(log[:4], [("k", 1)] * 4)
        self.assertEqual(len(log), 400)

    def test_residual_callkw_and_callex_synchronous_del(self):
        # Opus Bug #3b: CallKw and CallEx residual Python calls.
        log = []

        class D:
            def __init__(self, n):
                self.n = n

            def __del__(self):
                log.append(("del", self.n))

        def k(x, *, y=0):
            for _ in range(2):
                pass
            log.append("mid")
            x = 0
            log.append("after")

        def kx(*a, **kw):
            for _ in range(2):
                pass
            log.append("mid")
            a = 0
            kw = 0
            log.append("after")

        def drive_kw(n):
            for i in range(n):
                k(D(i), y=1)

        def drive_ex_tuple(n):
            for i in range(n):
                kx(*(D(i),))

        def drive_ex_list_and_kw(n):
            for i in range(n):
                kx(*[D(i)], **{"y": D(i + 1000)})

        for fn in (drive_kw, drive_ex_tuple):
            for _ in range(8):
                log.clear()
                fn(250)
            self.assertEqual(log[3:6], ["mid", ("del", 1), "after"])

        for _ in range(8):
            log.clear()
            drive_ex_list_and_kw(200)
        self.assertEqual(
            log[4:8],
            ["mid", ("del", 1), ("del", 1001), "after"],
        )

    def test_residual_bound_method_and_mixed_megamorphic_callables(self):
        log = []

        class D:
            def __init__(self, tag):
                self.tag = tag

            def __len__(self):
                log.append(("len", self.tag))
                return 1

            def __del__(self):
                log.append(("del", self.tag))

        class Box:
            def m(self, x):
                for _ in range(2):
                    pass
                log.append("in-m")
                x = 0
                log.append("after-m")
                return 1

        def py_fn(x):
            for _ in range(2):
                pass
            log.append("in-py")
            x = 0
            log.append("after-py")
            return 2

        box = Box()

        def drive_method(n):
            acc = 0
            for i in range(n):
                acc += box.m(D(i))
            return acc

        def drive_mixed(fns, n):
            acc = 0
            for i in range(n):
                acc += fns[i & 1](D(i))
            return acc

        for _ in range(6):
            log.clear()
            self.assertEqual(drive_method(200), 200)
        self.assertEqual(log[3:6], ["in-m", ("del", 1), "after-m"])

        fns = (py_fn, len)
        for _ in range(6):
            log.clear()
            self.assertEqual(drive_mixed(fns, 200), 300)
        # Even i -> py_fn: __del__ runs between in-py and after-py.
        # Odd i -> len (C builtin): __del__ runs after __len__ returns.
        self.assertEqual(
            log[:5],
            ["in-py", ("del", 0), "after-py", ("len", 1), ("del", 1)],
        )

    def test_residual_python_call_errors_retire_temps(self):
        destroyed = []

        class D:
            def __init__(self, n):
                self.n = n

            def __del__(self):
                destroyed.append(self.n)

        def callee(x):
            for _ in range(2):
                pass
            if x.n == 150:
                raise ValueError("boom")
            return x.n

        def drive(n):
            total = 0
            errors = 0
            for i in range(n):
                try:
                    if i == 175:
                        callee(D(i), 99)  # TypeError on binding
                    else:
                        total += callee(D(i))
                except (ValueError, TypeError):
                    errors += 1
            return total, errors

        for _ in range(3):
            destroyed.clear()
            total, errors = drive(200)
            self.assertEqual(errors, 2)
            self.assertEqual(len(destroyed), 200)
            self.assertEqual(destroyed[150], 150)
            self.assertEqual(destroyed[175], 175)


if __name__ == "__main__":
    unittest.main()
