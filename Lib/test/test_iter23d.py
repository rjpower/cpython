import asyncio
import gc
import os
import subprocess
import sys
import traceback
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class _CycleBox:
    def __init__(self):
        self.items = []


class YieldOnce:
    """Minimal awaitable that suspends exactly once and yields a value."""
    def __init__(self, value=None):
        self.value = value

    def __await__(self):
        yield self.value
        return self.value


def _run_coro_sync(coro):
    try:
        coro.send(None)
    except StopIteration as exc:
        return exc.value
    raise AssertionError("coroutine suspended unexpectedly")


def _drive_coro(coro):
    yielded = []
    try:
        while True:
            yielded.append(coro.send(None))
    except StopIteration as exc:
        return exc.value, yielded


def _make_gen_with_locals(nlocals):
    """Build a generator function whose frame has roughly `nlocals` local slots."""
    names = [f"v{i}" for i in range(nlocals)]
    assigns = "\n    ".join(f"{name} = x + {i}" for i, name in enumerate(names))
    total = " + ".join(names)
    src = (
        "def gen(x):\n"
        f"    {assigns}\n"
        f"    yield ({total})\n"
        f"    return ({total}) + 1\n"
    )
    ns = {}
    exec(src, ns)
    return ns["gen"]


def _make_coro_with_locals(nlocals):
    """Build a coroutine function whose frame has roughly `nlocals` local slots."""
    names = [f"v{i}" for i in range(nlocals)]
    assigns = "\n    ".join(f"{name} = x + {i}" for i, name in enumerate(names))
    total = " + ".join(names)
    src = (
        "async def coro(x, suspend=False):\n"
        f"    {assigns}\n"
        "    if suspend:\n"
        "        await YieldOnce('p')\n"
        f"    return ({total})\n"
    )
    ns = {"YieldOnce": YieldOnce}
    exec(src, ns)
    return ns["coro"]


