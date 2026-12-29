"""Comprehensive tests for Iter 26E:
  1. Neon #26 F2: CO_COROUTINE hot yield/return paths (interp_bid, dec_bid,
     interp_commit_bid, widened Return.GeneratorEmpty threshold n_nonconst <= 6
     & nfixed <= 12, unused discard-slot elision) restoring asyncio.Queue.put/get
     inline Return.GeneratorEmpty while keeping <genexpr>s compact.
  2. Call.PolyExact PIC unification onto _PyJitIntrinsic_EmitPicLadder.
  3. Inline int/float fast path in tuple_richcompare and richcompare_exit
     (heapq, sorted, bisect, NaN identity/inequality, -0.0, int51/float, bool,
     big ints, custom subclasses).
  4. Size/loop-free & hot-code pressure policy in Python/jit/core/policy.c.
  5. Lean dict.setdefault / defaultdict fast path (str & inline int keys) and
     CallKw initialize_locals / eval_frame_push_and_init_code fast paths.
"""

import argparse
import bisect
import collections
import gc
import heapq
import math
import re
import textwrap
import traceback
import unittest
import weakref

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
AVAILABLE = hasattr(_testinternalcapi, "jit_unit")


def run_jit(code, *, extra_args=(), extra_env=None):
    env = {
        "PYTHON_JIT": "on",
        "PYTHON_TRACE": "off",
        "__isolated": False,
    }
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(
        *extra_args, "-c", textwrap.dedent(code), **env
    )
    return res.out.decode(), res.err.decode()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter26ECoroRepairF2(unittest.TestCase):

    def test_asyncio_queue_put_get_inline_return_and_compact_genexpr(self):
        out, err = run_jit(
            """
            import asyncio

            def check_genexpr(xs):
                return any(x > 1000 for x in xs)

            async def drive(q, n):
                total = 0
                for i in range(n):
                    c1 = q.put(i)
                    await c1
                    c2 = q.get()
                    total += await c2
                return total

            async def main():
                q = asyncio.Queue(maxsize=4)
                assert await drive(q, 1200) == sum(range(1200))
                xs = list(range(20))
                for _ in range(1200):
                    assert not check_genexpr(xs)
                print("QUEUE_IR_OK")

            asyncio.run(main())
            """,
            extra_env={
                "PYTHON_JIT_WARMUP": "200",
                "PYTHON_METHOD_DUMP": "ir",
                "PYTHON_METHOD_FILTER": "Queue.",
            },
        )
        self.assertEqual(out.strip(), "QUEUE_IR_OK")
        # Both Queue.put and Queue.get must compile with inline
        # Return.GeneratorEmpty (cold gen_return fallback + CloseCompletedReceiver).
        put_idx = err.find("[method-jit] Queue.put ")
        get_idx = err.find("[method-jit] Queue.get ")
        self.assertNotEqual(put_idx, -1, f"Queue.put missing from dump:\n{err}")
        self.assertNotEqual(get_idx, -1, f"Queue.get missing from dump:\n{err}")

        def section(start):
            nxt = err.find("[method-jit] ", start + 1)
            return err[start:] if nxt == -1 else err[start:nxt]

        for name, start in (("Queue.put", put_idx), ("Queue.get", get_idx)):
            sec = section(start)
            self.assertIn("own.CloseCompletedReceiver", sec,
                          f"{name} missing inline Return.GeneratorEmpty")
            self.assertRegex(
                sec, r"B\d+ \[cold\] .*?-> gen_return\(w\d+ val=%\d+ empty=1\)",
                f"{name} should only keep gen_return as cold fallback",
            )

    def test_async_broker_task_driver_and_discard_slot_finalization(self):
        out, _ = run_jit(
            """
            import asyncio, gc, weakref

            finalized = []

            class Payload:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            # Coroutine with 5 locals (within widened CO_COROUTINE inline limit)
            # AND a discarded expression writing to the frame's discard slot!
            def make_discarded(tag):
                return Payload(("discard", tag))

            async def coro_with_discard(a, b, c, tag):
                # Discard statement populates the frame's discard slot.
                make_discarded(tag)
                d = a + b
                e = d + c
                return e

            # Coroutine with unused discard slot driven by C Task._step()
            # (FRAME_OWNED_BY_INTERPRETER) and Python await (Send.Gen).
            async def broker_producer(q, n):
                for i in range(n):
                    await q.put(Payload(("msg", i)))
                await q.put(None)

            async def broker_consumer(q):
                acc = 0
                while True:
                    item = await q.get()
                    if item is None:
                        return acc
                    acc += item.tag[1]

            async def drive_c_send_and_await():
                # 1. Multi-task asyncio.Queue broker (exercises C Task._step()
                #    INTERPRETER yields and returns + heap-object dec_bid)
                q = asyncio.Queue(maxsize=4)
                p = asyncio.create_task(broker_producer(q, 600))
                c = asyncio.create_task(broker_consumer(q))
                res = await c
                await p
                assert res == sum(range(600)), res

                # 2. Coroutine with used discard slot (must finalize discarded obj!)
                acc = 0
                for i in range(1300):
                    coro = coro_with_discard(i, 1, 2, i)
                    acc += await coro
                assert acc == sum(i + 3 for i in range(1300)), acc

                # 3. Direct C coro.send(None) (FRAME_OWNED_BY_INTERPRETER
                #    -> interp_commit_bid)
                c_acc = 0
                for i in range(400):
                    coro = coro_with_discard(i, 2, 3, 10000 + i)
                    try:
                        coro.send(None)
                        assert False, "expected StopIteration"
                    except StopIteration as stop:
                        c_acc += stop.value
                assert c_acc == sum(i + 5 for i in range(400)), c_acc

            asyncio.run(drive_c_send_and_await())
            gc.collect()
            msg_dels = sum(1 for k, _ in finalized if k == "msg")
            disc_dels = sum(1 for k, _ in finalized if k == "discard")
            assert msg_dels == 600, msg_dels
            assert disc_dels == 1700, disc_dels

            # 4. Sync generator yielding heap objects overwriting heap consumer
            #    slots (exercises hot dec_bid + shared commit_bid + refcnt==1 bail)
            gen_dels = []

            class GenItem:
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    gen_dels.append(self.v)

            def heap_gen(n):
                for i in range(n):
                    yield GenItem(i)

            def consume_heap_gen(n):
                tot = 0
                for obj in heap_gen(n):
                    tot += obj.v
                return tot

            for _ in range(120):
                assert consume_heap_gen(20) == sum(range(20))
            gc.collect()
            assert len(gen_dels) == 120 * 20, len(gen_dels)
            print("BROKER_F2_OK")
            """
        )
        self.assertEqual(out.strip(), "BROKER_F2_OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter26ECallPolyExactPic(unittest.TestCase):

    def test_poly_exact_pic_ladder_1_to_5_ways_and_rebind(self):
        out, _ = run_jit(
            """
            import traceback

            def f0(x):
                return x + 1

            def f1(x):
                return x * 2

            def f2(x):
                return x - 3

            def f3(x):
                return x * 3 + 5

            def f4(x):
                return x ^ 7

            def f_raise(x):
                raise ValueError(f"boom:{x}")

            def dispatch_2(fns, n):
                s = 0
                for i in range(n):
                    s += fns[i & 1](i)
                return s

            def dispatch_3(fns, n):
                s = 0
                for i in range(n):
                    s += fns[i % 3](i)
                return s

            def dispatch_4(fns, n):
                s = 0
                for i in range(n):
                    s += fns[i & 3](i)
                return s

            def dispatch_5(fns, n):
                s = 0
                for i in range(n):
                    s += fns[i % 5](i)
                return s

            # Warm 2-, 3-, 4-, and 5-way (4-way PIC + cold miss) call sites
            for _ in range(5):
                assert dispatch_2((f0, f1), 400) == sum((f0, f1)[i & 1](i) for i in range(400))
                assert dispatch_3((f0, f1, f2), 400) == sum((f0, f1, f2)[i % 3](i) for i in range(400))
                assert dispatch_4((f0, f1, f2, f3), 400) == sum((f0, f1, f2, f3)[i & 3](i) for i in range(400))
                assert dispatch_5((f0, f1, f2, f3, f4), 400) == sum((f0, f1, f2, f3, f4)[i % 5](i) for i in range(400))

            # Verify exception propagation from cold miss after 4-way PIC
            try:
                dispatch_4((f0, f1, f2, f_raise), 10)
                assert False, "expected ValueError"
            except ValueError as exc:
                assert str(exc) == "boom:3"
                frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                assert frames[-2:] == ["dispatch_4", "f_raise"], frames

            # Mutate __code__ on one PIC way (invalidates func_version!)
            orig_code = f2.__code__
            try:
                f2.__code__ = f3.__code__
                got = dispatch_4((f0, f1, f2, f3), 40)
                exp = sum((f0, f1, f3, f3)[i & 3](i) for i in range(40))
                assert got == exp, (got, exp)
            finally:
                f2.__code__ = orig_code

            # Also verify bound-method polymorphism (self present)
            class A:
                def m(self, x): return x + 10
            class B:
                def m(self, x): return x + 20
            class C:
                def m(self, x): return x + 30
            class D:
                def m(self, x): return x + 40

            def dispatch_methods(objs, n):
                s = 0
                for i in range(n):
                    s += objs[i & 3].m(i)
                return s

            objs = (A(), B(), C(), D())
            for _ in range(5):
                assert dispatch_methods(objs, 400) == sum(i + 10 * ((i & 3) + 1) for i in range(400))
            print("POLY_PIC_OK")
            """
        )
        self.assertEqual(out.strip(), "POLY_PIC_OK")


class TestIter26ETupleRichCompare(unittest.TestCase):

    def _check_all_ops(self, a, b, *, eq, lt, gt, le=None, ge=None):
        if le is None:
            le = lt or eq
        if ge is None:
            ge = gt or eq
        self.assertIs(a == b, eq, f"{a!r} == {b!r}")
        self.assertIs(a != b, not eq, f"{a!r} != {b!r}")
        self.assertIs(a < b, lt, f"{a!r} < {b!r}")
        self.assertIs(a <= b, le, f"{a!r} <= {b!r}")
        self.assertIs(a > b, gt, f"{a!r} > {b!r}")
        self.assertIs(a >= b, ge, f"{a!r} >= {b!r}")

    def test_inline_int_float_and_mixed_comparisons(self):
        # Inline ints including int51 boundaries
        lo = -(1 << 50)
        hi = (1 << 50) - 1
        self._check_all_ops((lo, 0), (lo, 0), eq=True, lt=False, gt=False)
        self._check_all_ops((lo, 0), (lo, 1), eq=False, lt=True, gt=False)
        self._check_all_ops((hi, 1), (hi, 0), eq=False, lt=False, gt=True)
        self._check_all_ops((lo,), (hi,), eq=False, lt=True, gt=False)

        # Inline floats, -0.0 == 0.0, +/-inf
        self._check_all_ops((-0.0,), (0.0,), eq=True, lt=False, gt=False)
        self._check_all_ops((-0.0, 1), (0.0, 2), eq=False, lt=True, gt=False)
        self._check_all_ops((-0.0, 2), (0.0, 1), eq=False, lt=False, gt=True)
        self._check_all_ops((float("-inf"), 1), (float("inf"), 0),
                            eq=False, lt=True, gt=False)
        self._check_all_ops((float("inf"), 1), (float("inf"), 2),
                            eq=False, lt=True, gt=False)

        # Mixed inline int and inline float (exact int51 -> double conversion)
        self._check_all_ops((1, 2.0), (1.0, 2), eq=True, lt=False, gt=False)
        self._check_all_ops((0, 1), (-0.0, 2), eq=False, lt=True, gt=False)
        self._check_all_ops((hi,), (float(hi),), eq=True, lt=False, gt=False)
        self._check_all_ops((hi,), (float(1 << 50),), eq=False, lt=True, gt=False)
        self._check_all_ops((lo,), (float(lo),), eq=True, lt=False, gt=False)

        # Unequal lengths & empty tuples
        self._check_all_ops((), (), eq=True, lt=False, gt=False)
        self._check_all_ops((), (0,), eq=False, lt=True, gt=False)
        self._check_all_ops((1.0, 2), (1, 2.0, 0), eq=False, lt=True, gt=False)
        self._check_all_ops((1.0, 2, -1), (1, 2.0), eq=False, lt=False, gt=True)

    def test_nan_bool_bigint_and_custom_semantics(self):
        # Same NaN object: identity implies equality in Python containers!
        nan = float("nan")
        self._check_all_ops((nan,), (nan,), eq=True, lt=False, gt=False)
        self._check_all_ops((nan, 1), (nan, 2), eq=False, lt=True, gt=False)
        self._check_all_ops((nan, 2.0), (nan, 1.0), eq=False, lt=False, gt=True)

        # Distinct NaN objects: not identical, never equal or ordered!
        n1 = float("nan")
        n2 = float("nan")
        assert n1 is not n2
        self._check_all_ops((n1,), (n2,), eq=False, lt=False, gt=False, le=False, ge=False)
        self._check_all_ops((n1, 1), (n2, 2), eq=False, lt=False, gt=False, le=False, ge=False)
        self._check_all_ops((n1,), (1.0,), eq=False, lt=False, gt=False, le=False, ge=False)
        self._check_all_ops((1.0,), (n1,), eq=False, lt=False, gt=False, le=False, ge=False)
        self._check_all_ops((n1,), (1,), eq=False, lt=False, gt=False, le=False, ge=False)

        # bool vs int vs float
        self._check_all_ops((True, False), (1, 0), eq=True, lt=False, gt=False)
        self._check_all_ops((True, 0.0), (1.0, False), eq=True, lt=False, gt=False)
        self._check_all_ops((False, 1), (0, 2), eq=False, lt=True, gt=False)

        # Big ints (> int51) where float loses precision must NOT truncate
        big = 1 << 60
        self._check_all_ops((big + 1,), (float(big),), eq=False, lt=False, gt=True)
        self._check_all_ops((big,), (float(big),), eq=True, lt=False, gt=False)

        # Object whose __eq__ always returns False: identity still wins!
        class NeverEq:
            def __eq__(self, other):
                return False
            def __lt__(self, other):
                raise AssertionError("should not be called for identical item")

        obj = NeverEq()
        self._check_all_ops((obj,), (obj,), eq=True, lt=False, gt=False)
        self._check_all_ops((obj, 1), (obj, 2), eq=False, lt=True, gt=False)

        # Tuple subclass overriding __lt__ must NOT be bypassed by richcompare_exit
        class RevTuple(tuple):
            def __lt__(self, other):
                return tuple.__gt__(self, other)

        self.assertTrue(RevTuple((2, 1)) < RevTuple((1, 2)))
        self.assertFalse(RevTuple((1, 2)) < RevTuple((2, 1)))

        # Tuple subclass inheriting tuple.__lt__ works normally
        class PlainSub(tuple):
            pass

        self._check_all_ops(PlainSub((1.5, 2)), PlainSub((1.5, 3)),
                            eq=False, lt=True, gt=False)

    def test_heapq_sorted_bisect_astar_stress(self):
        # Stress (float, int) and (float, (x, y)) tuples in heapq, sorted, bisect
        heap = []
        items = [
            (float(i % 17) * 0.5, i, (i % 7, i // 7))
            for i in range(400)
        ]
        for it in reversed(items):
            heapq.heappush(heap, it)
        popped = [heapq.heappop(heap) for _ in range(len(items))]
        expected = sorted(items)
        self.assertEqual(popped, expected)
        for idx, it in enumerate(expected):
            self.assertEqual(bisect.bisect_left(expected, it), idx)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter26EPolicyTuning(unittest.TestCase):

    def test_loopfree_size_scaling_preserves_small_and_looping_tier2(self):
        out, _ = run_jit(
            """
            import _testinternalcapi as t

            # 1. Small loop-free function (<= 64 words) -> compiles at 1024
            def small_fn(x):
                return x * 3 + 1

            # 2. Large looping function (> 64 words, has loop) -> compiles at 1024
            def large_loop_fn(n):
                s = 0
                a = 1; b = 2; c = 3; d = 4
                for i in range(n):
                    s += (i + a) ^ (b + c)
                    s += (i + d) ^ (a + c)
                    s += (i + b) ^ (c + d)
                    s += (i + c) ^ (a + d)
                return s

            # 3. Large loop-free function (> 128 words, no loop) -> deferred past 1100,
            #    compiles once genuinely hot (>= 4200 calls).
            body = "\\n".join(f"    x = (x + {k}) ^ {k + 1}" for k in range(50))
            ns = {}
            exec(f"def large_loopfree_fn(x):\\n{body}\\n    return x\\n", ns)
            large_loopfree_fn = ns["large_loopfree_fn"]

            for i in range(1100):
                large_loopfree_fn(i)
            assert t.jit_unit(large_loopfree_fn.__code__) is None, "large loop-free fn should defer at 1100"

            # Warm all three past calibrated linear payback -> all compile!
            for i in range(15000):
                small_fn(i)
            large_loop_fn(30000)
            for i in range(30000):
                large_loopfree_fn(i)

            assert t.jit_unit(small_fn.__code__) is not None, "small_fn must compile once hot"
            assert t.jit_unit(large_loop_fn.__code__) is not None, "large_loop_fn must compile once hot"
            assert t.jit_unit(large_loopfree_fn.__code__) is not None, "genuinely hot loop-free fn must compile"
            print("POLICY_OK")
            """
        )
        self.assertEqual(out.strip(), "POLICY_OK")


class TestIter26EDictSetDefaultAndCallKw(unittest.TestCase):

    def test_dict_setdefault_and_defaultdict_str_and_int_keys(self):
        # 1. Combined unicode dict: hits, empty-slot inserts, dynamic strings, collisions
        d = {}
        for i in range(200):
            k = f"key_{i}"
            self.assertEqual(d.setdefault(k, i), i)
            # Hit with same object and distinct equal string object
            self.assertEqual(d.setdefault(k, -1), i)
            k_copy = ("key_" + str(i)).encode().decode()
            assert k_copy is not k
            self.assertEqual(d.setdefault(k_copy, -2), i)
        self.assertEqual(len(d), 200)

        # 2. Combined general dict with inline int keys (including -1 hash edge!)
        di = {0: "z"}
        for i in range(-100, 100):
            v = di.setdefault(i, f"v{i}")
            if i == 0:
                self.assertEqual(v, "z")
            else:
                self.assertEqual(v, f"v{i}")
            self.assertEqual(di.setdefault(i, "overwrite"), v)
        self.assertEqual(len(di), 200)

        # 3. defaultdict with str and int keys (exercises _PyDict_SetDefaultValue)
        dd_str = collections.defaultdict(list)
        for i in range(150):
            dd_str[f"topic_{i % 25}"].append(i)
        self.assertEqual(sum(len(v) for v in dd_str.values()), 150)

        dd_int = collections.defaultdict(int)
        for i in range(-50, 100):
            dd_int[i % 30] += 1
        self.assertEqual(sum(dd_int.values()), 150)

        # 4. Unhashable key must raise TypeError
        with self.assertRaises(TypeError):
            d.setdefault([], 1)

        # 5. Custom str subclass with __eq__ must not be mis-matched
        class WeirdStr(str):
            def __eq__(self, other):
                return False
            def __hash__(self):
                return str.__hash__(self)

        d2 = {"abc": 1}
        ws = WeirdStr("abc")
        self.assertEqual(d2.setdefault(ws, 2), 2)
        self.assertEqual(len(d2), 2)

    def test_callkw_kwargs_interned_noninterned_and_argparse(self):
        def accept_kw(a, b=1, *, c=2, **kw):
            return a, b, c, kw

        # Interned & non-interned keyword names in **kw and named params
        dyn_k = ("extra_" + "key").encode().decode()
        self.assertEqual(
            accept_kw(10, b=20, c=30, foo=1, **{dyn_k: 2}),
            (10, 20, 30, {"foo": 1, "extra_key": 2}),
        )
        # Non-interned string matching an actual parameter name MUST bind it!
        dyn_b = ("b" + "").encode().decode()
        self.assertEqual(accept_kw(10, **{dyn_b: 99}), (10, 99, 2, {}))

        # str subclass key matching parameter name
        class SubStr(str):
            pass

        self.assertEqual(accept_kw(10, **{SubStr("c"): 77}), (10, 1, 77, {}))

        # Duplicate argument error still caught
        with self.assertRaises(TypeError):
            accept_kw(1, 2, **{dyn_b: 3})

        # Argparse many-optionals end-to-end check
        p = argparse.ArgumentParser(prog="test26e")
        for i in range(40):
            p.add_argument(f"--opt-{i}", default=f"d{i}", help=f"h{i}")
        ns = p.parse_args([f"--opt-{i}=v{i}" for i in range(0, 40, 2)])
        self.assertEqual(ns.opt_0, "v0")
        self.assertEqual(ns.opt_1, "d1")
        self.assertEqual(ns.opt_38, "v38")


if __name__ == "__main__":
    unittest.main()
