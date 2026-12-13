"""Regression tests for PyJIT C/runtime fast paths."""

from collections import deque
import ctypes
import functools
import gc
import sys
import unittest


class StrSub(str):
    pass


class CustomDeque(deque):
    def __iter__(self):
        for item in super().__iter__():
            yield item.upper()


class DequeJoinFastPathTests(unittest.TestCase):
    def test_empty_and_singleton_deques(self):
        self.assertEqual("".join(deque()), "")
        self.assertEqual(",".join(deque()), "")
        self.assertEqual("--".join(deque()), "")
        self.assertEqual("\u00e9".join(deque()), "")
        self.assertEqual(StrSub(",").join(deque()), "")

        s = "hello"
        res = ",".join(deque([s]))
        self.assertEqual(res, "hello")
        self.assertIs(type(res), str)

        sub = StrSub("world")
        res_sub = ",".join(deque([sub]))
        self.assertEqual(res_sub, "world")
        self.assertIs(type(res_sub), str)

        res_u = ",".join(deque(["caf\u00e9"]))
        self.assertEqual(res_u, "caf\u00e9")

        with self.assertRaises(TypeError):
            ",".join(deque([123]))

    def test_multi_block_and_rotated_deques(self):
        for sep in ("", ",", "::", " | "):
            parts = [f"item{i}" if i % 5 else "" for i in range(200)]
            d = deque(parts)
            d.rotate(37)
            expected = sep.join(list(d))
            self.assertEqual(sep.join(d), expected)

            d2 = deque(parts[:15])
            d2.popleft()
            d2.popleft()
            d2.append("tail_longer_than_16_chars_0123456789")
            self.assertEqual(sep.join(d2), sep.join(list(d2)))

    def test_all_empty_strings(self):
        d = deque(["", "", "", ""])
        self.assertEqual("".join(d), "")
        self.assertEqual(",".join(d), ",,,")

    def test_fallback_on_non_ascii_subclass_and_non_str(self):
        d_unicode = deque(["ascii", "caf\u00e9", "end"])
        self.assertEqual("-".join(d_unicode), "ascii-caf\u00e9-end")
        self.assertEqual("\u2014".join(deque(["a", "b", "c"])), "a\u2014b\u2014c")

        d_sub = deque(["a", StrSub("b"), "c"])
        self.assertEqual(",".join(d_sub), "a,b,c")
        self.assertIs(type(",".join(d_sub)), str)

        d_bad = deque(["a", "b", 42])
        with self.assertRaises(TypeError):
            ",".join(d_bad)

    def test_deque_subclass_respects_custom_iter(self):
        cd = CustomDeque(["a", "b", "c"])
        self.assertEqual(",".join(cd), "A,B,C")
        self.assertEqual("".join(CustomDeque(["x"])), "X")
        self.assertEqual("".join(CustomDeque()), "")

    def test_capi_unicode_join_separator_validation(self):
        py_join_null = ctypes.pythonapi.PyUnicode_Join
        py_join_null.argtypes = [ctypes.c_void_p, ctypes.py_object]
        py_join_null.restype = ctypes.py_object

        # NULL separator defaults to space in C-API PyUnicode_Join
        self.assertEqual(py_join_null(None, deque(["a", "b", "c"])), "a b c")
        self.assertEqual(py_join_null(None, deque(["solo"])), "solo")
        self.assertEqual(py_join_null(None, deque()), "")

        # Non-str separator must fall back to CPython's standard handling
        py_join_obj = ctypes.pythonapi.PyUnicode_Join
        py_join_obj.argtypes = [ctypes.py_object, ctypes.py_object]
        py_join_obj.restype = ctypes.py_object

        bad_sep = object()
        with self.assertRaises(TypeError):
            py_join_obj(bad_sep, deque(["a", "b"]))
        self.assertEqual(py_join_obj(bad_sep, deque()), "")
        self.assertEqual(py_join_obj(bad_sep, deque(["solo"])), "solo")
        # Same check for list/tuple fast paths
        with self.assertRaises(TypeError):
            py_join_obj(bad_sep, ["a", "b"])
        self.assertEqual(py_join_obj(bad_sep, []), "")
        self.assertEqual(py_join_obj(bad_sep, ("solo",)), "solo")


