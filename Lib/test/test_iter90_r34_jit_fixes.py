"""Regression tests for Iter 90 (Round-34 JIT bug fixes).

Covers:
1. Method-JIT gen_emit_async_yield_fast guarding ag_yield_wrapped == 0.
2. Method-JIT asyncgen delegated await under pinned-chain list()/tuple() drain.
3. Method-JIT inline virtual frame pre-computing vslot_touched for loop locals.
4. Method-JIT & Trace-JIT dict.get CONST_PTR immutable identity hash predicate.
5. Trace-JIT side-exit NaN identity preservation (aliasing vs distinct ops).
"""

import gc
import sys
import types
import unittest


class TestIter90Round34JitFixes(unittest.TestCase):
    def test_asyncgen_unelided_yield_wrapped_not_leaked(self):
        async def agen(n):
            for i in range(n):
                yield i + 10

        co = agen.__code__
        n_instr = len(co.co_code) // 2
        lt = bytearray()
        for _ in range(n_instr):
            lt.extend([0x80 | (13 << 3) | 0, 0x02])
        agen.__code__ = co.replace(co_linetable=bytes(lt))

        async def consume(n):
            out = []
            async for v in agen(n):
                out.append(v)
            return out

        def drive(coro):
            try:
                coro.send(None)
            except StopIteration as e:
                return e.value
            self.fail("coroutine did not finish")

        for _ in range(400):
            res = drive(consume(3))
            self.assertEqual(res, [10, 11, 12])
            self.assertEqual([type(x) for x in res], [int, int, int])

    def test_asyncgen_await_under_pinned_drain_list_and_tuple(self):
        class IterAwait:
            def __init__(self):
                self.step = 0

            def __await__(self):
                return self

            def __iter__(self):
                return self

            def __next__(self):
                if self.step == 0:
                    self.step = 1
                    return "pause"
                raise StopIteration(100)

        async def agen2(n):
            s = 0
            for k in range(20):
                s += k
            x = await IterAwait()
            yield x + n + s
            yield 999

        async def agen1(n):
            s = 0
            for k in range(20):
                s += k
            x = await IterAwait()
            yield x + n + s

        def driver2(n):
            ag = agen2(n)
            v = yield from ag.__anext__()
            yield ("got", v)

        def driver1(n):
            ag = agen1(n)
            v = yield from ag.__anext__()
            yield ("got", v)

        for i in range(600):
            expected = ["pause", ("got", 290 + i)]
            self.assertEqual(list(driver2(i)), expected)
            self.assertEqual(tuple(driver2(i)), tuple(expected))
            self.assertEqual(list(driver1(i)), expected)
            self.assertEqual(tuple(driver1(i)), tuple(expected))

    def test_method_inline_vslot_loop_local_refcount_and_finalizer(self):
        class Box:
            __slots__ = ("v",)

        def callee(n, b):
            i = 0
            while True:
                if i >= n:
                    return i  # emitted before loop body assigns `t`
                t = b.v
                i += 1

        def mid(n, b):
            return callee(n, b)

        def caller(n, b):
            return callee(n, b)

        def nested_caller(n, b):
            return mid(n, b)

        b = Box()
        b.v = object()
        gc.collect()
        before = sys.getrefcount(b.v)
        for _ in range(3000):
            self.assertEqual(caller(3, b), 3)
            self.assertEqual(nested_caller(3, b), 3)
        self.assertEqual(sys.getrefcount(b.v) - before, 0)

        # Also verify __del__ is not suppressed for loop-assigned locals.
        finalized = 0

        class Tracked:
            def __del__(self):
                nonlocal finalized
                finalized += 1

        def callee_alloc(n):
            i = 0
            while True:
                if i >= n:
                    return i
                t = Tracked()
                i += 1

        def caller_alloc(n):
            return callee_alloc(n)

        for _ in range(500):
            self.assertEqual(caller_alloc(2), 2)
        gc.collect()
        self.assertEqual(finalized, 1000)

    def test_dict_get_const_ptr_mutable_types_and_module_class_swap(self):
        class A1:
            pass

        class A2:
            pass

        class RaisingHash:
            def __hash__(self):
                raise TypeError("RAISING_HASH")

        class UnhashableModule(types.ModuleType):
            __hash__ = None

        class RaisingModule(types.ModuleType):
            def __hash__(self):
                raise TypeError("MODULE_HASH")

        def make_lookup(key):
            def _tpl(d):
                r = None
                for _ in range(100):
                    r = d.get("SENTINEL")
                return r
            nc = tuple(key if c == "SENTINEL" else c
                       for c in _tpl.__code__.co_consts)
            return types.FunctionType(
                _tpl.__code__.replace(co_consts=nc), globals())

        # Case 1: mutable heap-type instance __class__ swap
        k1 = A1()
        d1 = {k1: "hit"}
        f1 = make_lookup(k1)
        for _ in range(400):
            self.assertEqual(f1(d1), "hit")
        k1.__class__ = RaisingHash
        with self.assertRaises(TypeError):
            f1(d1)

        # Case 2: mutable heap-type __hash__ set to None
        k2 = A2()
        d2 = {k2: "hit"}
        f2 = make_lookup(k2)
        for _ in range(400):
            self.assertEqual(f2(d2), "hit")
        A2.__hash__ = None
        with self.assertRaises(TypeError):
            f2(d2)

        # Case 3a: ModuleType instance __class__ swap to unhashable subclass
        m1 = types.ModuleType("iter90_mod1")
        dm1 = {m1: "mod_hit"}
        fm1 = make_lookup(m1)
        for _ in range(400):
            self.assertEqual(fm1(dm1), "mod_hit")
        m1.__class__ = UnhashableModule
        with self.assertRaises(TypeError):
            fm1(dm1)

        # Case 3b: ModuleType instance __class__ swap to raising __hash__
        m2 = types.ModuleType("iter90_mod2")
        dm2 = {m2: "mod_hit2"}
        fm2 = make_lookup(m2)
        for _ in range(400):
            self.assertEqual(fm2(dm2), "mod_hit2")
        m2.__class__ = RaisingModule
        with self.assertRaises(TypeError):
            fm2(dm2)

        # Case 4: Positive tests for permanently immutable identity-hashed keys
        class GoodKey:
            pass

        def helper_fn():
            return 1

        for good_k in (GoodKey, object(), None, helper_fn):
            dg = {good_k: "ok"}
            fg = make_lookup(good_k)
            for _ in range(400):
                self.assertEqual(fg(dg), "ok")
            self.assertIsNone(fg({}))

    def test_trace_exit_nan_identity_alias_vs_distinct(self):
        def f_alias(data):
            x = y = 0.0
            for v in data:
                x = v - v
                y = x
            return x is y, [x] == [y]

        def f_distinct(data):
            x = y = 0.0
            for v in data:
                x = v - v
                y = v - v
            return x is y, [x] == [y]

        def f_const_nan_distinct(n):
            x = y = 0.0
            for _ in range(n):
                x = float("nan")
                y = float("nan")
            return x is y, [x] == [y]

        def f_const_nan_alias(n):
            x = y = 0.0
            for _ in range(n):
                x = float("nan")
                y = x
            return x is y, [x] == [y]

        data = [1.0] * 3000 + [float("inf")]
        for _ in range(10):
            self.assertEqual(f_alias(data), (True, True))
            self.assertEqual(f_distinct(data), (False, False))
        for _ in range(5):
            self.assertEqual(f_const_nan_distinct(200), (False, False))
            self.assertEqual(f_const_nan_alias(200), (True, True))

    def test_r35_metatype_nondata_descr_mutated_to_data(self):
        class D:
            def __get__(self, obj, tp=None):
                return "descr"

        class Meta(type):
            pass

        class C1(metaclass=Meta):
            x = 111
        class C2(metaclass=Meta):
            x = 222
        class C3(metaclass=Meta):
            x = 333
        class C4(metaclass=Meta):
            x = 444
        class C5(metaclass=Meta):
            x = 555

        def f(objs):
            s = None
            for o in objs:
                s = o.x
            return s

        for _ in range(5):
            f([C1, C2, C3, C4, C5] * 20)
        Meta.x = D()
        big = [C1, C2, C3, C4, C5] * 50
        for _ in range(500):
            f(big)
        D.__set__ = lambda self, obj, val: None
        self.assertEqual([f([c]) for c in (C1, C2, C3, C4, C5)], ["descr"] * 5)

    def test_r35_metatype_module_reclassed_to_data_descr(self):
        class ModDescr(types.ModuleType):
            def __get__(self, obj, tp=None):
                return "mod_descr"
            def __set__(self, obj, val):
                pass

        class Meta(type):
            pass

        class C1(metaclass=Meta):
            x = 11
        class C2(metaclass=Meta):
            x = 22
        class C3(metaclass=Meta):
            x = 33
        class C4(metaclass=Meta):
            x = 44
        class C5(metaclass=Meta):
            x = 55

        def f(objs):
            s = None
            for o in objs:
                s = o.x
            return s

        m = types.ModuleType("m_descr")
        for _ in range(5):
            f([C1, C2, C3, C4, C5] * 20)
        Meta.x = m
        big = [C1, C2, C3, C4, C5] * 50
        for _ in range(500):
            f(big)
        m.__class__ = ModDescr
        self.assertEqual([f([c]) for c in (C1, C2, C3, C4, C5)], ["mod_descr"] * 5)

    def test_r36_trace_array_dict_no_reentrant_eq(self):
        import array

        called = [0]
        armed = [False]
        cls = array.array
        ns = vars(array)

        def inner_hot(n):
            s = 0
            for i in range(n):
                s += i * 3
            return s

        def outer_hot(a, n):
            s = 0.0
            for i in range(n):
                s += a[i & 7]
            return s

        class Evil:
            def __hash__(self):
                return hash("array")
            def __eq__(self, other):
                if not armed[0]:
                    return False
                called[0] += 1
                if called[0] == 1:
                    inner_hot(2000)
                return False

        evil = Evil()
        del ns["array"]
        try:
            ns[evil] = 0
            ns["array"] = cls
            armed[0] = True
            a = cls("d", [1.0] * 8)
            r = 0.0
            for _ in range(30):
                r = outer_hot(a, 1000)
            self.assertEqual(r, 1000.0)
            self.assertEqual(called[0], 0)
        finally:
            armed[0] = False
            ns.pop(evil, None)
            ns["array"] = cls

    def test_r36_trace_cleared_local_no_leak_or_clobber(self):
        class Tracked:
            pass

        def noop(v):
            return v

        def f_leak(n, o, bind_at):
            i = 0
            while i < n:
                if i == bind_at:
                    x = o
                    i += 1
                    continue
                x = i
                noop(x)
                del x
                i += 1

        def f_clobber(n, o, bind_at, exit_at):
            i = 0
            got = None
            while i < n:
                if i == bind_at:
                    x = o
                    i += 1
                    continue
                if i == exit_at:
                    got = x
                    break
                x = i
                noop(x)
                del x
                i += 1
            return got

        o = Tracked()
        for _ in range(30):
            f_leak(1000, o, -1)
            f_clobber(1000, o, -1, -1)

        before = sys.getrefcount(o)
        for _ in range(50):
            f_leak(200, o, 5)
        after = sys.getrefcount(o)
        self.assertEqual(after - before, 0)
        self.assertIs(f_clobber(200, o, 5, 6), o)


if __name__ == "__main__":
    unittest.main()
