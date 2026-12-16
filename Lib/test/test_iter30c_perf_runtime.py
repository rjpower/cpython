"""Behavioral & edge-case tests for Track 30C general runtime optimizations:
  1. Presence-only known-hash dict lookup in set.difference / set.intersection /
     set.isdisjoint (combined, split, general, subclasses, custom __eq__,
     mutation during comparison, inline numeric equivalence).
  2. Python-defined data descriptors (__get__ / __set__ / __delete__) frame push
     & invalidation (monkeypatching, del __set__, del __get__, dynamic addition,
     property subclasses, __getattr__, __getattribute__, self-deletion during
     __get__, closures/cells, obj.__dict__ value getset).
  3. Exact 0-arg weakref.ref() calls (live, dead, callbacks, subclasses,
     wrong arity, vectorcall).
  4. Single-attribute operator.attrgetter (inline values, materialized __dict__,
     attrgetter("__dict__"), __slots__, descriptor/type invalidation,
     polymorphism, missing attrs, dotted/multi names, str subclasses).
  5. Dense C-API PyObject_VectorcallDict (compact Unicode dicts, split dicts,
     non-string keys, str subclasses, dict subclasses, >16 args, value-native
     and object-vectorcall/tp_call callees).
  6. Direct PyValue numeric PyArg_Parse* (b/h/i/l/L/n/f/d/p, overflow, bool,
     int subclass, __index__, __float__, NaN/-0.0/inf, nested tuples, kwargs).
  7. Amortized generator activation for any(), all(), and tuple(genexpr)
     (empty, exhausted, <=8 stack buffer, >8 list spill, yield from chains,
     short-circuit + resume/close, custom __bool__ re-entrancy/close/exception,
     self-reentrancy ValueError, GC weakref callback during spill, custom
     __iter__ generator, sys.settrace).
"""

