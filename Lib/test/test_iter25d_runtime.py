import gc
import sys
import unittest
import weakref
from test.support import import_helper


class TestDictInline2TupleAndF4Watcher(unittest.TestCase):
    def test_2tuple_all_shapes_and_collisions(self):
        # (str, str) — BPE / NLP bigram pattern
        d_ss = {}
        words = [f"tok{i}" for i in range(40)]
        for i in range(40):
            for j in range(5):
                d_ss[(words[i], words[(i + j) % 40])] = i * 10 + j
        for i in range(40):
            for j in range(5):
                s0 = "".join(list(words[i]))
                s1 = "".join(list(words[(i + j) % 40]))
                self.assertEqual(d_ss[(s0, s1)], i * 10 + j)
                self.assertNotIn((s0, s1 + "_miss"), d_ss)

        # (int, int)
        d_ii = {(a, b): a * 100 + b for a in range(30) for b in range(10)}
        for a in range(30):
            for b in range(10):
                self.assertEqual(d_ii[(a, b)], a * 100 + b)
        self.assertNotIn((99, 99), d_ii)

        # (str, int) and (int, str)
        d_si = {(f"k{i}", i): i * 2 for i in range(60)}
        d_is = {(i, f"k{i}"): i * 3 for i in range(60)}
        for i in range(60):
            s = "".join(list(f"k{i}"))
            self.assertEqual(d_si[(s, i)], i * 2)
            self.assertEqual(d_is[(i, s)], i * 3)
            self.assertNotIn((s, i + 1), d_si)
            self.assertNotIn((i + 1, s), d_is)

        # Mixed 2-tuple, 3-tuple, int, and str keys in same dict
        dm = {
            ("a", "b"): 1,
            (1, 2): 2,
            ("a", 1): 3,
            (1, "a"): 4,
            (1, "a", "b"): 5,
            (1, 2, 3): 6,
            42: 7,
            "plain": 8,
        }
        self.assertEqual(dm[("".join("a"), "".join("b"))], 1)
        self.assertEqual(dm[(1, 2)], 2)
        self.assertEqual(dm[("".join("a"), 1)], 3)
        self.assertEqual(dm[(1, "".join("a"))], 4)
        self.assertEqual(dm[(1, "".join("a"), "".join("b"))], 5)
        self.assertEqual(dm[(1, 2, 3)], 6)
        self.assertEqual(dm[42], 7)
        self.assertEqual(dm["plain"], 8)

    def test_2tuple_and_3tuple_edge_semantics(self):
        # 1 == True == 1.0, 0 == False == -0.0
        d = {(1, 2): "int_pair", (0, "x"): "zero_str", (1, 2, 3): "int_triple"}
        self.assertEqual(d[(True, 2.0)], "int_pair")
        self.assertEqual(d[(1.0, 2)], "int_pair")
        self.assertEqual(d[(False, "x")], "zero_str")
        self.assertEqual(d[(-0.0, "x")], "zero_str")
        self.assertEqual(d[(True, 2.0, 3)], "int_triple")

        # NaN identity vs distinct NaN
        n1 = float("nan")
        n2 = float("nan")
        dn = {(n1, 1): "n2", (1, n1, "a"): "n3"}
        self.assertEqual(dn[(n1, 1)], "n2")
        self.assertNotIn((n2, 1), dn)
        self.assertEqual(dn[(1, n1, "a")], "n3")
        self.assertNotIn((1, n2, "a"), dn)

        # Custom __eq__ with re-entrant dict mutation on 2-tuple lookup
        class Evil:
            def __init__(self, target):
                self.target = target

            def __hash__(self):
                return hash("evil2")

            def __eq__(self, other):
                self.target[("mut", 1)] = "ok"
                return isinstance(other, Evil)

        dr = {}
        e1 = Evil(dr)
        e2 = Evil(dr)
        dr[("k", e1)] = "found"
        self.assertEqual(dr[("k", e2)], "found")
        self.assertEqual(dr[("mut", 1)], "ok")

    def test_fromkeys_watched_dict_fires_added_events_f4(self):
        _testcapi = import_helper.import_module("_testcapi")
        gc.collect()
        wid = _testcapi.add_dict_watcher(0)
        try:
            events = _testcapi.get_dict_watcher_events()
            events.clear()

            class WatchedFactory(dict):
                def __new__(cls):
                    d = {}
                    _testcapi.watch_dict(wid, d)
                    return d

            # 1) Direct dict source -> dict_dict_fromkeys()
            src = {"a": 1, "b": 2, "c": 3}
            res1 = WatchedFactory.fromkeys(src, 99)
            self.assertIs(type(res1), dict)
            self.assertEqual(res1, {"a": 99, "b": 99, "c": 99})
            self.assertEqual(events, ["new:a:99", "new:b:99", "new:c:99"])
            events.clear()
            _testcapi.unwatch_dict(wid, res1)

            # 2) dict_keyiterator source -> _PyDict_FromKeys() PyDictIterKey_Type path
            it = iter(src)
            res2 = WatchedFactory.fromkeys(it, 77)
            self.assertIs(type(res2), dict)
            self.assertEqual(res2, {"a": 77, "b": 77, "c": 77})
            self.assertEqual(list(it), [])
            self.assertEqual(events, ["new:a:77", "new:b:77", "new:c:77"])
            events.clear()
            _testcapi.unwatch_dict(wid, res2)

            # 3) Custom iterable yielding dict_keyiterator (DiGraph-like)
            class GraphLike:
                def __init__(self, d):
                    self._node = d

                def __iter__(self):
                    return iter(self._node)

            res3 = WatchedFactory.fromkeys(GraphLike(src), 55)
            self.assertIs(type(res3), dict)
            self.assertEqual(res3, {"a": 55, "b": 55, "c": 55})
            self.assertEqual(events, ["new:a:55", "new:b:55", "new:c:55"])
            events.clear()
            _testcapi.unwatch_dict(wid, res3)

            # 4) Empty dict source -> no ADDED events
            res4 = WatchedFactory.fromkeys({}, 11)
            self.assertEqual(res4, {})
            self.assertEqual(events, [])
            _testcapi.unwatch_dict(wid, res4)
        finally:
            _testcapi.clear_dict_watcher(wid)