class VectorCallJitDirectTests(unittest.TestCase):
    def test_vectorcall_c_to_jit_arities_and_consts(self):
        def f0():
            return 42

        def f1_odd_const(x):
            return x + 17

        def f2_even_const(x, y):
            return (x + 1) * (y + 2)

        def f3(a, b, c):
            return a + b + c

        def f4(a, b, c, d):
            return a * b + c * d

        for _ in range(200):
            self.assertEqual(f0(), 42)
            self.assertEqual(f1_odd_const(3), 20)
            self.assertEqual(f2_even_const(2, 3), 15)
            self.assertEqual(f3(1, 2, 3), 6)
            self.assertEqual(f4(2, 3, 4, 5), 26)

        self.assertEqual(list(map(f1_odd_const, range(20))), [i + 17 for i in range(20)])
        self.assertEqual(
            list(map(f2_even_const, range(10), range(10))),
            [(i + 1) * (i + 2) for i in range(10)],
        )
        self.assertEqual(
            list(map(f3, range(10), range(10), range(10))),
            [3 * i for i in range(10)],
        )
        self.assertEqual(
            list(map(f4, range(10), range(10), range(10), range(10))),
            [2 * i * i for i in range(10)],
        )
        self.assertEqual(functools.reduce(f2_even_const, [1, 2, 3]), 45)

    def test_vectorcall_jit_direct_exception_and_recursion(self):
        def boom(x):
            if x == 15:
                raise ValueError("boom")
            return x + 1

        for _ in range(100):
            boom(0)
        with self.assertRaises(ValueError):
            list(map(boom, range(20)))

        def rec(n):
            if n <= 0:
                return 0
            return list(map(rec, (n - 1,)))[0] + 1

        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(80)
            with self.assertRaises(RecursionError):
                rec(200)
        finally:
            sys.setrecursionlimit(old_limit)


class DeallocAndFastPathTests(unittest.TestCase):
    def test_deep_nested_container_trashcan_dealloc(self):
        # Exercises deep GC dealloc unwinding and trashcan deposit/drain.
        node = []
        for _ in range(50000):
            node = [node]
        del node
        gc.collect()

        d = {}
        for _ in range(20000):
            d = {"next": d}
        del d
        gc.collect()

    def test_unicode_dealloc_paths(self):
        # Short ASCII (freelist), long ASCII (> 32B direct free), non-ASCII,
        # mortal interned, and str subclass.
        for i in range(200):
            _ = f"s{i}"
            _ = "x" * (40 + (i % 64))
            _ = f"caf\u00e9_{i}"
            _ = StrSub(f"sub_{i}")
            _ = sys.intern(f"mortal_intern_{i}_{'z' * 20}")
        gc.collect()

    def test_member_and_getset_descriptors(self):
        s = slice(1, 10, 2)
        self.assertEqual((s.start, s.stop, s.step), (1, 10, 2))
        r = range(3, 15, 3)
        self.assertEqual((r.start, r.stop, r.step), (3, 15, 3))

        class Box:
            __slots__ = ("a", "b")

            def __init__(self, a):
                self.a = a

            def method(self):
                return self.a

        b = Box(7)
        self.assertEqual(b.a, 7)
        self.assertIs(b.__class__, Box)
        self.assertEqual(b.method(), 7)
        self.assertEqual(getattr(b, "b", "missing"), "missing")
        with self.assertRaises(AttributeError):
            _ = b.b

    def test_call_bind_dict_destinations(self):
        def target(a, b=2, *, c=3, **kw):
            return (a, b, c, kw)

        def only_varkw(**kw):
            return kw

        # Combined unicode dict with deletions & non-interned key
        kw = {"b": 20, "drop": 99, "extra": 40}
        del kw["drop"]
        non_interned_c = "".join(["c"])
        kw[non_interned_c] = 30
        self.assertEqual(target(*(1,), **kw), (1, 20, 30, {"extra": 40}))
        self.assertEqual(only_varkw(**kw), {"b": 20, "c": 30, "extra": 40})

        # Split-table instance __dict__ passed as **kwargs
        class Holder:
            def __init__(self):
                self.b = 22
                self.c = 33

        h = Holder()
        self.assertEqual(target(*(1,), **h.__dict__), (1, 22, 33, {}))

        # Error cases must preserve TypeError semantics
        with self.assertRaises(TypeError):
            target(*(1,), **{"a": 9})
        with self.assertRaises(TypeError):
            target(*(1,), **{1: "bad_key"})

        def no_varkw(a, b=2):
            return a + b

        with self.assertRaises(TypeError):
            no_varkw(*(1,), **{"unexpected": 5})

    def test_large_dict_iter_and_general_key_lookup(self):
        d = {f"k{i}": i for i in range(500)}
        for i in range(0, 500, 7):
            del d[f"k{i}"]
        self.assertEqual(list(d.keys()), [k for k in d])
        self.assertEqual(list(reversed(d.keys())), list(d.keys())[::-1])
        self.assertEqual(list(d.items()), [(k, d[k]) for k in d])

        # General-key dict with non-interned Unicode lookup
        gd = {1: "one", "alpha": "first", (2, 3): "tuple"}
        for _ in range(50):
            probe = "".join(["al", "pha"])
            self.assertEqual(gd[probe], "first")
            self.assertIn(probe, gd)