import functools
import gc
import math
import operator
import sys
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestSetDictPresenceLookup(unittest.TestCase):
    def test_difference_intersection_isdisjoint_exact_dicts(self):
        s_str = {"a", "b", "c", "d", "e"}
        d_uni = {"b": object(), "d": 1234567890123, "z": 3.14}
        self.assertEqual(s_str.difference(d_uni), {"a", "c", "e"})
        self.assertEqual(s_str.intersection(d_uni), {"b", "d"})
        self.assertFalse(s_str.isdisjoint(d_uni))
        self.assertTrue({"x", "y"}.isdisjoint(d_uni))

        # Empty cases
        self.assertEqual(s_str.difference({}), s_str)
        self.assertEqual(set().difference(d_uni), set())
        self.assertEqual(s_str.intersection({}), set())
        self.assertEqual(set().intersection(d_uni), set())
        self.assertTrue(s_str.isdisjoint({}))
        self.assertTrue(set().isdisjoint(d_uni))

        # Split-table dict (instance __dict__)
        class Holder:
            def __init__(self):
                self.a = 1
                self.c = 2
        h = Holder()
        d_split = h.__dict__
        self.assertEqual(s_str.difference(d_split), {"b", "d", "e"})
        self.assertEqual(s_str.intersection(d_split), {"a", "c"})
        self.assertFalse(s_str.isdisjoint(d_split))

        # General mixed-key dict + numeric equivalence
        d_mixed = {1: "one", 2.0: "two", (3, 4): "pair", "a": "str"}
        s_mixed = {True, 2, (3, 4), "a", "missing", 99}
        self.assertEqual(s_mixed.difference(d_mixed), {"missing", 99})
        self.assertEqual(s_mixed.intersection(d_mixed), {1, 2, (3, 4), "a"})
        self.assertFalse(s_mixed.isdisjoint(d_mixed))
        self.assertTrue({False, 99}.isdisjoint(d_mixed))

        # Ratio branches: len(s) >> len(d) and len(d) >> len(s)
        big_set = {f"k{i}" for i in range(100)}
        small_dict = {"k10": 1, "k50": 2}
        self.assertEqual(len(big_set.difference(small_dict)), 98)
        self.assertEqual(big_set.intersection(small_dict), {"k10", "k50"})
        self.assertFalse(big_set.isdisjoint(small_dict))

        small_set = {"k10", "k999"}
        big_dict = {f"k{i}": i for i in range(100)}
        self.assertEqual(small_set.difference(big_dict), {"k999"})
        self.assertEqual(small_set.intersection(big_dict), {"k10"})
        self.assertFalse(small_set.isdisjoint(big_dict))
        self.assertTrue({"nope1", "nope2"}.isdisjoint(big_dict))

    def test_custom_eq_error_and_mutation(self):
        class BoomKey:
            def __init__(self, tag, fail=False, hook=None):
                self.tag = tag
                self.fail = fail
                self.hook = hook

            def __hash__(self):
                return hash("same_bucket")

            def __eq__(self, other):
                if self.hook is not None:
                    self.hook()
                if self.fail:
                    raise RuntimeError("boom eq")
                return isinstance(other, BoomKey) and self.tag == other.tag

        k1 = BoomKey(1)
        k2 = BoomKey(2, fail=True)
        d = {BoomKey(1): "v1", BoomKey(2, fail=True): "v2"}
        with self.assertRaisesRegex(RuntimeError, "boom eq"):
            {k1, k2}.difference(d)
        with self.assertRaisesRegex(RuntimeError, "boom eq"):
            {k1, k2}.intersection(d)
        with self.assertRaisesRegex(RuntimeError, "boom eq"):
            {k2}.isdisjoint(d)

        # Mutation of dict/set during __eq__ must not crash
        s = set()
        d_mut = {}
        mutated = []

        def mutate():
            if not mutated:
                mutated.append(True)
                d_mut["extra"] = 123
                s.add("added_mid_iter")

        mk = BoomKey(1)
        d_mut[BoomKey(1, hook=mutate)] = "val"
        d_mut["keep"] = "v"
        s.add(mk)
        s.add("other")
        res = s.difference(d_mut)
        self.assertIn("other", res)
        self.assertTrue(mutated)

    def test_dict_subclass_uses_custom_iter(self):
        class CustomDict(dict):
            def __iter__(self):
                yield "only_this"

        cd = CustomDict(a=1, b=2, only_this=3)
        self.assertEqual({"a", "only_this"}.difference(cd), {"a"})
        self.assertEqual({"a", "only_this"}.intersection(cd), {"only_this"})
        self.assertTrue({"a"}.isdisjoint(cd))
        self.assertFalse({"only_this"}.isdisjoint(cd))