class GeneratorFreelistAndGCTests(unittest.TestCase):
    def test_three_bucket_sizes_generators_and_coroutines(self):
        # Small (<= 16 slots), medium (17..48 slots), large (> 48 slots).
        for nlocals, count in ((4, 90), (24, 60), (64, 24)):
            gen_fn = _make_gen_with_locals(nlocals)
            coro_fn = _make_coro_with_locals(nlocals)
            expected_base = sum(range(nlocals))

            # Fill and recycle the freelist repeatedly.
            for round_idx in range(3):
                gens = [gen_fn(i) for i in range(count)]
                for g in gens:
                    self.assertTrue(gc.is_tracked(g))
                for i, g in enumerate(gens):
                    self.assertEqual(next(g), expected_base + i * nlocals)
                    with self.assertRaises(StopIteration) as cm:
                        next(g)
                    self.assertEqual(cm.exception.value, expected_base + i * nlocals + 1)
                del gens

                coros = [coro_fn(i, suspend=(i % 3 == 0)) for i in range(count)]
                for i, c in enumerate(coros):
                    self.assertTrue(gc.is_tracked(c))
                    val, yielded = _drive_coro(c)
                    self.assertEqual(val, expected_base + i * nlocals)
                    self.assertEqual(yielded, ["p"] if i % 3 == 0 else [])
                del coros

            # Drain freelists via GC collection.
            gc.collect()

    def test_gc_visibility_and_get_objects(self):
        for nlocals in (4, 24, 64):
            gen_fn = _make_gen_with_locals(nlocals)
            # Warm up freelist first so the second allocation is popped from freelist.
            g0 = gen_fn(1)
            next(g0)
            g0.close()
            del g0

            g = gen_fn(2)
            self.assertTrue(gc.is_tracked(g))
            objs = gc.get_objects()
            self.assertIn(g, objs)
            del objs
            g.close()
            del g

    def test_gc_cycles_collected_across_all_buckets(self):
        for nlocals in (4, 24, 64):
            # 1. Suspended generator cycle referencing itself via a list.
            names = [f"v{i}" for i in range(nlocals)]
            assigns = "\n    ".join(f"{n} = {i}" for i, n in enumerate(names))
            src = (
                "def cyclic_gen(box):\n"
                f"    {assigns}\n"
                "    yield box\n"
                "    return len(box)\n"
            )
            ns = {}
            exec(src, ns)
            cyclic_gen = ns["cyclic_gen"]

            def make_gen_cycle():
                box = _CycleBox()
                g = cyclic_gen(box)
                box.items.append(g)
                _ = next(g)  # suspend with box in frame locals
                return weakref.ref(g), weakref.ref(box)

            w_g, w_box = make_gen_cycle()
            gc.collect()
            self.assertIsNone(w_g())
            self.assertIsNone(w_box())

            # 2. Unstarted and suspended coroutine cycles referencing themselves.
            coro_src = (
                "async def cyclic_coro(box):\n"
                f"    {assigns}\n"
                "    return box\n"
            )
            cns = {}
            exec(coro_src, cns)
            cyclic_coro = cns["cyclic_coro"]

            def make_closed_coro_cycle():
                cbox = _CycleBox()
                c = cyclic_coro(cbox)
                cbox.items.append(c)
                c.close()
                return weakref.ref(c), weakref.ref(cbox)

            w_c, w_cbox = make_closed_coro_cycle()
            gc.collect()
            self.assertIsNone(w_c())
            self.assertIsNone(w_cbox())

            coro_susp_src = (
                "async def cyclic_coro_susp(box):\n"
                f"    {assigns}\n"
                "    await YieldOnce('s')\n"
                "    return box\n"
            )
            sns = {"YieldOnce": YieldOnce}
            exec(coro_susp_src, sns)
            cyclic_coro_susp = sns["cyclic_coro_susp"]

            def make_susp_coro_cycle():
                sbox = _CycleBox()
                sc = cyclic_coro_susp(sbox)
                sbox.items.append(sc)
                self.assertEqual(sc.send(None), "s")
                return weakref.ref(sc), weakref.ref(sbox)

            w_sc, w_sbox = make_susp_coro_cycle()
            gc.collect()
            self.assertIsNone(w_sc())
            self.assertIsNone(w_sbox())

    def test_async_generator_buckets(self):
        async def run():
            for nlocals in (4, 24, 64):
                names = [f"v{i}" for i in range(nlocals)]
                assigns = "\n    ".join(f"{n} = x + {i}" for i, n in enumerate(names))
                total = " + ".join(names)
                src = (
                    "async def agen(x):\n"
                    f"    {assigns}\n"
                    f"    yield ({total})\n"
                )
                ns = {}
                exec(src, ns)
                agen = ns["agen"]
                expected_base = sum(range(nlocals))
                for i in range(40):
                    ag = agen(i)
                    self.assertTrue(gc.is_tracked(ag))
                    vals = [v async for v in ag]
                    self.assertEqual(vals, [expected_base + i * nlocals])
            gc.collect()

        asyncio.run(run())

    def test_unified_list_dict_set_alloc_in_jit(self):
        # Exercises special_alloc.c descriptor table and unified uncounted GC freelists.
        def build_containers(n):
            acc = 0
            for i in range(n):
                lst = [i, i + 1, i + 2]
                dct = {}
                dct[i] = i * 2
                st = set()
                st.add(i)
                acc += lst[1] + dct[i] + len(st)
            return acc

        res = build_containers(500)
        self.assertEqual(res, sum((i + 1) + (i * 2) + 1 for i in range(500)))
        gc.collect()