class JitEntry0MirrorTests(unittest.TestCase):
    def test_entry0_default_args_deopt_and_monitoring(self):
        def fn(x, y=10):
            return x + y

        # Warm into JIT and exercise both exact-arity and default-arg vectorcall
        for i in range(400):
            self.assertEqual(fn(i), i + 10)
            self.assertEqual(fn(i, 3), i + 3)
        self.assertEqual(list(map(fn, range(30))), [i + 10 for i in range(30)])
        self.assertEqual(
            list(map(fn, range(30), range(30))),
            [2 * i for i in range(30)],
        )

        # Force specialization change / deopt / recompile and re-call via C vectorcall
        self.assertEqual(list(map(fn, ["a", "b"], ["1", "2"])), ["a1", "b2"])
        self.assertEqual(list(map(fn, range(100))), [i + 10 for i in range(100)])

        # Toggle sys.monitoring on the compiled function (sets exec->observe != NULL)
        tool_id = 3
        hits = []
        sys.monitoring.use_tool_id(tool_id, "jit_entry0_test")
        try:
            sys.monitoring.register_callback(
                tool_id,
                sys.monitoring.events.PY_START,
                lambda code, off: hits.append(code.co_name),
            )
            sys.monitoring.set_local_events(
                tool_id, fn.__code__, sys.monitoring.events.PY_START
            )
            self.assertEqual(list(map(fn, range(5))), [10, 11, 12, 13, 14])
            self.assertEqual(len(hits), 5)
            sys.monitoring.set_local_events(tool_id, fn.__code__, 0)
            self.assertEqual(list(map(fn, range(5))), [10, 11, 12, 13, 14])
        finally:
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, None
            )
            sys.monitoring.free_tool_id(tool_id)