class TestPythonDescriptorsAndDictGetSet(unittest.TestCase):
    def test_python_data_descriptor_hot_and_invalidation(self):
        class DataDescr:
            def __init__(self, key):
                self.key = key

            def __get__(self, instance, owner=None):
                if instance is None:
                    return self
                return instance.__dict__.get(self.key, -1)

            def __set__(self, instance, value):
                instance.__dict__[self.key] = value * 2

            def __delete__(self, instance):
                del instance.__dict__[self.key]

        class Model:
            x = DataDescr("_x")

        m = Model()
        # Class access returns descriptor itself
        self.assertIs(Model.x, Model.__dict__["x"])

        def read_loop(obj, n):
            total = 0
            for _ in range(n):
                total += obj.x
            return total

        m.x = 21
        self.assertEqual(read_loop(m, 200), 42 * 200)

        # 1. Monkeypatch DataDescr.__get__
        DataDescr.__get__ = lambda self, inst, owner=None: (
            self if inst is None else inst.__dict__[self.key] + 100
        )
        self.assertEqual(read_loop(m, 50), 142 * 50)

        # 2. Delete DataDescr.__set__: __delete__ still makes it a data descriptor!
        m.__dict__["x"] = 999
        del DataDescr.__set__
        self.assertEqual(read_loop(m, 50), 142 * 50)

        # 2b. Delete DataDescr.__delete__ too: now non-data descriptor, instance dict shadows!
        del DataDescr.__delete__
        self.assertEqual(read_loop(m, 50), 999 * 50)

        # 3. Restore __set__ and verify descriptor overrides instance dict again
        def new_set(self, inst, val):
            inst.__dict__[self.key] = val + 1
        DataDescr.__set__ = new_set
        m.x = 5
        self.assertEqual(read_loop(m, 50), 106 * 50)

        # 4. Delete DataDescr.__get__: without __get__, instance __dict__ wins if present,
        #    otherwise returns descriptor instance itself.
        del DataDescr.__get__
        self.assertEqual(m.x, 999)
        del m.__dict__["x"]
        self.assertIs(m.x, Model.__dict__["x"])

        # 5. Replace / delete descriptor on owner class
        Model.x = 777
        self.assertEqual(m.x, 777)
        m.__dict__["x"] = 888
        self.assertEqual(m.x, 888)

    def test_descriptor_added_to_class_dynamically_after_owner_creation(self):
        class LateDescr:
            pass

        class Owner:
            attr = LateDescr()

        o = Owner()
        o.__dict__["attr"] = "from_dict"
        # Warm up while LateDescr is NOT a descriptor
        for _ in range(50):
            self.assertEqual(o.attr, "from_dict")

        # Now turn LateDescr into a data descriptor dynamically!
        LateDescr.__get__ = lambda self, inst, owner=None: "from_late_descr"
        LateDescr.__set__ = lambda self, inst, val: None
        for _ in range(50):
            self.assertEqual(o.attr, "from_late_descr")

    def test_descriptor_edge_cases_getattr_closure_self_delete_signatures(self):
        # Owner with __getattr__: AttributeError from __get__ must invoke __getattr__
        class RaisingDescr:
            def __get__(self, inst, owner=None):
                raise AttributeError("missing from descr")

            def __set__(self, inst, val):
                pass

        class WithGetattr:
            x = RaisingDescr()

            def __getattr__(self, name):
                return f"fallback:{name}"

        w = WithGetattr()
        for _ in range(40):
            self.assertEqual(w.x, "fallback:x")

        # Descriptor __get__ with closure cell capturing parameter
        class ClosureDescr:
            def __get__(self, inst, owner):
                def inner():
                    return (inst.v, owner.__name__)
                return inner()

            def __set__(self, inst, val):
                inst.v = val

        class CClosure:
            val = ClosureDescr()
            def __init__(self, v):
                self.v = v

        cc = CClosure(12)
        for _ in range(40):
            self.assertEqual(cc.val, (12, "CClosure"))

        # Descriptor __get__ deletes itself from owner class mid-call (lifetime safety)
        class SelfDeleteDescr:
            def __init__(self):
                self.marker = "alive"

            def __get__(self, inst, owner):
                if "x" in owner.__dict__:
                    delattr(owner, "x")
                gc.collect()
                return self.marker

            def __set__(self, inst, val):
                pass

        class Ephemeral:
            x = SelfDeleteDescr()

        e = Ephemeral()
        self.assertEqual(e.x, "alive")
        with self.assertRaises(AttributeError):
            _ = e.x

        # Wrong-arity __get__ (2 args instead of 3) must raise TypeError
        class BadSigDescr:
            def __get__(self, inst):
                return 1

            def __set__(self, inst, val):
                pass

        class BadOwner:
            x = BadSigDescr()

        with self.assertRaises(TypeError):
            _ = BadOwner().x

        # Varargs __get__ and callable-object __get__
        class VarArgsDescr:
            def __get__(self, *args):
                return len(args)

            def __set__(self, inst, val):
                pass

        class CallableGet:
            def __call__(self, descr, inst, owner):
                return ("callable", inst.n)

        class CallableGetDescr:
            __get__ = CallableGet()

            def __set__(self, inst, val):
                pass

        class MiscOwner:
            va = VarArgsDescr()
            cg = CallableGetDescr()
            def __init__(self, n):
                self.n = n

        mo = MiscOwner(7)
        for _ in range(30):
            self.assertEqual(mo.va, 2)
            self.assertEqual(mo.cg, ("callable", 7))

        # property subclasses (with and without overridden __get__)
        class SubPropInherit(property):
            pass

        class SubPropOverride(property):
            def __get__(self, inst, owner=None):
                if inst is None:
                    return self
                return super().__get__(inst, owner) + 10

        class PropHolder:
            def __init__(self, v):
                self._v = v

            @SubPropInherit
            def a(self):
                return self._v

            @SubPropOverride
            def b(self):
                return self._v

        ph = PropHolder(5)
        for _ in range(40):
            self.assertEqual(ph.a, 5)
            self.assertEqual(ph.b, 15)

    def test_dunder_dict_value_getset(self):
        class Plain:
            def __init__(self, x):
                self.x = x

        p = Plain(10)
        # First call materializes managed dict; subsequent calls hit fast managed-dict path
        for i in range(40):
            d = p.__dict__
            self.assertIsInstance(d, dict)
            self.assertEqual(d["x"], 10)

        # Custom __dict__ override must still work
        class CustomDictAttr:
            @property
            def __dict__(self):
                return {"custom": True}

        self.assertEqual(CustomDictAttr().__dict__, {"custom": True})