class TestGenericLookupAttrL1FastPaths(unittest.TestCase):
    def test_function_object_dictoffset_getattr_and_hasattr(self):
        # Django FilterExpression.resolve pattern: repeated misses on PyFunctionObject
        def f_plain(x):
            return x

        def f_safe(x):
            return x

        f_safe.is_safe = True
        f_safe.other_flag = 123

        def f_general_dict(x):
            return x

        f_general_dict.__dict__[123] = 456
        f_general_dict.is_safe = "yes"

        for _ in range(50):
            # Unmaterialized func.__dict__ (NULL)
            self.assertFalse(getattr(f_plain, "expects_localtime", False))
            self.assertFalse(getattr(f_plain, "is_safe", False))
            self.assertFalse(getattr(f_plain, "needs_autoescape", False))
            self.assertFalse(hasattr(f_plain, "is_safe"))

            # Materialized unicode func.__dict__: hit and miss
            self.assertTrue(getattr(f_safe, "is_safe", False))
            self.assertEqual(getattr(f_safe, "other_flag", 0), 123)
            self.assertFalse(getattr(f_safe, "expects_localtime", False))
            self.assertFalse(getattr(f_safe, "needs_autoescape", False))
            self.assertTrue(hasattr(f_safe, "is_safe"))
            self.assertFalse(hasattr(f_safe, "needs_autoescape"))

            # General-keys func.__dict__ (non-str key present)
            self.assertEqual(getattr(f_general_dict, "is_safe", False), "yes")
            self.assertFalse(getattr(f_general_dict, "missing", False))

            # Data descriptors on PyFunctionObject still work via 3-arg getattr
            self.assertEqual(getattr(f_plain, "__name__", None), "f_plain")
            self.assertIsNone(getattr(f_plain, "__defaults__", "bad"))
            self.assertTrue(hasattr(f_plain, "__globals__"))

        # Setting, deleting, and re-setting attribute on f_plain
        f_plain.is_safe = True
        self.assertTrue(getattr(f_plain, "is_safe", False))
        self.assertTrue(hasattr(f_plain, "is_safe"))
        del f_plain.is_safe
        self.assertFalse(getattr(f_plain, "is_safe", False))
        self.assertFalse(hasattr(f_plain, "is_safe"))

    def test_inline_gen_materialized_and_type_modified(self):
        # Subclass of list has tp_basicsize > sizeof(PyObject) + INLINE_VALUES
        class TaggedList(list):
            cls_tag = "base"

            def __init__(self, items, tag=None):
                super().__init__(items)
                if tag is not None:
                    self.tag = tag

        tl1 = TaggedList([1, 2], tag="mine")
        tl2 = TaggedList([3, 4])
        for _ in range(30):
            self.assertEqual(getattr(tl1, "tag", "none"), "mine")
            self.assertEqual(getattr(tl2, "tag", "none"), "none")
            self.assertEqual(getattr(tl2, "cls_tag", "none"), "base")
            self.assertEqual(getattr(tl2, "absent", "miss"), "miss")

        # Materialize dict on tl2
        tl2.__dict__["dyn"] = 42
        for _ in range(20):
            self.assertEqual(getattr(tl2, "dyn", None), 42)
            self.assertEqual(getattr(tl2, "absent", "miss"), "miss")
            self.assertEqual(getattr(tl2, "cls_tag", "none"), "base")

        # PyType_Modified: add class attr, data descriptor, and __getattr__ dynamically
        class Dynamic:
            def __init__(self):
                self.a = 1

        d = Dynamic()
        for _ in range(20):
            self.assertEqual(getattr(d, "x", "miss"), "miss")
        Dynamic.x = 10
        self.assertEqual(getattr(d, "x", "miss"), 10)
        Dynamic.x = property(lambda self: 20)
        self.assertEqual(getattr(d, "x", "miss"), 20)
        del Dynamic.x
        self.assertEqual(getattr(d, "x", "miss"), "miss")
        Dynamic.__getattr__ = lambda self, name: f"dyn:{name}"
        self.assertEqual(getattr(d, "x", "miss"), "dyn:x")

    def test_descriptors_methods_and_custom_hooks(self):
        class NonDataDescr:
            def __get__(self, obj, objtype=None):
                return ("nondata", obj is not None)

        class RaisingDataDescr:
            def __get__(self, obj, objtype=None):
                raise AttributeError("from_descr")

            def __set__(self, obj, val):
                pass

        class Box:
            nd = NonDataDescr()
            rd = RaisingDataDescr()

            def meth(self):
                return 7

        b = Box()
        for _ in range(20):
            self.assertEqual(getattr(b, "nd", None), ("nondata", True))
            self.assertEqual(getattr(b, "rd", "fallback"), "fallback")
            self.assertFalse(hasattr(b, "rd"))
            self.assertEqual(getattr(b, "meth", None)(), 7)
        b.nd = "override"
        self.assertEqual(getattr(b, "nd", None), "override")