class SuperCacheAndJitTests(unittest.TestCase):
    def test_super_diamond_mi_and_mutations(self):
        class A:
            const_int = 7
            const_str = "base"

            def m(self, x):
                return x + 1

            @staticmethod
            def sm(x):
                return x * 2

            @classmethod
            def cm(cls, x):
                return (cls.__name__, x)

            @property
            def prop(self):
                return self._v + 100

        class B(A):
            def m(self, x):
                return super().m(x) + 10

        class C(A):
            def m(self, x):
                return super().m(x) + 100

        class D(B, C):
            def __init__(self, v):
                self._v = v

            def m(self, x):
                return super().m(x) + 1000

            def get_all(self, x):
                return (
                    super().m(x),
                    super().const_int,
                    super().const_str,
                    super().sm(x),
                    super().cm(x),
                    super().prop,
                )

            @classmethod
            def call_cm(cls, x):
                return super().cm(x)

        d = D(5)
        for i in range(400):
            self.assertEqual(d.m(i), i + 1111)
            self.assertEqual(
                d.get_all(i),
                (i + 111, 7, "base", i * 2, ("D", i), 105),
            )
            self.assertEqual(D.call_cm(i), ("D", i))

        # Dynamic class dict mutation must invalidate super_cache immediately
        A.const_int = 99
        C.m = lambda self, x: super(C, self).m(x) + 200
        for i in range(50):
            self.assertEqual(d.m(i), i + 1211)
            self.assertEqual(d.get_all(i)[1], 99)

        # Dynamic __bases__ mutation
        class AltBase:
            const_int = 555

            def m(self, x):
                return x + 5000

        class E(A):
            def run(self, x):
                return (super().m(x), super().const_int)

        e = E()
        for i in range(300):
            self.assertEqual(e.run(i), (i + 1, 99))
        E.__bases__ = (AltBase,)
        for i in range(50):
            self.assertEqual(e.run(i), (i + 5000, 555))

        # sys._clear_type_cache() safety
        sys._clear_type_cache()
        self.assertEqual(e.run(3), (5003, 555))

    def test_super_dynamic_descriptor_and_custom_getattribute(self):
        class MutableDescr:
            pass

        inst = MutableDescr()

        class Base:
            attr = inst

            def ping(self):
                return "base"

        class Sub(Base):
            def get_attr(self):
                return super().attr

        s = Sub()
        for _ in range(300):
            self.assertIs(s.get_attr(), inst)

        # Dynamically turn MutableDescr into a descriptor after super_cache warmup
        MutableDescr.__get__ = lambda self, obj, tp=None: ("bound", obj is s, tp is Sub)
        for _ in range(50):
            self.assertEqual(s.get_attr(), ("bound", True, True))

        # Custom __getattribute__ on subclass
        log = []

        class CustomGA(Base):
            def __getattribute__(self, name):
                log.append(name)
                return super().__getattribute__(name)

            def call_ping(self):
                return super().ping()

        cg = CustomGA()
        for _ in range(300):
            self.assertEqual(cg.call_ping(), "base")
        self.assertEqual(cg.ping(), "base")
        self.assertIn("ping", log)

        # Unbound super(Base) descriptor protocol
        u = super(Sub)
        self.assertIs(u.__get__(None, Sub), u)
        self.assertEqual(u.__get__(s, Sub).ping(), "base")


class PolymorphicNativeCallFastPathTests(unittest.TestCase):
    def test_polymorphic_native_calls_0_1_2_args(self):
        def call0(fn):
            return fn()

        def call1(fn, a):
            return fn(a)

        def call2(fn, a, b):
            return fn(a, b)

        def call_method1(obj_and_arg):
            obj, arg = obj_and_arg
            return obj.get(arg, -1)

        s = "hello"
        lst = [1, 2, 3]
        d = {"a": 10}
        fns0 = [s.upper, lst.copy, d.copy, dict, list, lambda: "py"]
        fns1 = [len, abs, str.upper, list.copy, int, tuple, lambda x: x]
        fns2 = [pow, divmod, str.split, dict.get, zip, lambda a, b: (a, b)]

        for _ in range(400):
            self.assertEqual(call0(fns0[0]), "HELLO")
            self.assertEqual(call0(fns0[1]), [1, 2, 3])
            self.assertEqual(call0(fns0[2]), {"a": 10})
            self.assertEqual(call0(fns0[3]), {})
            self.assertEqual(call0(fns0[4]), [])
            self.assertEqual(call0(fns0[5]), "py")

            self.assertEqual(call1(fns1[0], lst), 3)
            self.assertEqual(call1(fns1[1], -7), 7)
            self.assertEqual(call1(fns1[2], "ab"), "AB")
            self.assertEqual(call1(fns1[3], lst), [1, 2, 3])
            self.assertEqual(call1(fns1[4], "12"), 12)
            self.assertEqual(call1(fns1[5], [4, 5]), (4, 5))
            self.assertEqual(call1(fns1[6], 99), 99)

            self.assertEqual(call2(fns2[0], 2, 5), 32)
            self.assertEqual(call2(fns2[1], 17, 5), (3, 2))
            self.assertEqual(call2(fns2[2], "a,b", ","), ["a", "b"])
            self.assertEqual(call2(fns2[3], d, "a"), 10)
            self.assertEqual(list(call2(fns2[4], [1, 2], [3, 4])), [(1, 3), (2, 4)])
            self.assertEqual(call2(fns2[5], 1, 2), (1, 2))

            self.assertEqual(call_method1((d, "a")), 10)

        # Wrong arities must still raise TypeError cleanly
        with self.assertRaises(TypeError):
            call0(len)
        with self.assertRaises(TypeError):
            call1(s.upper, 1)
        with self.assertRaises(TypeError):
            call2(len, lst, 1)


