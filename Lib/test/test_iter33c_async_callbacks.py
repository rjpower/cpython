import asyncio
import functools
import gc
import math
import operator
import sys
import unittest
import weakref


def _drive_coro(coro):
    """Synchronously drive a coroutine that does not suspend on I/O."""
    try:
        coro.send(None)
    except StopIteration as exc:
        return exc.value
    raise AssertionError("coroutine unexpectedly yielded")


class AsyncGenValueWrapperTests(unittest.TestCase):
    def test_yield_all_value_kinds(self):
        big_pos = 1 << 65
        big_neg = -(1 << 100)
        boundary_hi = (1 << 50) - 1
        boundary_lo = -(1 << 50)
        boxed_edge = 1 << 50
        sentinel = object()
        heap_list = [1, 2, 3]
        heap_dict = {"a": 1}

        async def agen():
            yield 0
            yield 1
            yield -1
            yield 1_000_000
            yield boundary_hi
            yield boundary_lo
            yield boxed_edge
            yield big_pos
            yield big_neg
            yield 0.0
            yield -0.0
            yield 2.5
            yield float("inf")
            yield float("-inf")
            yield float("nan")
            yield None
            yield True
            yield False
            yield "hello"
            yield b"bytes"
            yield sentinel
            yield heap_list
            yield heap_dict

        async def collect():
            out = []
            async for v in agen():
                out.append(v)
            return out

        res = _drive_coro(collect())
        self.assertEqual(res[0:9], [
            0, 1, -1, 1_000_000, boundary_hi, boundary_lo,
            boxed_edge, big_pos, big_neg,
        ])
        self.assertEqual(res[9], 0.0)
        self.assertEqual(math.copysign(1.0, res[9]), 1.0)
        self.assertEqual(res[10], 0.0)
        self.assertEqual(math.copysign(1.0, res[10]), -1.0)
        self.assertEqual(res[11], 2.5)
        self.assertTrue(math.isinf(res[12]) and res[12] > 0)
        self.assertTrue(math.isinf(res[13]) and res[13] < 0)
        self.assertTrue(math.isnan(res[14]))
        self.assertIsNone(res[15])
        self.assertIs(res[16], True)
        self.assertIs(res[17], False)
        self.assertEqual(res[18], "hello")
        self.assertEqual(res[19], b"bytes")
        self.assertIs(res[20], sentinel)
        self.assertIs(res[21], heap_list)
        self.assertIs(res[22], heap_dict)

    def test_nested_async_for_forwarding_numeric_and_heap(self):
        async def leaf(values):
            for v in values:
                yield v

        async def forward(gen, depth):
            if depth == 0:
                async for v in gen:
                    yield v
            else:
                async for v in forward(gen, depth - 1):
                    yield v

        payloads = [
            list(range(200)),
            [1_000_000 + i for i in range(200)],
            [float(i) * 0.25 for i in range(200)],
            [(1 << 70) + i for i in range(50)],
            [None, True, False, -0.0, {"k": 1}, [1, 2]],
        ]

        async def run():
            for payload in payloads:
                out = []
                async for x in forward(leaf(payload), 4):
                    out.append(x)
                self.assertEqual(len(out), len(payload))
                for got, exp in zip(out, payload):
                    self.assertEqual(got, exp)
                    if isinstance(exp, float) and exp == 0.0:
                        self.assertEqual(math.copysign(1.0, got),
                                         math.copysign(1.0, exp))

        asyncio.run(run())

    def test_asend_athrow_aclose_unboxed_values(self):
        async def echo():
            x = yield 100_000
            try:
                y = yield x + 0.5
            except ValueError as err:
                yield int(str(err)) + 1
                yield (1 << 80) + 7
                return
            yield y

        async def run():
            g = echo()
            first = await g.asend(None)
            self.assertEqual(first, 100_000)
            second = await g.asend(2_000_000)
            self.assertEqual(second, 2_000_000.5)
            third = await g.athrow(ValueError("41"))
            self.assertEqual(third, 42)
            fourth = await g.__anext__()
            self.assertEqual(fourth, (1 << 80) + 7)
            with self.assertRaises(StopAsyncIteration):
                await g.__anext__()

        asyncio.run(run())

    def test_aclose_ignored_yield_numeric_and_object(self):
        for payload in (123456, 3.5, -0.0, 1 << 70, None, [1, 2, 3]):
            async def stubborn(v=payload):
                try:
                    yield v
                except GeneratorExit:
                    yield v

            async def run():
                g = stubborn()
                got = await g.__anext__()
                self.assertEqual(got, payload)
                with self.assertRaises(RuntimeError):
                    await g.aclose()

            asyncio.run(run())

    def test_cyclic_gc_and_freelist_mixed_values(self):
        class Node:
            def __init__(self, idx):
                self.idx = idx
                self.ref = None

        refs = []

        async def make_cycles():
            for i in range(100):
                n = Node(i)
                n.ref = [n]
                refs.append(weakref.ref(n))
                yield i * 10_000
                yield float(i) + 0.5
                yield n
                yield None
                if i % 25 == 0:
                    gc.collect()

        async def run():
            seen = 0
            async for item in make_cycles():
                seen += 1
                if isinstance(item, Node):
                    item.ref.append(item)
            self.assertEqual(seen, 400)

        asyncio.run(run())
        gc.collect()
        alive = [r for r in refs if r() is not None]
        self.assertEqual(alive, [])

    def test_cyclic_gc_with_suspended_wrapped_value_in_trace(self):
        # Pause an async generator in a cycle with a yielded container and
        # force GC during tracing while wrapped values are allocated/freed.
        collected = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag
                self.cycle = None

        async def cyclic_agen():
            t = Tracked("in_agen")
            t.cycle = [t]
            for i in range(20):
                yield i + 500_000
                yield float(i) * 1.25
                yield t
                yield [t, i]

        def tracer(frame, event, arg):
            if event == "line":
                gc.collect()
            return tracer

        async def run():
            g = cyclic_agen()
            wr = weakref.ref(g)
            collected.append(wr)
            sys.settrace(tracer)
            try:
                out = []
                async for item in g:
                    out.append(item)
                self.assertEqual(len(out), 80)
            finally:
                sys.settrace(None)
            del g

        _drive_coro(run())
        gc.collect()
        self.assertIsNone(collected[0]())