class TestUnicodeSubclassFastAlloc(unittest.TestCase):
    def test_markup_like_slotted_str_subclass(self):
        class Markup(str):
            __slots__ = ()

            def __new__(cls, obj="", encoding=None, errors="strict"):
                if encoding is None:
                    return super().__new__(cls, obj)
                return super().__new__(cls, obj, encoding, errors)

        samples = [
            "",
            "a",
            "hello world",
            "<div>&amp;escaped text with 1234567890 chars</div>" * 4,
            "caf\xe9",          # Latin-1 non-ASCII
            "\u2603 snowman",   # UCS-2
            "\U0001f600 emoji", # UCS-4
        ]
        for s in samples:
            m = Markup(s)
            self.assertIs(type(m), Markup)
            self.assertIsInstance(m, str)
            self.assertEqual(m, s)
            self.assertEqual(len(m), len(s))
            self.assertEqual(hash(m), hash(s))
            self.assertEqual(m.encode("utf-8"), s.encode("utf-8"))
            self.assertTrue(gc.is_tracked(m))

            # Wrapping another Markup instance (non-compact ASCII/non-ASCII)
            m2 = Markup(m)
            self.assertIs(type(m2), Markup)
            self.assertEqual(m2, s)
            self.assertEqual(hash(m2), hash(s))
            self.assertTrue(gc.is_tracked(m2))

        # 0-arg, bytes+encoding, and non-str inputs
        self.assertEqual(Markup(), "")
        self.assertIs(type(Markup()), Markup)
        self.assertEqual(Markup(b"ascii", "utf-8"), "ascii")
        self.assertEqual(Markup(12345), "12345")

        # str subclass overriding __str__ MUST still call __str__
        class CustomStr(str):
            def __str__(self):
                return "custom_str_result"

        self.assertEqual(Markup(CustomStr("orig")), "custom_str_result")

    def test_markup_refcounts_and_gc_cycles(self):
        class Markup(str):
            __slots__ = ()

        s = "".join(["<", "p", ">", "hello", "</", "p", ">"])
        rc_s = sys.getrefcount(s)
        rc_cls = sys.getrefcount(Markup)
        for _ in range(500):
            m = Markup(s)
            self.assertEqual(m, s)
            del m
        self.assertEqual(sys.getrefcount(s), rc_s)
        self.assertEqual(sys.getrefcount(Markup), rc_cls)

        # Cycle through class attribute -> instance -> type must be collected
        def make_cycle():
            class LocalMarkup(str):
                __slots__ = ()

            inst = LocalMarkup("cyclic_ascii_payload")
            LocalMarkup.self_ref = inst
            return weakref.ref(LocalMarkup)

        wr = make_cycle()
        gc.collect()
        self.assertIsNone(wr())

    def test_other_str_subclasses_fallback_cleanly(self):
        class DictStr(str):
            pass

        class SlottedStr(str):
            __slots__ = ("tag",)

        class WeakStr(str):
            __slots__ = ("__weakref__",)

        d = DictStr("hello")
        d.extra = 1
        self.assertEqual(d, "hello")
        self.assertEqual(d.extra, 1)

        sl = SlottedStr("world")
        sl.tag = "t"
        self.assertEqual(sl, "world")
        self.assertEqual(sl.tag, "t")

        ws = WeakStr("weak")
        r = weakref.ref(ws)
        self.assertIs(r(), ws)
        del ws
        self.assertIsNone(r())