class ContainerFastPathTests(unittest.TestCase):
    def test_two_int_tuple_dict_lookup_and_parity(self):
        # Large pair dict with collisions & tombstones (mimics BPE pair counting)
        counts = {}
        pairs = [(i, i + 1) for i in range(400)]
        for p in pairs:
            counts[p] = counts.get(p, 0) + 1
        for i in range(0, 400, 3):
            del counts[(i, i + 1)]
        for i in range(400):
            key = (i, i + 1)  # fresh 2-tuple each time
            if i % 3 == 0:
                self.assertNotIn(key, counts)
                self.assertIsNone(counts.get(key))
            else:
                self.assertIn(key, counts)
                self.assertEqual(counts[key], 1)

        # Negative, 51-bit boundary, and heap-int 2-tuples
        edge_keys = [
            (-1, -2),
            (0, 0),
            (-(1 << 49), (1 << 49) - 1),
            (1 << 60, -(1 << 60)),
        ]
        ed = {k: idx for idx, k in enumerate(edge_keys)}
        for idx, (a, b) in enumerate(edge_keys):
            self.assertEqual(ed[(a, b)], idx)

        # Numeric & subclass equality parity: (1, 2) == (1.0, True) etc.
        d = {(1.0, True): "float_bool", (0, -0.0): "zeros"}
        self.assertEqual(d[(1, 1)], "float_bool")
        self.assertEqual(d[(0, 0)], "zeros")
        d2 = {(1, 1): "ints", (0, 0): "int_zeros"}
        self.assertEqual(d2[(1.0, True)], "ints")
        self.assertEqual(d2[(False, -0.0)], "int_zeros")

        class TupleSub(tuple):
            pass

        d3 = {TupleSub((5, 6)): "sub"}
        self.assertEqual(d3[(5, 6)], "sub")

        class EqToOne:
            def __hash__(self):
                return hash(1)

            def __eq__(self, other):
                return other == 1

        d4 = {(EqToOne(), 2): "custom"}
        self.assertEqual(d4[(1, 2)], "custom")

    def test_list_contains_fast_paths_and_edge_cases(self):
        ints = list(range(100))
        self.assertIn(0, ints)
        self.assertIn(99, ints)
        self.assertNotIn(100, ints)
        self.assertNotIn(-1, ints)

        # Numeric & bool cross-type equality
        self.assertIn(1, [1.0])
        self.assertIn(1, [True])
        self.assertIn(0, [False])
        self.assertIn(0, [-0.0])
        self.assertIn(1.0, [1])
        self.assertIn(True, [1])
        self.assertNotIn(1, [2**80])
        self.assertIn(2**80, [1, 2, 2**80])

        # NaN identity vs distinct NaN
        nan = float("nan")
        self.assertIn(nan, [1, nan, 2])
        self.assertNotIn(float("nan"), [1, nan, 2])

        # Exact str fast path + subclass & non-interned strings
        strs = [1, 2.5, "alpha", "beta", StrSub("gamma")]
        self.assertIn("".join(["al", "pha"]), strs)
        self.assertIn("".join(["gam", "ma"]), strs)
        self.assertNotIn("delta", strs)

        # Custom __eq__ that mutates the list during scan
        class Mutator:
            def __init__(self, target):
                self.target = target

            def __eq__(self, other):
                self.target.clear()
                return False

        lst = [1, 2, None, 3, 4]
        lst[2] = Mutator(lst)
        self.assertNotIn(4, lst)
        self.assertEqual(lst, [])

    def test_zip_two_seq_fast_path_and_edge_cases(self):
        # list/tuple combinations, reused tuple and escaped tuple
        l1 = [1, 2, 3, 4]
        l2 = [10, 20, 30]
        t1 = (1, 2, 3, 4)
        t2 = (10, 20, 30)

        for seq1, seq2 in ((l1, l2), (t1, t2), (l1, t2), (t1, l2)):
            acc = []
            for a, b in zip(seq1, seq2):
                acc.append((a, b))
            self.assertEqual(acc, [(1, 10), (2, 20), (3, 30)])
            self.assertEqual(list(zip(seq1, seq2)), [(1, 10), (2, 20), (3, 30)])

        # Dict key counting over zip(ids, ids[1:]) (BPE pattern)
        ids = [1, 2, 3, 1, 2, 3, 1, 2]
        counts = {}
        for pair in zip(ids, ids[1:]):
            counts[pair] = counts.get(pair, 0) + 1
        self.assertEqual(counts, {(1, 2): 3, (2, 3): 2, (3, 1): 2})

        # Aliased iterator: zip(it, it)
        it = iter([10, 20, 30, 40, 50])
        self.assertEqual(list(zip(it, it)), [(10, 20), (30, 40)])

        # List truncation during iteration + staying exhausted after growth
        a = [1, 2, 3, 4]
        b = [10, 20, 30, 40]
        z = zip(a, b)
        self.assertEqual(next(z), (1, 10))
        b.pop()
        b.pop()
        self.assertEqual(next(z), (2, 20))
        with self.assertRaises(StopIteration):
            next(z)
        b.extend([99, 100])
        with self.assertRaises(StopIteration):
            next(z)

        # strict=True
        self.assertEqual(
            list(zip([1, 2], [3, 4], strict=True)), [(1, 3), (2, 4)]
        )
        with self.assertRaises(ValueError):
            list(zip([1, 2], [3], strict=True))
        with self.assertRaises(ValueError):
            list(zip([1], [3, 4], strict=True))

        # Re-entrant __del__ while recycling zip's result tuple
        reentered = []
        z_holder = []

        class ReenterOnDel:
            def __del__(self):
                if z_holder:
                    z_obj = z_holder.pop()
                    reentered.append(next(z_obj, None))

        src1 = [ReenterOnDel(), 2, 3]
        z2 = zip(src1, [10, 20, 30])
        z_holder.append(z2)
        first = next(z2)
        src1[0] = None  # drop list's ref so zip's result tuple holds the sole ref
        del first  # drop external ref so result tuple is uniquely referenced
        second = next(z2)
        self.assertEqual(second, (2, 20))
        self.assertEqual(reentered, [(3, 30)])