class TestWeakrefFastCall(unittest.TestCase):
    def test_exact_weakref_live_dead_callback_and_errors(self):
        class Target:
            pass

        cb_fired = []
        t = Target()
        r = weakref.ref(t, lambda ref: cb_fired.append(ref is r))

        def deref_loop(ref, n):
            out = None
            for _ in range(n):
                out = ref()
            return out

        self.assertIs(deref_loop(r, 100), t)

        # Wrong arity must raise TypeError
        with self.assertRaises(TypeError):
            r(1)
        with self.assertRaises(TypeError):
            r(a=1)

        # C-API vectorcall path
        self.assertIs(_testcapi.pyobject_vectorcall(r, (), None), t)

        # Kill referent
        del t
        gc.collect()
        self.assertEqual(cb_fired, [True])
        self.assertIsNone(deref_loop(r, 50))
        self.assertIsNone(_testcapi.pyobject_vectorcall(r, (), None))

    def test_weakref_subclasses(self):
        class Target:
            pass

        class SubRefInherit(weakref.ref):
            pass

        class SubRefOverride(weakref.ref):
            def __call__(self, *args, **kwargs):
                return ("override", super().__call__(), args, kwargs)

        t = Target()
        r1 = SubRefInherit(t)
        r2 = SubRefOverride(t)
        for _ in range(30):
            self.assertIs(r1(), t)
            self.assertEqual(r2(1, k=2), ("override", t, (1,), {"k": 2}))
        del t
        gc.collect()
        self.assertIsNone(r1())
        self.assertEqual(r2(), ("override", None, (), {}))


class TestAttrgetterFastPath(unittest.TestCase):
    def test_single_attrgetter_inline_dict_slots_and_invalidation(self):
        class InlineObj:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        class SlottedObj:
            __slots__ = ("x",)
            def __init__(self, x):
                self.x = x

        ag_x = operator.attrgetter("x")
        ag_dict = operator.attrgetter("__dict__")

        objs = [InlineObj(i, i + 1) for i in range(10)]
        for _ in range(30):
            self.assertEqual([ag_x(o) for o in objs], list(range(10)))
            self.assertEqual(ag_dict(objs[0])["y"], 1)

        # Materialized dict instance still works
        o_mat = InlineObj(42, 43)
        o_mat.__dict__["extra"] = 99
        for _ in range(20):
            self.assertEqual(ag_x(o_mat), 42)
            self.assertEqual(ag_dict(o_mat)["extra"], 99)

        # Polymorphic switching between InlineObj and SlottedObj
        s_obj = SlottedObj(77)
        for _ in range(20):
            self.assertEqual(ag_x(s_obj), 77)
            self.assertEqual(ag_x(objs[3]), 3)

        # Type invalidation: adding a data descriptor on InlineObj must invalidate cache!
        InlineObj.x = property(lambda self: 1000 + self.__dict__["x"])
        for _ in range(20):
            self.assertEqual(ag_x(objs[2]), 1002)

        # Missing attribute raises AttributeError
        empty = InlineObj.__new__(InlineObj)
        del InlineObj.x
        with self.assertRaises(AttributeError):
            ag_x(empty)

        # Slotted object without __dict__ raises AttributeError for attrgetter("__dict__")
        with self.assertRaises(AttributeError):
            ag_dict(s_obj)

        # Dotted, multi-attr, str subclass, and bad arity
        class StrSub(str):
            pass

        class Nest:
            def __init__(self, inner):
                self.inner = inner

        ag_sub = operator.attrgetter(StrSub("x"))
        self.assertEqual(ag_sub(s_obj), 77)
        ag_dot = operator.attrgetter("inner.x")
        self.assertEqual(ag_dot(Nest(s_obj)), 77)
        ag_multi = operator.attrgetter("x", "y")
        self.assertEqual(ag_multi(objs[5]), (5, 6))
        with self.assertRaises(TypeError):
            ag_x()
        with self.assertRaises(TypeError):
            ag_x(s_obj, s_obj)
        with self.assertRaises(TypeError):
            ag_x(s_obj, bad=1)