class TestCevalCallExAndVectorValue(unittest.TestCase):
    def test_call_ex_wrapper_and_assocop_patterns(self):
        # SymPy @cacheit wrapper(*args, **kwargs) forwarding pattern
        def inner_var(a, b=10, *rest, **kw):
            kw["mutated"] = True
            return (a, b, rest, type(rest), sorted(kw.items()))

        def wrapper(*args, **kwargs):
            return inner_var(*args, **kwargs)

        for _ in range(50):
            # Empty kwargs, 1..5 args
            caller_kw = {}
            r0 = wrapper(1, **caller_kw)
            self.assertEqual(r0, (1, 10, (), tuple, [("mutated", True)]))
            self.assertEqual(caller_kw, {})

            r1 = wrapper(1, 2, 3, 4, **caller_kw)
            self.assertEqual(r1, (1, 2, (3, 4), tuple, [("mutated", True)]))

            # 1-key combined-unicode kwargs (named param & varkw)
            kw1 = {"b": 99}
            r2 = wrapper(1, **kw1)
            self.assertEqual(r2, (1, 99, (), tuple, [("mutated", True)]))
            self.assertEqual(kw1, {"b": 99})

            kw2 = {"evaluate": False}
            r3 = wrapper(1, **kw2)
            self.assertEqual(
                r3, (1, 10, (), tuple, [("evaluate", False), ("mutated", True)])
            )
            self.assertEqual(kw2, {"evaluate": False})

            # Multi-key kwargs with deleted tombstone entry
            kw_tomb = {"temp": 0, "b": 42, "deep": True}
            del kw_tomb["temp"]
            r4 = wrapper(7, **kw_tomb)
            self.assertEqual(
                r4, (7, 42, (), tuple, [("deep", True), ("mutated", True)])
            )

            # Non-interned keyword key matching named parameter
            non_interned = "".join(["b"])
            r5 = wrapper(5, **{non_interned: 88})
            self.assertEqual(r5, (5, 88, (), tuple, [("mutated", True)]))

        # Pure (*args, **kwargs) forwarding with exact tuple & dict isolation
        def collect(*args, **kwargs):
            kwargs["x"] = 1
            return (args, type(args), kwargs)

        t_exact = (10, 20, 30)
        d_src = {"k": 2}
        res_args, res_type, res_kw = collect(*t_exact, **d_src)
        self.assertEqual(res_args, (10, 20, 30))
        self.assertIs(res_type, tuple)
        self.assertEqual(res_kw, {"k": 2, "x": 1})
        self.assertEqual(d_src, {"k": 2})

        # Tuple subclass MUST NOT leak into *args (must become exact tuple)
        class SubTuple(tuple):
            pass

        st = SubTuple((1, 2, 3))
        res_args2, res_type2, _ = collect(*st)
        self.assertEqual(res_args2, (1, 2, 3))
        self.assertIs(res_type2, tuple)

    def test_call_ex_bound_classmethod_kwonly_generator_and_errors(self):
        # AssocOp.__new__(cls, *args) pattern
        class AssocOp:
            @classmethod
            def make(cls, *args):
                return (cls.__name__, args, type(args))

            def meth(self, x, y=5, *args, k=99):
                return (x, y, args, k)

        for n in (0, 1, 2, 3, 4, 7):
            tup = tuple(range(n))
            name, got, got_t = AssocOp.make(*tup)
            self.assertEqual(name, "AssocOp")
            self.assertEqual(got, tup)
            self.assertIs(got_t, tuple)

        op = AssocOp()
        # kwonly default path (call_bind_tuple_slow)
        self.assertEqual(op.meth(*(1,)), (1, 5, (), 99))
        self.assertEqual(op.meth(*(1, 2, 3, 4), **{"k": 7}), (1, 2, (3, 4), 7))

        # Simple tuple call (no *args / **kwargs)
        def simple(a, b, c=30, d=40):
            return (a, b, c, d)

        for _ in range(30):
            self.assertEqual(simple(*(1, 2)), (1, 2, 30, 40))
            self.assertEqual(simple(*(1, 2, 3, 4)), (1, 2, 3, 4))
            self.assertEqual(simple(*(1, 2), **{}), (1, 2, 30, 40))
            self.assertEqual(simple(*(1, 2), **{"d": 99}), (1, 2, 30, 99))

        # Generator function via CALL_EX
        def gen(a, *args, **kwargs):
            yield (a, args, kwargs)

        self.assertEqual(
            list(gen(*(1, 2, 3), **{"z": 9})), [(1, (2, 3), {"z": 9})]
        )

        # Error cases: duplicate arg, unexpected kwarg, non-str key
        with self.assertRaises(TypeError):
            simple(*(1, 2), **{"a": 99})
        with self.assertRaises(TypeError):
            simple(*(1, 2), **{"unknown": 1})
        with self.assertRaises(TypeError):
            simple(*(1, 2), **{123: 1})

    def test_vectorcall_0_to_4_args(self):
        def f0():
            return 100

        def f1(a):
            return a + 1

        def f2(a, b):
            return a + b

        def f3(a, b, c):
            return a + b + c

        def f4(a, b, c, d):
            return a + b + c + d

        self.assertEqual([f0() for _ in range(20)], [100] * 20)
        self.assertEqual(list(map(f1, range(30))), list(range(1, 31)))
        self.assertEqual(list(map(f2, range(20), range(20))), [2 * i for i in range(20)])
        self.assertEqual(
            list(map(f3, range(20), range(20), range(20))),
            [3 * i for i in range(20)],
        )
        self.assertEqual(
            list(map(f4, range(20), range(20), range(20), range(20))),
            [4 * i for i in range(20)],
        )


if __name__ == "__main__":
    unittest.main()