class PlainInstanceCheckAndTypeCallTests(unittest.TestCase):
    def test_plain_instancecheck_flag_metaclass_mutations(self):
        import abc

        # 1. Plain metaclass (no __instancecheck__ override): fast path.
        class PlainMeta(type):
            pass

        class SubPlainMeta(PlainMeta):
            pass

        class Expr(metaclass=PlainMeta):
            pass

        class SubExpr(Expr):
            pass

        class DeepExpr(metaclass=SubPlainMeta):
            pass

        e = SubExpr()
        d = DeepExpr()
        other = object()

        def check_hot(obj, cls):
            return isinstance(obj, cls)

        for _ in range(300):
            self.assertTrue(check_hot(e, Expr))
            self.assertFalse(check_hot(other, Expr))
            self.assertTrue(check_hot(d, DeepExpr))
            self.assertFalse(check_hot(e, DeepExpr))
            self.assertTrue(isinstance(e, (int, Expr)))
            self.assertFalse(isinstance(other, (int, Expr)))

        # 2. Dynamic PlainMeta.__instancecheck__ override must immediately
        # invalidate the flag on PlainMeta AND SubPlainMeta.
        calls = []

        def custom_check(cls, inst):
            calls.append((cls, inst))
            return getattr(inst, "magic", False)

        PlainMeta.__instancecheck__ = custom_check
        try:
            class Fake:
                magic = True

            f = Fake()
            self.assertTrue(check_hot(f, Expr))
            self.assertTrue(check_hot(f, DeepExpr))
            self.assertFalse(check_hot(other, Expr))
            self.assertEqual(len(calls), 3)
        finally:
            del PlainMeta.__instancecheck__

        # After deleting the override, plain behavior returns.
        self.assertTrue(check_hot(e, Expr))
        self.assertFalse(check_hot(other, Expr))

        # 3. Metaclass with static __instancecheck__ override.
        class CustomMeta(type):
            def __instancecheck__(cls, inst):
                return inst == 42

        class Only42(metaclass=CustomMeta):
            pass

        for _ in range(200):
            self.assertTrue(check_hot(42, Only42))
            self.assertFalse(check_hot(43, Only42))

        # 4. abc.ABCMeta virtual subclass registration.
        class MyABC(metaclass=abc.ABCMeta):
            pass

        class VirtualImpl:
            pass

        MyABC.register(VirtualImpl)
        v = VirtualImpl()
        for _ in range(200):
            self.assertTrue(check_hot(v, MyABC))
            self.assertFalse(check_hot(other, MyABC))

        # 5. Mutating Meta.__bases__ from PlainMeta -> CustomMeta.
        class MutableMeta(PlainMeta):
            pass

        class Target(metaclass=MutableMeta):
            pass

        class SubTarget(Target):
            pass

        st = SubTarget()
        for _ in range(100):
            self.assertTrue(check_hot(st, Target))
            self.assertFalse(check_hot(42, Target))

        MutableMeta.__bases__ = (CustomMeta,)
        self.assertTrue(check_hot(42, Target))
        self.assertFalse(check_hot(st, Target))

    def test_object_new_and_type_call_fast_paths(self):
        import abc

        # Default object.__new__ + object.__init__
        class Bare:
            pass

        for _ in range(200):
            b = Bare()
            self.assertIs(type(b), Bare)
        with self.assertRaises(TypeError):
            Bare(1)
        with self.assertRaises(TypeError):
            Bare(x=1)

        # Default object.__new__ + Python __init__ (pos & kw args, error path)
        class Point:
            def __init__(self, x, y=0):
                if x < 0:
                    raise ValueError("neg")
                self.x = x
                self.y = y

        for i in range(200):
            p = Point(i, y=i + 1)
            self.assertEqual((p.x, p.y), (i, i + 1))
        with self.assertRaises(ValueError):
            Point(-1)

        # Abstract class: excess args error precedes abstract error
        class Abs(abc.ABC):
            @abc.abstractmethod
            def f(self):
                pass

        with self.assertRaisesRegex(TypeError, "Can't instantiate abstract class"):
            Abs()
        with self.assertRaisesRegex(TypeError, "takes no arguments"):
            Abs(1)

        # Custom __new__ returning instance, subclass, or non-instance
        inits = []

        class CustomNew:
            def __new__(cls, mode, val=0):
                if mode == "other":
                    return val
                return super().__new__(cls)

            def __init__(self, mode, val=0):
                inits.append((mode, val))

        for i in range(100):
            self.assertEqual(CustomNew("other", val=i), i)
        self.assertEqual(inits, [])
        inst = CustomNew("self", val=7)
        self.assertIsInstance(inst, CustomNew)
        self.assertEqual(inits, [("self", 7)])

        # C-API __init__ subclass (dict) with kwargs
        class MyDict(dict):
            pass

        d = MyDict(a=1, b=2)
        self.assertEqual(d, {"a": 1, "b": 2})

        # type() 1-arg and 3-arg calls
        self.assertIs(type(42), int)
        Dyn = type("Dyn", (), {"k": 9})
        self.assertEqual(Dyn().k, 9)
        with self.assertRaises(TypeError):
            type(1, 2)


if __name__ == "__main__":
    unittest.main()
