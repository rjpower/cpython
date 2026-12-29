"""Comprehensive tests for Iter 24C:
  1. MJ_INL_SYNC_CORO on asyncio.Queue.{put,get} + P1-2 scratch slot retirement
     + P2-3 Resume.Warm at ft==2.
  2. MJHomeOps unified template expansion across outer FrameHomeOps and inlined
     VFrameHomeOps (Mode 0 & Mode 1 & nested).
  3. IR-lowered generator suspend (Yield / YieldFrom) and return
     (Return.GeneratorEmpty) replacing raw x86-64 asm.
"""

import asyncio
import collections
import gc
import subprocess
import sys
import textwrap
import traceback
import unittest
import weakref

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
AVAILABLE = hasattr(_testinternalcapi, "jit_unit")


def run_jit(code, *, extra_env=None):
    env = {
        "PYTHON_JIT": "on",
        "PYTHON_TRACE": "off",
        "__isolated": False,
    }
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok("-c", textwrap.dedent(code), **env)
    return res.out.decode(), res.err.decode()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter24CSyncCoroQueue(unittest.TestCase):

    def test_asyncio_queue_sync_coro_inline_and_zero_alloc(self):
        out, err = run_jit(
            """
            import asyncio, tracemalloc

            async def put_get_loop(q, n):
                total = 0
                for i in range(n):
                    await q.put(i)
                    total += await q.get()
                return total

            async def main():
                for maxsize in (0, 10):
                    q = asyncio.Queue(maxsize=maxsize)
                    # Warm up caller + Queue.{put,get} + helpers through Tier-2 JIT-M
                    for _ in range(120):
                        assert await put_get_loop(q, 200) == sum(range(200))
                    coro = put_get_loop(q, 2000)
                    tracemalloc.start()
                    c0, _ = tracemalloc.get_traced_memory()
                    tracemalloc.reset_peak()
                    res = await coro
                    c1, peak = tracemalloc.get_traced_memory()
                    tracemalloc.stop()
                    assert res == sum(range(2000)), res
                    assert c1 - c0 == 0, f"maxsize={maxsize}: cur delta={c1 - c0}"
                    assert peak - c0 == 0, f"maxsize={maxsize}: peak delta={peak - c0}"
                print("ZERO_ALLOC_OK")

            asyncio.run(main())
            """,
            extra_env={
                "PYTHON_METHOD_DUMP": "inline",
                "PYTHON_METHOD_FILTER": "put_get_loop",
            },
        )
        self.assertEqual(out.strip(), "ZERO_ALLOC_OK")
        self.assertIn("Queue.put", err)
        self.assertIn("Queue.get", err)
        self.assertIn("kind=7", err)

    def test_asyncio_queue_deque_block_boundary_and_suspension(self):
        out, _ = run_jit(
            """
            import asyncio

            async def bulk_put(q, items):
                for x in items:
                    await q.put(x)

            async def bulk_get(q, n):
                out = []
                for _ in range(n):
                    out.append(await q.get())
                return out

            async def main():
                # Cross collections.deque BLOCKLEN (64) multiple times so
                # reserve_right == NULL fallback is exercised cleanly.
                q = asyncio.Queue()
                for _ in range(8):
                    await bulk_put(q, range(200))
                    got = await bulk_get(q, 200)
                    assert got == list(range(200))

                # Full-queue and empty-queue suspension + _wakeup_next
                bounded = asyncio.Queue(maxsize=2)
                # Warm sync path first
                for i in range(400):
                    await bulk_put(bounded, (i,))
                    assert await bulk_get(bounded, 1) == [i]

                produced = list(range(50))
                consumed = []

                async def producer():
                    for x in produced:
                        await bounded.put(x)

                async def consumer():
                    for _ in range(len(produced)):
                        consumed.append(await bounded.get())

                # Start consumer first so empty-queue wait triggers, then producer
                t_cons = asyncio.create_task(consumer())
                await asyncio.sleep(0)
                t_prod = asyncio.create_task(producer())
                await asyncio.gather(t_prod, t_cons)
                assert consumed == produced
                print("SUSPEND_OK")

            asyncio.run(main())
            """
        )
        self.assertEqual(out.strip(), "SUSPEND_OK")

    def test_asyncio_queue_shutdown_exact_traceback_and_subclass(self):
        out, _ = run_jit(
            """
            import asyncio, traceback

            async def do_put(q, v):
                await q.put(v)

            async def do_get(q):
                return await q.get()

            async def main():
                q = asyncio.Queue()
                for i in range(500):
                    await do_put(q, i)
                    assert await do_get(q) == i

                q.shutdown()
                try:
                    await do_put(q, 1)
                    assert False, "expected QueueShutDown on put"
                except asyncio.QueueShutDown as exc:
                    names = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                    assert "do_put" in names and "put" in names and "put_nowait" in names, names

                try:
                    await do_get(q)
                    assert False, "expected QueueShutDown on get"
                except asyncio.QueueShutDown as exc:
                    names = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                    # Empty shutdown queue raises directly in Queue.get (L182)
                    assert names == ["main", "do_get", "get"], names

                # Subclass overriding _put / _get / full / empty must deopt cleanly
                class TrackedQueue(asyncio.Queue):
                    def __init__(self):
                        super().__init__()
                        self.log = []
                    def _put(self, item):
                        self.log.append(("put", item))
                        super()._put(item)
                    def _get(self):
                        v = super()._get()
                        self.log.append(("get", v))
                        return v

                tq = TrackedQueue()
                await do_put(tq, 42)
                assert await do_get(tq) == 42
                assert tq.log == [("put", 42), ("get", 42)]
                print("TB_SUBCLASS_OK")

            asyncio.run(main())
            """
        )
        self.assertEqual(out.strip(), "TB_SUBCLASS_OK")

    def test_sync_coro_p1_2_scratch_slot_lifetime_and_p2_3_closure(self):
        out, _ = run_jit(
            """
            import asyncio, gc, weakref

            class Token:
                pass

            async def fast_add(a, b):
                return a + b

            def make_closure_coro(bias):
                # Closure coroutine exercises freevars + Resume.Warm at ft==2
                async def add_bias(x):
                    return x + bias
                return add_bias

            async def caller_with_temps(n, fn):
                acc = 0
                refs = []
                for i in range(n):
                    t = Token()
                    refs.append(weakref.ref(t))
                    # t is passed in an expression before sync-coro await
                    acc += await fast_add(i, 1 if t is not None else 0)
                    acc += await fn(i)
                    del t
                gc.collect()
                alive = sum(1 for r in refs if r() is not None)
                return acc, alive

            async def main():
                c = make_closure_coro(3)
                acc, alive = await caller_with_temps(500, c)
                expected = sum(2 * i + 4 for i in range(500))
                assert acc == expected, (acc, expected)
                assert alive == 0, f"leaked {alive} temporary Token objects"
                print("P12_P23_OK")

            asyncio.run(main())
            """
        )
        self.assertEqual(out.strip(), "P12_P23_OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter24CHomeOpsUnification(unittest.TestCase):

    def test_unified_home_ops_outer_and_inlined(self):
        out, _ = run_jit(
            """
            import gc, weakref

            GLOBAL_SCALE = 3

            class Box:
                def __init__(self, v):
                    self.v = v

            class Pair:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def leaf_pure(a, b):
                return (a + b) * GLOBAL_SCALE

            def mid_owned(a, b, tag):
                # Exercises TAKE_RANGE (tuple), PUBLISH_ITEMS/CLOSE_ITEMS (unpack),
                # MOVE_HOMES/COPY_HOMES, CheckPredicate, SplitStrOp (chr & str eq),
                # RECIPE/FB_LOAD (poly-shape attr), and ARGS_SPEND.
                pair = (a, b)
                u, v = pair
                u, v = v, u
                ch = chr(65 + (u % 26))
                bonus = 10 if ch == tag else 0
                p = Pair(u, v)
                return leaf_pure(p.x, p.y) + bonus

            def outer_driver(items, boxes):
                total = 0
                for i, (x, y) in enumerate(items):
                    b = Box(x)
                    t = (b, Box(y))
                    b1, b2 = t
                    total += mid_owned(b1.v, b2.v, "B")
                    # Overwrite local slots to exercise HOME_OLD / CLOSE
                    b1 = None
                    b2 = None
                    t = None
                    b = None
                return total

            data = [(i, i + 1) for i in range(10)]
            for _ in range(400):
                res = outer_driver(data, None)
            expected = sum(mid_owned(x, y, "B") for x, y in data)
            assert res == expected, (res, expected)

            # Verify no reference leaks in Box/Pair allocations across unified paths
            refs = []
            def track_driver(n):
                s = 0
                for i in range(n):
                    bx = Box(i)
                    refs.append(weakref.ref(bx))
                    s += mid_owned(bx.v, i + 1, "C")
                    bx = None
                return s

            for _ in range(100):
                track_driver(5)
            refs.clear()
            track_driver(20)
            gc.collect()
            assert all(r() is None for r in refs)
            print("HOMEOPS_OK")
            """
        )
        self.assertEqual(out.strip(), "HOMEOPS_OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter24CGenIRLowering(unittest.TestCase):

    def test_generator_fast_paths_and_cold_fallbacks(self):
        out, _ = run_jit(
            """
            import gc, sys, weakref

            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def sub_yield(n):
                for i in range(n):
                    yield "a"

            def outer_yield_from(n):
                yield from sub_yield(n)

            def gen_with_locals(n):
                # Local heap object with refcnt == 1 on return -> exercises
                # Phase 2 refcnt<=1 bail to cold _PyMethodJit_GenReturn!
                tok = Tracked(n)
                yield tok.tag
                yield n + 1

            def gen_return_counted(n):
                yield n
                return [n, n + 1]  # counted heap return value for ForIter/Send

            def gen_send_echo():
                x = yield "ready"
                y = yield x * 2
                return y + 1

            def drive_foriter(n):
                s = 0
                for x in sub_yield(n):
                    s += len(x)
                return s

            def drive_join(n):
                return "".join(outer_yield_from(n))

            def drive_send_chain(iters):
                # Exercises Send.Gen with dying receiver (refcnt==1) + shared receiver (refcnt>1)
                total = 0
                for i in range(iters):
                    g = gen_send_echo()
                    assert next(g) == "ready"
                    assert g.send(i) == i * 2
                    try:
                        g.send(i + 5)
                    except StopIteration as stop:
                        total += stop.value
                return total

            # Warm all generator paths
            for _ in range(300):
                assert drive_foriter(20) == 20
                assert len(drive_join(20)) == 20
                assert list(sub_yield(5)) == ["a"] * 5
            assert drive_send_chain(400) == sum(i + 6 for i in range(400))

            # Refcnt == 1 local dealloc on return
            finalized.clear()
            for i in range(300):
                assert list(gen_with_locals(i)) == [i, i + 1]
            gc.collect()
            assert len(finalized) == 300

            # Counted heap return value discarded by ForIter (bails cleanly to cold)
            for i in range(300):
                got = []
                for v in gen_return_counted(i):
                    got.append(v)
                assert got == [i]

            # Coroutine Send.Gen IR_A == IR_B and IR_A != IR_B + dying coro weakref callback
            cb_ran = []
            async def tiny_coro(x):
                return x + 1

            async def await_coro_driver(n):
                acc = 0
                wrefs = []
                for i in range(n):
                    c = tiny_coro(i)
                    # Keep a weakref with callback on every 50th coro to test
                    # own.CloseCompletedReceiver + finalizer drain
                    if i % 50 == 0:
                        wrefs.append(weakref.ref(c, lambda _r: cb_ran.append(1)))
                    acc += await c
                return acc

            import asyncio
            assert asyncio.run(await_coro_driver(500)) == sum(range(1, 501))
            assert len(cb_ran) == 10, cb_ran

            # Materialized gi_frame (frame_obj != NULL) -> bails cleanly to cold
            g = sub_yield(3)
            f = g.gi_frame
            assert f is not None
            assert list(g) == ["a", "a", "a"]

            # Profiler active (last_profiled_frame == frame) -> bails cleanly to cold
            prof_events = []
            def prof(frame, event, arg):
                if frame.f_code.co_name == "sub_yield":
                    prof_events.append(event)
            sys.setprofile(prof)
            try:
                assert list(sub_yield(3)) == ["a", "a", "a"]
            finally:
                sys.setprofile(None)
            assert "call" in prof_events and "return" in prof_events

            # gen.throw & gen.close on compiled generator
            g2 = gen_send_echo()
            assert next(g2) == "ready"
            try:
                g2.throw(ValueError("boom"))
                assert False
            except ValueError as e:
                assert str(e) == "boom"

            g3 = sub_yield(10)
            assert next(g3) == "a"
            g3.close()
            assert list(g3) == []

            print("GEN_IR_OK")
            """
        )
        self.assertEqual(out.strip(), "GEN_IR_OK")


if __name__ == "__main__":
    unittest.main()