class SyncCoroInliningTests(unittest.TestCase):
    def test_sync_return_and_slow_suspend(self):
        async def leaf(x, suspend=False):
            if suspend:
                await YieldOnce(("leaf", x))
            return x * 2 + 1

        async def outer(x, suspend=False):
            a = await leaf(x, suspend)
            return a + 10

        async def driver(n, suspend_at):
            total = 0
            for i in range(n):
                total += await outer(i, i == suspend_at)
            return total

        # Warm up purely sync, then trigger slow suspend after JIT compilation.
        val, yielded = _drive_coro(driver(300, -1))
        expected = sum(i * 2 + 11 for i in range(300))
        self.assertEqual(val, expected)
        self.assertEqual(yielded, [])

        val2, yielded2 = _drive_coro(driver(300, 250))
        self.assertEqual(val2, expected)
        self.assertEqual(yielded2, [("leaf", 250)])

    def test_bound_method_and_asyncio_queue(self):
        async def run():
            q = asyncio.Queue(maxsize=4)
            total = 0
            # Fast non-blocking put/get (sync return) + occasional full/empty suspend.
            for i in range(250):
                await q.put(i)
                total += await q.get()
            self.assertEqual(total, sum(range(250)))

            # Trigger suspension on full queue and empty queue.
            for i in range(4):
                await q.put(i)

            async def producer():
                await q.put(99)

            async def consumer():
                got = []
                for _ in range(5):
                    got.append(await q.get())
                return got

            t_prod = asyncio.create_task(producer())
            t_cons = asyncio.create_task(consumer())
            got = await t_cons
            await t_prod
            self.assertEqual(got, [0, 1, 2, 3, 99])

        asyncio.run(run())

    def test_sync_raise_preserves_traceback(self):
        async def inner_boom(x):
            if x == 250:
                raise ValueError(f"boom:{x}")
            return x + 1

        async def outer_boom(x):
            return await inner_boom(x)

        async def caller_boom():
            s = 0
            for i in range(300):
                s += await outer_boom(i)
            return s

        try:
            _run_coro_sync(caller_boom())
        except ValueError as exc:
            self.assertEqual(str(exc), "boom:250")
            names = [f.name for f in traceback.extract_tb(exc.__traceback__)]
        else:
            self.fail("expected ValueError")
        self.assertIn("caller_boom", names)
        self.assertIn("outer_boom", names)
        self.assertIn("inner_boom", names)

    def test_cancel_throw_and_close_after_suspend(self):
        events = []

        async def inner_susp(x, suspend):
            try:
                if suspend:
                    await YieldOnce("waiting")
                return x + 1
            except GeneratorExit:
                events.append("closed")
                raise
            except RuntimeError as exc:
                events.append(f"caught:{exc}")
                return -1

        async def driver_susp(mode):
            total = 0
            for i in range(220):
                total += await inner_susp(i, i == 200)
            return total

        # 1. throw() into suspended materialized sync-coro
        events.clear()
        c1 = driver_susp("throw")
        self.assertEqual(c1.send(None), "waiting")
        with self.assertRaises(StopIteration) as cm:
            c1.throw(RuntimeError("injected"))
        self.assertEqual(events, ["caught:injected"])
        expected = sum(i + 1 for i in range(220) if i != 200) - 1
        self.assertEqual(cm.exception.value, expected)

        # 2. close() on suspended materialized sync-coro
        events.clear()
        c2 = driver_susp("close")
        self.assertEqual(c2.send(None), "waiting")
        c2.close()
        self.assertEqual(events, ["closed"])

        # 3. asyncio Task cancellation on suspended materialized sync-coro
        async def run_cancel():
            async def slow_inner(x, gate):
                if gate is not None:
                    await gate
                return x + 1

            async def worker(fut):
                s = 0
                for i in range(220):
                    s += await slow_inner(i, fut if i == 200 else None)
                return s

            loop = asyncio.get_running_loop()
            fut = loop.create_future()
            task = asyncio.create_task(worker(fut))
            await asyncio.sleep(0)
            task.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await task

        asyncio.run(run_cancel())

    def test_origin_tracking_depth_disables_sync_shortcut(self):
        async def helper(x):
            return x + 1

        async def driver(n):
            s = 0
            for i in range(n):
                s += await helper(i)
            return s

        old_depth = sys.get_coroutine_origin_tracking_depth()
        try:
            sys.set_coroutine_origin_tracking_depth(0)
            self.assertEqual(_run_coro_sync(driver(250)), sum(range(1, 251)))

            sys.set_coroutine_origin_tracking_depth(2)
            # Calling helper() directly should carry cr_origin, and driver() must
            # not bypass origin tracking.
            c = helper(5)
            self.assertIsNotNone(c.cr_origin)
            self.assertEqual(_run_coro_sync(c), 6)
            self.assertEqual(_run_coro_sync(driver(250)), sum(range(1, 251)))
        finally:
            sys.set_coroutine_origin_tracking_depth(old_depth)

    def test_getframe_and_closure_and_cellvar_coros(self):
        # Freevar closure coroutine
        offset = 7

        async def freevar_coro(x):
            return x + offset

        # Cellvar coroutine (gracefully not sync-inlined, still works)
        async def cellvar_coro(x):
            y = x + 1
            f = lambda: y
            return f()

        # sys._getframe() inside sync-inlined coroutine materializes its frame
        async def inspect_coro(x, inspect):
            if inspect:
                return sys._getframe(0).f_code.co_name
            return x + 1

        async def driver():
            s = 0
            for i in range(250):
                s += await freevar_coro(i)
                s += await cellvar_coro(i)
                r = await inspect_coro(i, i == 220)
                if i == 220:
                    self.assertEqual(r, "inspect_coro")
                else:
                    s += r
            return s

        expected = (
            sum(i + offset for i in range(250))
            + sum(i + 1 for i in range(250))
            + sum(i + 1 for i in range(250) if i != 220)
        )
        self.assertEqual(_run_coro_sync(driver()), expected)

    def test_settrace_disables_sync_shortcut(self):
        async def traced_leaf(x):
            return x + 1

        async def traced_driver(n):
            s = 0
            for i in range(n):
                s += await traced_leaf(i)
            return s

        # Warm up first under JIT without trace.
        self.assertEqual(_run_coro_sync(traced_driver(250)), sum(range(1, 251)))

        seen = []

        def tracer(frame, event, arg):
            if event == "call" and frame.f_code.co_name == "traced_leaf":
                seen.append(frame.f_code.co_name)
            return tracer

        sys.settrace(tracer)
        try:
            res = _run_coro_sync(traced_driver(10))
        finally:
            sys.settrace(None)
        self.assertEqual(res, sum(range(1, 11)))
        self.assertEqual(len(seen), 10)

    def test_sync_coro_inlining_confirmed_in_jit_dump(self):
        code = (
            "class Box:\n"
            "    async def bump(self, x, scale=1):\n"
            "        return x * scale + 1\n"
            "async def inner(x):\n"
            "    return x + 2\n"
            "async def outer(x):\n"
            "    return await inner(x)\n"
            "async def driver(b):\n"
            "    s = 0\n"
            "    for i in range(200):\n"
            "        s += await outer(i)\n"
            "        s += await b.bump(i, scale=2)\n"
            "    return s\n"
            "b = Box()\n"
            "for _ in range(3):\n"
            "    c = driver(b)\n"
            "    try:\n"
            "        c.send(None)\n"
            "    except StopIteration as e:\n"
            "        res = e.value\n"
            "assert res == sum((i + 2) + (i * 2 + 1) for i in range(200))\n"
        )
        env = os.environ.copy()
        env["PYTHON_METHOD_DUMP"] = "inline"
        proc = subprocess.run(
            [sys.executable, "-X", "jit=always", "-c", code],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        combined = proc.stdout + proc.stderr
        self.assertIn("kind=7", combined)
        self.assertIn("-> outer", combined)
        self.assertIn("-> Box.bump", combined)

    def test_sync_coro_avoids_coro_allocation(self):
        # With sync-coro inlining active, a tight loop awaiting a sync coroutine
        # does not allocate PyCoroObject instances (tracemalloc stays flat).
        # Pre-create the outer driver coroutine before tracemalloc.start() and
        # await it inside async main() so PyJIT's tracemalloc-faithful bypass
        # of generator/StopIteration freelists does not count the single outer
        # coroutine allocation.
        code = (
            "import asyncio, tracemalloc\n"
            "async def leaf(x):\n"
            "    return x + 1\n"
            "async def driver(n):\n"
            "    s = 0\n"
            "    for i in range(n):\n"
            "        s += await leaf(i)\n"
            "    return s\n"
            "async def main():\n"
            "    for _ in range(3):\n"
            "        assert await driver(400) == sum(range(1, 401))\n"
            "    c = driver(500)\n"
            "    tracemalloc.start()\n"
            "    tracemalloc.reset_peak()\n"
            "    cur1, _ = tracemalloc.get_traced_memory()\n"
            "    assert await c == sum(range(1, 501))\n"
            "    cur2, peak2 = tracemalloc.get_traced_memory()\n"
            "    tracemalloc.stop()\n"
            "    assert cur2 - cur1 == 0 and peak2 - cur1 == 0, (cur2 - cur1, peak2 - cur1)\n"
            "asyncio.run(main())\n"
        )
        proc = subprocess.run(
            [sys.executable, "-X", "jit=always", "-c", code],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)


class MethVarargsFastPathTests(unittest.TestCase):
    def test_builtin_and_descriptor_varargs_0_1_2_args(self):
        inst = _testcapi.MethInstance()
        bound_v = inst.meth_varargs
        bound_vk = inst.meth_varargs_keywords

        def run_all(i, obj):
            self.assertEqual(_testcapi.meth_varargs(), (_testcapi, ()))
            self.assertEqual(_testcapi.meth_varargs(i), (_testcapi, (i,)))
            self.assertEqual(_testcapi.meth_varargs(obj), (_testcapi, (obj,)))
            self.assertEqual(_testcapi.meth_varargs(i, obj), (_testcapi, (i, obj)))

            self.assertEqual(_testcapi.meth_varargs_keywords(), (_testcapi, (), None))
            self.assertEqual(_testcapi.meth_varargs_keywords(i), (_testcapi, (i,), None))
            self.assertEqual(_testcapi.meth_varargs_keywords(obj), (_testcapi, (obj,), None))

            self.assertEqual(inst.meth_varargs(), (inst, ()))
            self.assertEqual(inst.meth_varargs(i), (inst, (i,)))
            self.assertEqual(inst.meth_varargs(obj), (inst, (obj,)))
            self.assertEqual(inst.meth_varargs(i, obj), (inst, (i, obj)))

            self.assertEqual(inst.meth_varargs_keywords(), (inst, (), None))
            self.assertEqual(inst.meth_varargs_keywords(i), (inst, (i,), None))
            self.assertEqual(inst.meth_varargs_keywords(obj), (inst, (obj,), None))

            self.assertEqual(bound_v(), (inst, ()))
            self.assertEqual(bound_v(i), (inst, (i,)))
            self.assertEqual(bound_vk(), (inst, (), None))
            self.assertEqual(bound_vk(i), (inst, (i,), None))

            self.assertEqual(_testcapi.MethClass.meth_varargs(), (_testcapi.MethClass, ()))
            self.assertEqual(_testcapi.MethClass.meth_varargs(i), (_testcapi.MethClass, (i,)))
            self.assertEqual(_testcapi.MethStatic.meth_varargs(), (None, ()))
            self.assertEqual(_testcapi.MethStatic.meth_varargs(i), (None, (i,)))

            self.assertEqual(_testcapi.MethInstance.meth_varargs(inst), (inst, ()))
            self.assertEqual(_testcapi.MethInstance.meth_varargs(inst, i), (inst, (i,)))
            self.assertEqual(_testcapi.MethInstance.meth_varargs(inst, obj), (inst, (obj,)))
            self.assertEqual(_testcapi.MethInstance.meth_varargs(inst, i, obj), (inst, (i, obj)))

            # Non-retaining METH_VARARGS callees (exercise 1-tuple freelist recycle).
            self.assertIsNone(_testcapi.set_errno(0))
            self.assertEqual(_testcapi.W_STOPCODE(1), 383)

        # Mix inline ints, floats, strings, and GC-tracked lists/dicts.
        objs = [1.5, "hello", [1, 2], {"k": "v"}]
        for i in range(400):
            run_all(i, objs[i % len(objs)])

    def test_retained_1tuple_not_corrupted_by_recycle(self):
        # _testcapi.meth_varargs returns the args tuple itself (refcount > 1).
        # Subsequent 1-arg calls MUST NOT recycle or overwrite it!
        def collect_retained(n):
            kept = []
            for i in range(n):
                _, t = _testcapi.meth_varargs([i])
                kept.append(t)
                _ = _testcapi.W_STOPCODE(i & 0x7f)
            return kept

        kept = collect_retained(300)
        for i, t in enumerate(kept):
            self.assertEqual(t, ([i],))
        gc.collect()

    def test_varargs_exceptions_and_unbound_errors(self):
        def call_unbound_0():
            return _testcapi.MethInstance.meth_varargs()

        def call_unbound_bad_self(x):
            return _testcapi.MethInstance.meth_varargs(x)

        def call_bad_arg(x):
            return _testcapi.W_STOPCODE(x)

        for _ in range(250):
            with self.assertRaises(TypeError):
                call_unbound_0()
            with self.assertRaises(TypeError):
                call_unbound_bad_self(42)
            with self.assertRaises(TypeError):
                call_bad_arg("not-an-int")

    def test_varargs_fast_path_emitted_in_jit_ir(self):
        code = (
            "import _testcapi\n"
            "def f(inst, i):\n"
            "    a = _testcapi.meth_varargs()\n"
            "    b = _testcapi.meth_varargs(i)\n"
            "    c = inst.meth_varargs()\n"
            "    d = inst.meth_varargs(i)\n"
            "    e = _testcapi.MethInstance.meth_varargs(inst, i)\n"
            "    return a, b, c, d, e\n"
            "inst = _testcapi.MethInstance()\n"
            "for i in range(400):\n"
            "    r = f(inst, i)\n"
            "assert r[4] == (inst, (399,))\n"
        )
        env = os.environ.copy()
        env["PYTHON_METHOD_DUMP"] = "ir"
        proc = subprocess.run(
            [sys.executable, "-X", "jit=always", "-c", code],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        combined = proc.stdout + proc.stderr
        self.assertIn("call.CVarargs0", combined)
        self.assertIn("call.CVarargs1", combined)
        self.assertIn("Call.DescriptorVarargs", combined)


if __name__ == "__main__":
    unittest.main()