class PreparedUnaryCallbackTests(unittest.TestCase):
    def test_min_max_sort_lambdas_and_closures(self):
        data = list(range(200))
        d = {i: (i * 37) % 199 for i in data}

        # Warm up both lambdas so JIT direct entry is exercised across calls.
        key_id = lambda x: x
        key_neg = lambda x: -x
        key_dict = lambda x: d[x]
        key_float = lambda x: float(x) * 0.5

        for _ in range(5):
            self.assertEqual(min(data, key=key_id), 0)
            self.assertEqual(max(data, key=key_id), 199)
            self.assertEqual(min(data, key=key_neg), 199)
            self.assertEqual(max(data, key=key_neg), 0)
            self.assertEqual(max(d, key=key_dict), max(d, key=d.__getitem__))
            self.assertEqual(min(d, key=key_dict), min(d, key=d.__getitem__))
            self.assertEqual(max(data, key=key_float), 199)

            arr = list(reversed(data))
            arr.sort(key=key_id)
            self.assertEqual(arr, data)

            arr2 = list(data)
            arr2.sort(key=key_dict)
            self.assertEqual([d[x] for x in arr2], sorted(d.values()))

        # Closure with mutable cellvar.
        bias = 100
        def closed(x):
            return (x + bias) % 50
        for _ in range(5):
            self.assertEqual(min(data, key=closed), 0)
            bias = 103
            self.assertEqual(min(data, key=closed), 47)
            bias = 100

    def test_python_funcs_defaults_varargs_kwonly_generators(self):
        data = list(range(60))

        def with_default(x, offset=1000):
            return offset - x

        def with_varargs(*args):
            return -args[0]

        def with_kwonly(x, *, scale=2):
            return x * scale

        def with_kwargs(x, **kw):
            return -x

        def gen_key(x):
            yield x

        for _ in range(4):
            self.assertEqual(min(data, key=with_default), 59)
            self.assertEqual(max(data, key=with_default), 0)
            self.assertEqual(min(data, key=with_varargs), 59)
            self.assertEqual(max(data, key=with_kwonly), 59)
            self.assertEqual(min(data, key=with_kwargs), 59)

            arr = list(reversed(data))
            arr.sort(key=with_default)
            self.assertEqual(arr, list(reversed(data)))

            arr2 = list(data)
            arr2.sort(key=with_varargs)
            self.assertEqual(arr2, list(reversed(data)))

            arr3 = list(reversed(data))
            arr3.sort(key=with_kwonly)
            self.assertEqual(arr3, data)

        # Generator function as key: returns a generator object (non-orderable)
        with self.assertRaises(TypeError):
            min([1, 2], key=gen_key)
        # Single element: key called once, no comparison needed.
        self.assertEqual(min([7], key=gen_key), 7)

    def test_c_builtins_and_callables(self):
        words = ["bb", "a", "dddd", "ccc"] * 20
        nums = [-50 + i for i in range(100)]
        mapping = {i: (i * 13) % 97 for i in range(100)}
        pairs = [(i, (i * 17) % 100) for i in range(100)]

        class CallableKey:
            def __init__(self, mult):
                self.mult = mult
            def __call__(self, x):
                return (x * self.mult) % 71

        ck = CallableKey(7)
        part = functools.partial(operator.add, 10)
        getter = operator.itemgetter(1)

        for _ in range(4):
            self.assertEqual(min(words, key=len), "a")
            self.assertEqual(max(words, key=len), "dddd")
            self.assertEqual(min(nums, key=abs), 0)
            self.assertEqual(max(nums, key=abs), -50)
            self.assertEqual(max(mapping, key=mapping.__getitem__),
                             max(mapping, key=lambda k: mapping[k]))
            self.assertEqual(max(pairs, key=getter)[1], 99)
            self.assertEqual(min(range(100), key=ck), 0)
            self.assertEqual(max(range(100), key=part), 99)

            wcopy = list(words)
            wcopy.sort(key=len)
            self.assertEqual([len(w) for w in wcopy], sorted(len(w) for w in words))

            ncopy = list(nums)
            ncopy.sort(key=abs)
            self.assertEqual(ncopy[0], 0)

            pcopy = list(pairs)
            pcopy.sort(key=getter)
            self.assertEqual([p[1] for p in pcopy], sorted(p[1] for p in pairs))

            ccopy = list(range(100))
            ccopy.sort(key=ck)
            self.assertEqual([ck(x) for x in ccopy], sorted(ck(x) for x in range(100)))

    def test_dynamic_self_mutation_mid_loop(self):
        # 1. Key function mutates its own __code__ mid-loop (both 1-arg and *args).
        ns = {}
        exec(
            "def alt_one_arg(x):\n"
            "    return -x\n"
            "def alt_varargs(*args):\n"
            "    return args[0] * 10\n"
            "def morphing_key(x):\n"
            "    if x == 30:\n"
            "        morphing_key.__code__ = alt_one_arg.__code__\n"
            "    return x\n"
            "def morphing_to_varargs(x):\n"
            "    if x == 20:\n"
            "        morphing_to_varargs.__code__ = alt_varargs.__code__\n"
            "    return x\n",
            ns,
        )
        morphing_key = ns["morphing_key"]
        morphing_to_varargs = ns["morphing_to_varargs"]

        data = list(range(100))
        # In max: 0..30 return x (maxval=30 at x=30), 31..99 return -x (<30).
        self.assertEqual(max(data, key=morphing_key), 30)

        arr = list(range(50))
        arr.sort(key=morphing_to_varargs)
        # 0..20 have keys 0..20; 21..49 have keys 210..490 -> still sorted!
        self.assertEqual(arr, list(range(50)))

        # 2. Key function enables sys.settrace mid-loop.
        events = []
        def tracer(frame, event, arg):
            events.append(event)
            return tracer

        def trace_trigger(x):
            if x == 40:
                sys.settrace(tracer)
            return x

        try:
            res = max(range(60), key=trace_trigger)
            self.assertEqual(res, 59)
            self.assertTrue(len(events) > 0)
        finally:
            sys.settrace(None)

        # 3. Key function triggers gc.collect() mid-loop.
        def gc_key(x):
            if x % 15 == 0:
                gc.collect()
            return -x

        self.assertEqual(min(range(60), key=gc_key), 59)
        arr_gc = list(range(60))
        arr_gc.sort(key=gc_key)
        self.assertEqual(arr_gc, list(reversed(range(60))))

    def test_exceptions_custom_lt_and_reentrancy(self):
        # Key function raising mid-loop.
        def failing_key(x):
            if x == 25:
                raise ZeroDivisionError("boom at 25")
            return x

        with self.assertRaisesRegex(ZeroDivisionError, "boom at 25"):
            max(range(50), key=failing_key)

        arr = list(range(50))
        with self.assertRaisesRegex(ZeroDivisionError, "boom at 25"):
            arr.sort(key=failing_key)
        # List contents must be preserved intact on error.
        self.assertEqual(arr, list(range(50)))

        # Custom __lt__ raising mid-loop.
        class BadCmp:
            def __init__(self, v):
                self.v = v
            def __lt__(self, other):
                if self.v == 10 or other.v == 10:
                    raise RuntimeError("cmp boom")
                return self.v < other.v

        with self.assertRaisesRegex(RuntimeError, "cmp boom"):
            min(range(20), key=lambda x: BadCmp(x))

        # Re-entrant list.sort mutating the list being sorted -> ValueError.
        target = list(range(50))
        def mutator(x):
            if x == 10:
                target.append(999)
            return x

        with self.assertRaises(ValueError):
            target.sort(key=mutator)

        # Nested min/max and nested list.sort on a separate list inside key=.
        inner = [3, 1, 2]
        def nested_key(x):
            local = [x + 2, x, x + 1]
            local.sort(key=lambda y: -y)
            return min(inner, key=lambda z: z + x) + local[0]

        self.assertEqual(max(range(40), key=nested_key), 39)
        outer = list(reversed(range(40)))
        outer.sort(key=nested_key)
        self.assertEqual(outer, list(range(40)))

    def test_empty_iterables_defaults_positional_and_errors(self):
        # Empty iterable with default=.
        self.assertEqual(min([], default=42, key=lambda x: x), 42)
        self.assertEqual(max([], default="empty", key=len), "empty")
        # Empty iterable with non-callable key must NOT raise TypeError.
        self.assertEqual(min([], default=99, key=123), 99)
        empty = []
        empty.sort(key=123)
        self.assertEqual(empty, [])

        # Empty iterable without default -> ValueError.
        with self.assertRaises(ValueError):
            min([], key=lambda x: x)
        with self.assertRaises(ValueError):
            max([], key=lambda x: x)

        # Non-empty with non-callable key -> TypeError.
        with self.assertRaises(TypeError):
            min([1, 2], key=123)
        with self.assertRaises(TypeError):
            [1, 2].sort(key=123)

        # Multiple positional args with key= and illegal default=.
        self.assertEqual(min(5, 2, 9, key=lambda x: -x), 9)
        self.assertEqual(max(5, 2, 9, key=lambda x: -x), 2)
        with self.assertRaises(TypeError):
            min(1, 2, default=0, key=lambda x: x)

        # key=None works identically to no key.
        self.assertEqual(min([3, 1, 2], key=None), 1)
        self.assertEqual(max([3, 1, 2], key=None), 3)
        lst = [3, 1, 2]
        lst.sort(key=None)
        self.assertEqual(lst, [1, 2, 3])

        # RecursionError inside key=.
        def recurse(x):
            return recurse(x)

        with self.assertRaises(RecursionError):
            min([1, 2, 3], key=recurse)
        with self.assertRaises(RecursionError):
            [1, 2, 3].sort(key=recurse)


if __name__ == "__main__":
    unittest.main()