class TestVectorcallDictAndNumericGetArgs(unittest.TestCase):
    def test_vectorcall_dict_fast_and_edge_cases(self):
        def py_fn(a, b=0, **kw):
            return (a, b, sorted(kw.items()))

        class CallableObj:
            def __call__(self, a, b=0, c=0):
                return (a, b, c)

        c_obj = CallableObj()

        # Compact Unicode dict -> Python function (value-native) & object callable
        for _ in range(30):
            self.assertEqual(
                _testcapi.pyobject_fastcalldict(py_fn, (1,), {"b": 2, "x": 3.5}),
                (1, 2, [("x", 3.5)]),
            )
            self.assertEqual(
                _testcapi.pyobject_fastcalldict(c_obj, (10,), {"b": 20, "c": 30}),
                (10, 20, 30),
            )
            # C builtin with kwargs (dict)
            self.assertEqual(
                _testcapi.pyobject_fastcalldict(dict, (), {"a": 1, "b": 2.5}),
                {"a": 1, "b": 2.5},
            )

        # Empty kwargs & None kwargs
        self.assertEqual(_testcapi.pyobject_fastcalldict(py_fn, (5,), {}), (5, 0, []))
        self.assertEqual(_testcapi.pyobject_fastcalldict(py_fn, (5,), None), (5, 0, []))

        # Split dict (instance __dict__)
        class Bag:
            def __init__(self):
                self.b = 9
                self.extra = 11
        self.assertEqual(
            _testcapi.pyobject_fastcalldict(py_fn, (1,), Bag().__dict__),
            (1, 9, [("extra", 11)]),
        )

        # > 16 arguments (heap spill path)
        big_kw = {f"k{i}": i for i in range(25)}
        res = _testcapi.pyobject_fastcalldict(py_fn, (0,), big_kw)
        self.assertEqual(len(res[2]), 25)
        self.assertEqual(res[2][0], ("k0", 0))

        # Non-string key must raise TypeError
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            _testcapi.pyobject_fastcalldict(py_fn, (1,), {123: "bad"})

        # str subclass key
        class KeyStr(str):
            pass
        self.assertEqual(
            _testcapi.pyobject_fastcalldict(py_fn, (1,), {KeyStr("b"): 42}),
            (1, 42, []),
        )

        # dict subclass
        class DictSub(dict):
            pass
        self.assertEqual(
            _testcapi.pyobject_fastcalldict(py_fn, (1,), DictSub(b=7, z=8)),
            (1, 7, [("z", 8)]),
        )

    def test_numeric_getargs_inline_and_edge_cases(self):
        # Basic inline int/float/bool/predicate units
        self.assertEqual(_testcapi.getargs_b(0), 0)
        self.assertEqual(_testcapi.getargs_b(255), 255)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_b(-1)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_b(256)

        self.assertEqual(_testcapi.getargs_h(-32768), -32768)
        self.assertEqual(_testcapi.getargs_h(32767), 32767)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_h(32768)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_h(-32769)

        self.assertEqual(_testcapi.getargs_i(0), 0)
        self.assertEqual(_testcapi.getargs_i(2**31 - 1), 2**31 - 1)
        self.assertEqual(_testcapi.getargs_i(-(2**31)), -(2**31))
        with self.assertRaises(OverflowError):
            _testcapi.getargs_i(2**31)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_i(-(2**31) - 1)

        # Large inline 45-bit ints & boxed >64-bit ints
        big_inline = (1 << 44) + 12345
        self.assertEqual(_testcapi.getargs_l(big_inline), big_inline)
        self.assertEqual(_testcapi.getargs_l(-big_inline), -big_inline)
        self.assertEqual(_testcapi.getargs_L(big_inline), big_inline)
        self.assertEqual(_testcapi.getargs_n(big_inline), big_inline)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_l(1 << 100)
        with self.assertRaises(OverflowError):
            _testcapi.getargs_n(1 << 100)

        # Float passed to integer units must raise TypeError
        for fn in (_testcapi.getargs_b, _testcapi.getargs_h, _testcapi.getargs_i,
                   _testcapi.getargs_l, _testcapi.getargs_L, _testcapi.getargs_n):
            with self.assertRaises(TypeError):
                fn(1.5)

        # Bool and int subclass and __index__
        class IntSub(int):
            pass

        class MyIndex:
            def __index__(self):
                return 77

        self.assertEqual(_testcapi.getargs_i(True), 1)
        self.assertEqual(_testcapi.getargs_i(False), 0)
        self.assertEqual(_testcapi.getargs_i(IntSub(99)), 99)
        self.assertEqual(_testcapi.getargs_n(MyIndex()), 77)

        # Float / double with inline float, inline int, NaN, -0.0, inf, __float__
        class MyFloat:
            def __float__(self):
                return 2.25

        self.assertEqual(_testcapi.getargs_d(3.5), 3.5)
        self.assertEqual(_testcapi.getargs_d(42), 42.0)
        self.assertEqual(_testcapi.getargs_d(MyFloat()), 2.25)
        self.assertTrue(math.isnan(_testcapi.getargs_d(float("nan"))))
        self.assertEqual(math.copysign(1.0, _testcapi.getargs_d(-0.0)), -1.0)
        self.assertTrue(math.isinf(_testcapi.getargs_d(float("inf"))))
        self.assertAlmostEqual(_testcapi.getargs_f(1.25), 1.25)
        self.assertTrue(math.isnan(_testcapi.getargs_f(float("nan"))))

        # Predicate 'p' with inline int/float/NaN/-0.0/custom __bool__
        self.assertEqual(_testcapi.getargs_p(0), 0)
        self.assertEqual(_testcapi.getargs_p(123456), 1)
        self.assertEqual(_testcapi.getargs_p(0.0), 0)
        self.assertEqual(_testcapi.getargs_p(-0.0), 0)
        self.assertEqual(_testcapi.getargs_p(float("nan")), 1)
        self.assertEqual(_testcapi.getargs_p(3.14), 1)

        # Nested tuple & keyword args with inline scalars
        self.assertEqual(_testcapi.getargs_tuple(1, (10, 20)), (1, 10, 20))
        self.assertEqual(
            _testcapi.getargs_keywords((1, 2), 3, arg3=(4, (5, 6)), arg5=7),
            (1, 2, 3, 4, 5, 6, -1, -1, -1, 7),
        )


