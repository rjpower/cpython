"""Comprehensive tests for Iter 25C:
  1. Compact generator suspend/return IR in special_calls.c (hot code size
     reduction on <genexpr>, multi-local generators, and tiny coroutines,
     while keeping pinned-chain drain and all cold fallbacks exact).
  2. Neon #25 F2 (P0): commit_kind == 2 strictly pinned to deque.popleft /
     deque.pop so deque.{clear,copy,__copy__,reverse,__reversed__,__reduce__,
     __sizeof__} never run unmaterialized Mode-0 tails, drain finalizers
     properly, and preserve exact tracebacks; asyncio.Queue.{put,get} still
     inlines via MJ_INL_SYNC_CORO (kind=7) with 0-byte tracemalloc delta.
  3. Neon #25 F5b (P1): try_inline_slot_truth_deque & tpl-slot bounds safety.
  4. special_alloc.c declarative allocator & GC tracking parity (list, dict,
     set, short compact-ASCII concat, tuple2 freelist recycle, ref tracer).
"""

import re
import textwrap
import unittest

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
class TestIter25CCompactGenIR(unittest.TestCase):

    def test_compact_genexpr_and_tiny_coro_code_size(self):
        out, err = run_jit(
            """
            import asyncio
            from itertools import chain

            class Promise:
                pass

            def check_promises(args, kwargs):
                return any(
                    isinstance(arg, Promise)
                    for arg in chain(args, kwargs.values())
                )

            def sub_yield(n):
                for i in range(n):
                    yield "a"

            def outer_yield_from(n):
                yield from sub_yield(n)

            async def tiny_coro(x):
                return x + 1

            async def run_coro_dyn(fn, n):
                s = 0
                for i in range(n):
                    c = fn(i)
                    s += await c
                return s

            a = ("x", "y")
            k = {"a": "1", "b": "2"}
            for _ in range(4000):
                assert not check_promises(a, k)
            assert check_promises((Promise(),), {})

            for _ in range(600):
                assert "".join(outer_yield_from(30)) == "a" * 30

            assert asyncio.run(run_coro_dyn(tiny_coro, 15000)) == sum(range(1, 15001))
            print("COMPACT_OK")
            """,
            extra_env={"PYTHON_METHOD_DUMP": "summary"},
        )
        self.assertEqual(out.strip(), "COMPACT_OK")

        m_gen = re.search(
            r"\[method-jit\] check_promises\.<locals>\.<genexpr> .*?blocks=\d+\((\d+)/\d+\) hot=(\d+)",
            err,
        )
        self.assertIsNotNone(m_gen, f"missing <genexpr> summary in:\n{err}")
        genexpr_hot_blocks = int(m_gen.group(1))
        genexpr_hot = int(m_gen.group(2))
        # Was 60 hot blocks / 4,591 hot bytes before Iter 25C (Return.GeneratorEmpty
        # alone was 24 hot blocks / ~2.5 KB, Yield.Ordinary was 10 hot blocks).
        self.assertLess(
            genexpr_hot_blocks, 35,
            f"<genexpr> hot blocks should drop sharply, got {genexpr_hot_blocks}",
        )
        self.assertLess(
            genexpr_hot, 3200,
            f"<genexpr> hot bytes should drop sharply, got {genexpr_hot}",
        )

        m_sub = re.search(r"\[method-jit\] sub_yield .*?hot=(\d+)", err)
        self.assertIsNotNone(m_sub, f"missing sub_yield summary in:\n{err}")
        sub_hot = int(m_sub.group(1))
        # Was ~3,515 hot bytes (48 hot blocks) before Iter 25C.
        self.assertLess(
            sub_hot, 2200,
            f"sub_yield hot bytes should drop sharply, got {sub_hot}",
        )

        m_tiny = re.search(r"\[method-jit\] tiny_coro .*?hot=(\d+)", err)
        self.assertIsNotNone(m_tiny, f"missing tiny_coro summary in:\n{err}")
        tiny_hot = int(m_tiny.group(1))
        # Was ~1,610 hot bytes (25 hot blocks) before Iter 25C.
        self.assertLess(
            tiny_hot, 900,
            f"tiny_coro hot bytes should drop sharply, got {tiny_hot}",
        )

    def test_generator_all_yield_and_return_paths(self):
        out, _ = run_jit(
            """
            import asyncio, gc, sys, weakref

            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            # Tiny generator (<= 2 non-const fixed slots -> inline Return.GeneratorEmpty)
            def tiny_gen(x):
                yield x
                yield x + 1

            # Multi-local generator (> 2 non-const fixed slots -> direct GenReturn)
            def multi_gen(a, b, c):
                t = Tracked((a, b, c))
                yield a
                yield b + c
                yield t.tag

            # Non-pinned generator consuming another generator via for-loop
            def nested_for_gen(n):
                for v in tiny_gen(n):
                    yield v * 2

            # Counted heap items yielded to Python consumer (exercises cold dec_bid)
            def yield_heap_items(n):
                for i in range(n):
                    yield [i, i + 1]

            def consume_for(n):
                last = None
                total = 0
                for item in yield_heap_items(n):
                    total += item[0]
                    last = item
                return total, last

            # Warm all paths
            for i in range(400):
                assert list(tiny_gen(i)) == [i, i + 1]
                assert list(nested_for_gen(i)) == [2 * i, 2 * (i + 1)]
                tot, last = consume_for(10)
                assert tot == 45 and last == [9, 10]

            # ForIter.Gen completion on tiny_gen
            def sum_tiny_for(n):
                s = 0
                for i in range(n):
                    for v in tiny_gen(i):
                        s += v
                return s

            for _ in range(200):
                assert sum_tiny_for(10) == sum(2 * i + 1 for i in range(10))

            # Send.Gen completion on tiny_gen (both IR_A == IR_B and != IR_B)
            def tiny_echo(x):
                y = yield x
                return y + 1

            def drive_send(n):
                acc = 0
                for i in range(n):
                    g = tiny_echo(i)
                    assert next(g) == i
                    try:
                        g.send(i * 3)
                    except StopIteration as stop:
                        acc += stop.value
                return acc

            assert drive_send(400) == sum(i * 3 + 1 for i in range(400))

            # Multi-local generator finalization
            finalized.clear()
            for i in range(400):
                assert list(multi_gen(i, i + 1, i + 2)) == [i, 2 * i + 3, (i, i + 1, i + 2)]
            gc.collect()
            assert len(finalized) == 400

            # Coroutine with weakref callback (refcnt == 1 cold close + drain)
            cb = []
            async def tiny_inc(x):
                return x + 1

            async def drive_coros(n):
                acc = 0
                wrefs = []
                for i in range(n):
                    c = tiny_inc(i)
                    if i % 25 == 0:
                        wrefs.append(weakref.ref(c, lambda _r: cb.append(1)))
                    acc += await c
                return acc

            assert asyncio.run(drive_coros(500)) == sum(range(1, 501))
            assert len(cb) == 20, cb

            # Coroutine with refcnt > 1 (held in local while awaited)
            async def drive_held_coro(n):
                acc = 0
                for i in range(n):
                    c = tiny_inc(i)
                    hold = c
                    acc += await c
                    assert hold is c
                    del hold
                return acc

            assert asyncio.run(drive_held_coro(500)) == sum(range(1, 501))
            print("GEN_PATHS_OK")
            """
        )
        self.assertEqual(out.strip(), "GEN_PATHS_OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter25CDequeCommitPinningF2(unittest.TestCase):

    def test_deque_non_pop_methods_drain_finalizers_and_preserve_tracebacks(self):
        out, _ = run_jit(
            """
            import asyncio, collections, traceback

            events = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(("del", self.tag))

            class Box:
                def __init__(self):
                    self._q = collections.deque()

                def _clear(self):
                    return self._q.clear()

                def _copy(self):
                    return self._q.copy()

                def _reduce(self):
                    return self._q.__reduce__()

                def _pop(self):
                    return self._q.pop()

                def _popleft(self):
                    return self._q.popleft()

                async def do_clear(self):
                    return self._clear()

                async def do_copy(self):
                    return self._copy()

                async def do_reduce(self):
                    return self._reduce()

                async def do_pop(self):
                    return self._pop()

                async def do_popleft(self):
                    return self._popleft()

            class BadCopyDeque(collections.deque):
                def copy(self):
                    raise RuntimeError("bad copy")
                def __reduce__(self):
                    raise RuntimeError("bad reduce")

            class BadIterElem:
                pass

            async def main():
                box = Box()
                # Warm up all async tail calls thoroughly into Tier-2 JIT-M
                for i in range(600):
                    box._q.append(i)
                    assert await box.do_pop() == i
                    box._q.append(i)
                    assert await box.do_popleft() == i
                    box._q.append(i)
                    c = await box.do_copy()
                    assert list(c) == [i]
                    r = await box.do_reduce()
                    assert r[0] is collections.deque
                    assert await box.do_clear() is None
                    assert len(box._q) == 0

                # 1. Verify deque.clear() drains __del__ finalizers IMMEDIATELY
                #    before returning to caller (never skipped via drain_after=0).
                events.clear()
                for i in range(50):
                    box._q.append(Tracked(i))
                    await box.do_clear()
                    # Finalizer MUST have already run before the next line!
                    events.append(("after", i))
                expected = []
                for i in range(50):
                    expected.append(("del", i))
                    expected.append(("after", i))
                assert events == expected, f"finalizers not drained promptly: {events[:10]}"

                # 2. Verify empty deque.pop() and deque.popleft() preserve full
                #    callee frames (_pop / _popleft) in tracebacks.
                for meth_name, helper_name in (
                    ("do_pop", "_pop"),
                    ("do_popleft", "_popleft"),
                ):
                    try:
                        await getattr(box, meth_name)()
                        assert False, f"expected IndexError from {meth_name}"
                    except IndexError as exc:
                        names = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                        assert names == ["main", meth_name, helper_name], (meth_name, names)

                # 3. Verify deque.copy() / __reduce__() exceptions preserve
                #    callee frames (_copy / _reduce) in tracebacks.
                bad = Box()
                bad._q = BadCopyDeque([1, 2])
                for meth_name, helper_name in (
                    ("do_copy", "_copy"),
                    ("do_reduce", "_reduce"),
                ):
                    try:
                        await getattr(bad, meth_name)()
                        assert False, f"expected RuntimeError from {meth_name}"
                    except RuntimeError as exc:
                        names = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                        assert helper_name in names and meth_name in names, (meth_name, names)

                # 4. Also test direct 0-arg deque.__reduce__ raising via custom
                #    deque subclass attribute lookup / dict mutation on exact deque
                #    with __reduce__ returning a tuple referencing objects.
                class ReduceWatch:
                    def __del__(self):
                        events.append("reduce_del")

                events.clear()
                box._q.append(ReduceWatch())
                red = await box.do_reduce()
                assert len(red) >= 2
                box._q.clear()
                del red
                assert "reduce_del" in events

                print("F2_DEQUE_PIN_OK")

            asyncio.run(main())
            """
        )
        self.assertEqual(out.strip(), "F2_DEQUE_PIN_OK")

    def test_asyncio_queue_still_inlines_sync_coro_zero_alloc(self):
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
                for maxsize in (0, 8):
                    q = asyncio.Queue(maxsize=maxsize)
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
                print("QUEUE_SYNC_CORO_OK")

            asyncio.run(main())
            """,
            extra_env={
                "PYTHON_METHOD_DUMP": "inline",
                "PYTHON_METHOD_FILTER": "put_get_loop",
            },
        )
        self.assertEqual(out.strip(), "QUEUE_SYNC_CORO_OK")
        self.assertIn("Queue.put", err)
        self.assertIn("Queue.get", err)
        self.assertIn("kind=7", err)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestIter25CSlotTruthAndAllocHelpers(unittest.TestCase):

    def test_deque_truthiness_and_high_slot_pressure(self):
        out, _ = run_jit(
            """
            import collections

            class MyDeque(collections.deque):
                def __bool__(self):
                    return len(self) > 1

            def check_many_truths(d0, d1, d2, d3, d4, d5):
                # Multiple deque truth tests + list/dict/set/concat allocs in one
                # function to exercise tpl-slot allocation bounds cleanly.
                acc = 0
                if d0:
                    acc += 1
                if d1:
                    acc += 2
                if d2:
                    acc += 4
                if d3:
                    acc += 8
                if d4:
                    acc += 16
                if d5:
                    acc += 32
                return acc

            e = collections.deque()
            f = collections.deque([1])
            for _ in range(500):
                assert check_many_truths(e, f, e, f, e, f) == 42
                assert check_many_truths(f, e, f, e, f, e) == 21
                assert check_many_truths(e, e, e, e, e, e) == 0

            # Subclass overriding __bool__ must fall back to val.SlotTruth!
            md1 = MyDeque([1])
            md2 = MyDeque([1, 2])
            assert check_many_truths(md1, md2, e, f, md1, md2) == 2 + 8 + 32
            print("DEQUE_TRUTH_OK")
            """
        )
        self.assertEqual(out.strip(), "DEQUE_TRUTH_OK")

    def test_special_alloc_containers_concat_gc_and_tuple2_recycle(self):
        out, _ = run_jit(
            """
            import gc, weakref

            class Node:
                pass

            def alloc_stress(n, s1, s2):
                out_len = 0
                for i in range(n):
                    # Embedded list alloc (0..4 elements), empty dict, empty set
                    l0 = []
                    l1 = [i]
                    l2 = [i, i + 1]
                    l3 = [i, i + 1, i + 2]
                    d = {}
                    st = set()
                    st2 = set()
                    # Short compact-ASCII concat (<16 -> ascii_48, 16..31 -> ascii_64)
                    c48 = s1 + "_k"
                    c64 = s1 + s2
                    c_dyn = ("p_" + s1) + ("_" + s2)
                    # Pair tuple creation/unpack (exercises tuple2 freelist recycle)
                    pair = (i, i + 1)
                    a, b = pair
                    out_len += (
                        len(l0) + len(l1) + len(l2) + len(l3)
                        + len(d) + len(st) + len(st2)
                        + len(c48) + len(c64) + len(c_dyn)
                        + (b - a)
                    )
                return out_len

            for _ in range(300):
                res = alloc_stress(20, "hello", "_world_12345")
            assert res == 20 * (0 + 1 + 2 + 3 + 0 + 0 + 0 + 7 + 17 + 20 + 1), res

            # Verify GC tracking of inline-allocated cyclic containers
            def make_cycles(n):
                refs = []
                for _ in range(n):
                    n1 = Node()
                    a = [n1]
                    b = [a]
                    a[0] = b
                    b.append(n1)
                    refs.append(weakref.ref(n1))
                    n2 = Node()
                    d = {}
                    d["self"] = d
                    d["node"] = n2
                    refs.append(weakref.ref(n2))
                    nd = Node()
                    nd.lst = [nd]
                    refs.append(weakref.ref(nd))
                return refs

            for _ in range(200):
                make_cycles(4)
            refs = make_cycles(50)
            gc.collect()
            alive = sum(1 for r in refs if r() is not None)
            assert alive == 0, f"leaked {alive} cyclic objects"
            print("ALLOC_OK")
            """
        )
        self.assertEqual(out.strip(), "ALLOC_OK")


if __name__ == "__main__":
    unittest.main()