class TestGeneratorConsumerActivation(unittest.TestCase):
    def test_tuple_any_all_sizes_and_yield_from(self):
        # Empty & exhausted generators
        def empty():
            if False:
                yield 1

        self.assertEqual(tuple(empty()), ())
        self.assertFalse(any(empty()))
        self.assertTrue(all(empty()))

        g_ex = (x for x in (1, 2))
        self.assertEqual(tuple(g_ex), (1, 2))
        self.assertEqual(tuple(g_ex), ())
        self.assertFalse(any(g_ex))
        self.assertTrue(all(g_ex))

        # Sizes 0..25 (covering <=8 stack buffer, exact 8 boundary, >8 list spill)
        for n in (0, 1, 2, 7, 8, 9, 16, 25):
            self.assertEqual(tuple(i for i in range(n)), tuple(range(n)))
            self.assertEqual(any(i == n - 1 for i in range(n)), n > 0)
            self.assertEqual(all(i >= 0 for i in range(n)), True)
            self.assertEqual(all(i < n - 1 for i in range(n)), n == 0)

        # yield from delegation + short-circuit + subsequent next()/close()
        closed_inner = []

        def inner():
            try:
                yield 0
                yield False
                yield ""
                yield "hit"
                yield "after_hit"
                yield "last"
            finally:
                closed_inner.append(True)

        def outer():
            yield 0
            yield from inner()
            yield "outer_end"

        g = outer()
        self.assertTrue(any(g))
        # Generator must still be cleanly suspended right after "hit"!
        self.assertEqual(next(g), "after_hit")
        g.close()
        self.assertEqual(closed_inner, [True])

        # Depth-3 yield from in tuple()
        def d3():
            yield from range(12)
        def d2():
            yield from d3()
        def d1():
            yield from d2()
        self.assertEqual(tuple(d1()), tuple(range(12)))

        # Custom iterable whose __iter__ is a generator function
        class GenIterable:
            def __init__(self, items):
                self.items = items
            def __iter__(self):
                for x in self.items:
                    yield x

        gi = GenIterable([0, "", None, 5, 6])
        self.assertTrue(any(gi))
        self.assertFalse(all(gi))
        self.assertEqual(tuple(gi), (0, "", None, 5, 6))

    def test_exceptions_reentrancy_and_custom_bool(self):
        # Exception inside generator
        def failing():
            yield 0
            yield 0
            raise KeyError("gen boom")

        with self.assertRaises(KeyError):
            any(failing())
        with self.assertRaises(KeyError):
            tuple(failing())

        def failing_all():
            yield 1
            yield 1
            raise ValueError("all boom")

        with self.assertRaises(ValueError):
            all(failing_all())

        # Re-entrant generator call from inside generator itself -> ValueError
        holder = []
        def self_reenter():
            yield 0
            any(holder[0])
        g = self_reenter()
        holder.append(g)
        with self.assertRaisesRegex(ValueError, "already executing"):
            any(g)

        holder2 = []
        def self_reenter_tuple():
            yield 1
            tuple(holder2[0])
        g2 = self_reenter_tuple()
        holder2.append(g2)
        with self.assertRaisesRegex(ValueError, "already executing"):
            tuple(g2)

        # Custom __bool__ that advances or closes the generator mid-any()!
        gen_ref = []
        class CloseGenBool:
            def __bool__(self):
                gen_ref[0].close()
                return False

        def gen_close_mid():
            yield CloseGenBool()
            yield True  # must never be reached because __bool__ closed gen!

        gc_mid = gen_close_mid()
        gen_ref.append(gc_mid)
        self.assertFalse(any(gc_mid))

        # Custom __bool__ that calls next(gen) mid-any()
        gen_ref2 = []
        class AdvanceGenBool:
            def __bool__(self):
                val = next(gen_ref2[0])
                self.stolen = val
                return False

        def gen_adv_mid():
            yield AdvanceGenBool()
            yield True   # stolen by __bool__!
            yield False

        ga = gen_adv_mid()
        gen_ref2.append(ga)
        self.assertFalse(any(ga))

        # Custom __bool__ raising an exception
        class BoomBool:
            def __bool__(self):
                raise RuntimeError("bool boom")

        with self.assertRaisesRegex(RuntimeError, "bool boom"):
            any(x for x in (False, BoomBool(), True))

    def test_settrace_compatibility(self):
        events = []
        def tracer(frame, event, arg):
            events.append(event)
            return tracer

        sys.settrace(tracer)
        try:
            self.assertEqual(tuple(i * 2 for i in range(5)), (0, 2, 4, 6, 8))
            self.assertTrue(any(i == 3 for i in range(5)))
            self.assertTrue(all(i >= 0 for i in range(5)))
        finally:
            sys.settrace(None)
        self.assertTrue(len(events) > 0)


if __name__ == "__main__":
    unittest.main()
