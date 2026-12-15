"""Tests for Iter 25B:
- Pit-of-success bounds-checked tpl_slot allocator (F5a)
- CFG-capable _PyJitCfgSink + unified N-way polymorphic PIC ladder
- Cold u16 dict probe placement (u8 hot / u16 cold / u32 cold)
- Dynamic-str L1 attr probe + 2-arg getattr pure-catch AttributeError elision
"""

import gc
import sys
import unittest


class TestIter25bDynamicGetattrAndElision(unittest.TestCase):
    def test_jinja2_env_getattr_pure_catch_elision(self):
        def env_getattr(obj, attribute):
            try:
                return getattr(obj, attribute)
            except AttributeError:
                pass
            return obj[attribute]

        class Item:
            cls_tag = "item_cls"

            def __init__(self, name, price):
                self.name = name
                self.price = price

        class SparseItem:
            def __init__(self):
                self.other = 1

            def __getitem__(self, k):
                return f"sparse:{k}"

        class SlottedItem:
            __slots__ = ("name", "price")

            def __init__(self, name, price=None):
                self.name = name
                if price is not None:
                    self.price = price

            def __getitem__(self, k):
                return f"slot_fallback:{k}"

        row = {"name": "widget", "price": 42, "url": "/w"}
        it = Item("gadget", 99)
        sp = SparseItem()
        sl_set = SlottedItem("slotted", 7)
        sl_unset = SlottedItem("only_name")

        for _ in range(1500):
            # Exact dict: NO_DICT_NONE cached absent -> elided AttributeError
            self.assertEqual(env_getattr(row, "name"), "widget")
            self.assertEqual(env_getattr(row, "price"), 42)
            self.assertEqual(env_getattr(row, "url"), "/w")
            # Exact dict method (present via non-NONE meta -> C fallback binds method)
            self.assertEqual(env_getattr(row, "get")("name"), "widget")
            # Inline-slot present + class attr
            self.assertEqual(env_getattr(it, "name"), "gadget")
            self.assertEqual(env_getattr(it, "price"), 99)
            self.assertEqual(env_getattr(it, "cls_tag"), "item_cls")
            # NOT_IN_KEYS_NONE cached absent -> elided AttributeError
            self.assertEqual(env_getattr(sp, "missing_k"), "sparse:missing_k")
            # __slots__ set and unset
            self.assertEqual(env_getattr(sl_set, "price"), 7)
            self.assertEqual(env_getattr(sl_unset, "price"), "slot_fallback:price")

        # Materialized __dict__ on SparseItem (values->valid becomes 0)
        sp.__dict__["missing_k"] = "from_dict"
        self.assertEqual(env_getattr(sp, "missing_k"), "from_dict")

        # Class receiver (non-generic getattro -> C fallback)
        self.assertEqual(env_getattr(Item, "cls_tag"), "item_cls")
        self.assertIs(env_getattr(Item, "__mro__")[0], Item)

    def test_dynamic_getattr_soundness_edge_cases(self):
        def get_try(obj, attr):
            try:
                return getattr(obj, attr)
            except AttributeError:
                pass
            return "ELIDED"

        def get_3arg(obj, attr, default):
            return getattr(obj, attr, default)

        class WithGetattr:
            def __init__(self):
                self.present = 10
                self.calls = []

            def __getattr__(self, name):
                self.calls.append(name)
                if name == "raise_me":
                    raise AttributeError(name)
                return f"dyn:{name}"

        class WithGetattribute:
            def __init__(self):
                self.x = 1

            def __getattribute__(self, name):
                if name == "secret":
                    return "intercepted"
                return super().__getattribute__(name)

        class WithProp:
            def __init__(self):
                self.hits = 0

            @property
            def boom(self):
                self.hits += 1
                raise AttributeError("from_prop")

        class StrSub(str):
            pass

        class Plain:
            def __init__(self):
                self.alpha = 111

        d = {"alpha": 222}
        wg = WithGetattr()
        wga = WithGetattribute()
        wp = WithProp()
        pl = Plain()
        sentinel = object()

        # Warm up both 2-arg pure-catch and 3-arg getattr on exact dict & Plain
        for _ in range(1500):
            self.assertEqual(get_try(d, "alpha"), "ELIDED")
            self.assertEqual(get_try(pl, "alpha"), 111)
            self.assertEqual(get_try(pl, "missing"), "ELIDED")
            self.assertIs(get_3arg(d, "alpha", sentinel), sentinel)
            self.assertEqual(get_3arg(pl, "alpha", sentinel), 111)
            self.assertIs(get_3arg(pl, "missing", sentinel), sentinel)

        # __getattr__ MUST run (never elided as absent)
        wg.calls.clear()
        self.assertEqual(get_try(wg, "missing"), "dyn:missing")
        self.assertEqual(get_3arg(wg, "missing", sentinel), "dyn:missing")
        self.assertEqual(get_try(wg, "raise_me"), "ELIDED")
        self.assertIs(get_3arg(wg, "raise_me", sentinel), sentinel)
        self.assertEqual(wg.calls, ["missing", "missing", "raise_me", "raise_me"])

        # Custom __getattribute__ MUST run
        self.assertEqual(get_try(wga, "secret"), "intercepted")
        self.assertEqual(get_3arg(wga, "secret", sentinel), "intercepted")

        # @property raising AttributeError MUST execute getter
        self.assertEqual(get_try(wp, "boom"), "ELIDED")
        self.assertIs(get_3arg(wp, "boom", sentinel), sentinel)
        self.assertEqual(wp.hits, 2)

        # Non-interned equal str (pointer-eq misses cleanly to C fallback)
        non_interned = "".join(["al", "ph", "a"])
        self.assertIsNot(non_interned, "alpha")
        self.assertEqual(get_try(pl, non_interned), 111)
        self.assertEqual(get_3arg(pl, non_interned, sentinel), 111)
        self.assertEqual(get_try(d, non_interned), "ELIDED")

        # Unhashed freshly-allocated str (hash == -1 misses cleanly to C fallback)
        prefix = "al"
        suffix = "pha"
        unhashed = (prefix + suffix + "X")[:-1]
        self.assertEqual(get_try(pl, unhashed), 111)
        unhashed2 = (prefix + suffix + "Y")[:-1]
        self.assertEqual(get_3arg(pl, unhashed2, sentinel), 111)
        unhashed3 = ("miss" + "ing_u" + "Z")[:-1]
        self.assertEqual(get_try(d, unhashed3), "ELIDED")

        # str subclass misses exact-PyUnicode_Type cleanly to C fallback
        sub_alpha = StrSub("alpha")
        self.assertEqual(get_try(pl, sub_alpha), 111)
        self.assertEqual(get_3arg(pl, sub_alpha, sentinel), 111)
        self.assertEqual(get_try(d, sub_alpha), "ELIDED")

        # Non-str attribute name MUST raise TypeError (never caught by AttributeError)
        for bad_name in (123, None, b"alpha", object()):
            with self.assertRaises(TypeError):
                get_try(d, bad_name)
            with self.assertRaises(TypeError):
                get_3arg(d, bad_name, sentinel)

        # Non-object receivers (inline int/float/None)
        self.assertEqual(get_try(42, "missing"), "ELIDED")
        self.assertEqual(get_try(42, "real"), 42)
        self.assertIs(get_3arg(42, "missing", sentinel), sentinel)
        self.assertEqual(get_3arg(3.5, "real", sentinel), 3.5)

        # Dynamic class mutation: adding __getattr__ and adding/removing class attr
        Plain.missing = "added_later"
        self.assertEqual(get_try(pl, "missing"), "added_later")
        self.assertEqual(get_3arg(pl, "missing", sentinel), "added_later")
        del Plain.missing
        self.assertEqual(get_try(pl, "missing"), "ELIDED")
        Plain.__getattr__ = lambda self, n: f"hooked:{n}"
        self.assertEqual(get_try(pl, "missing"), "hooked:missing")
        self.assertEqual(get_3arg(pl, "missing", sentinel), "hooked:missing")

    def test_attr_dot_try_elide_with_custom_getattr(self):
        # Verify TryInlineGetattrL1 also guards strict generic getattro when
        # eliding AttributeError so classes with __getattr__ still invoke it.
        class HasHook:
            def __getattr__(self, name):
                return f"hook:{name}"

        class NoHook:
            pass

        def read_missing(o):
            try:
                return o.nope
            except AttributeError:
                pass
            return "ABSENT"

        nh = NoHook()
        hh = HasHook()
        # Make site megamorphic with several classes so TryInlineGetattrL1 runs
        extras = [type(f"E{i}", (), {})() for i in range(6)]
        for _ in range(1500):
            for e in extras:
                self.assertEqual(read_missing(e), "ABSENT")
            self.assertEqual(read_missing(nh), "ABSENT")
            self.assertEqual(read_missing(hh), "hook:nope")

    def test_pure_catch_elision_respects_settrace_and_monitoring(self):
        def env_getattr(obj, attr):
            try:
                return getattr(obj, attr)
            except AttributeError:
                pass
            return obj[attr]

        row = {"k": 123}
        for _ in range(1500):
            self.assertEqual(env_getattr(row, "k"), 123)

        # sys.settrace must observe the AttributeError exception event
        events = []

        def tracer(frame, event, arg):
            if event == "exception" and frame.f_code is env_getattr.__code__:
                events.append(arg[0])
            return tracer

        sys.settrace(tracer)
        try:
            self.assertEqual(env_getattr(row, "k"), 123)
        finally:
            sys.settrace(None)
        self.assertIn(AttributeError, events)

        # sys.monitoring RAISE event must observe AttributeError
        tool_id = sys.monitoring.DEBUGGER_ID
        mon_events = []
        used_tool = False
        try:
            sys.monitoring.use_tool_id(tool_id, "test_iter25b")
            used_tool = True
            sys.monitoring.register_callback(
                tool_id,
                sys.monitoring.events.RAISE,
                lambda code, off, exc: mon_events.append(type(exc)),
            )
            sys.monitoring.set_events(tool_id, sys.monitoring.events.RAISE)
            self.assertEqual(env_getattr(row, "k"), 123)
        finally:
            if used_tool:
                sys.monitoring.set_events(tool_id, 0)
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.RAISE, None
                )
                sys.monitoring.free_tool_id(tool_id)
        self.assertIn(AttributeError, mon_events)

    def test_pure_catch_elision_global_shadowing(self):
        ns = {}
        exec(
            "def f(obj, attr):\n"
            "    try:\n"
            "        return getattr(obj, attr)\n"
            "    except AttributeError:\n"
            "        pass\n"
            "    return 'caught'\n",
            ns,
        )
        f = ns["f"]
        d = {"x": 1}
        for _ in range(1500):
            self.assertEqual(f(d, "x"), "caught")

        # Shadow AttributeError -> real AttributeError must NOT be caught!
        ns["AttributeError"] = ValueError
        with self.assertRaises(AttributeError):
            f(d, "x")
        del ns["AttributeError"]
        self.assertEqual(f(d, "x"), "caught")

        # Shadow getattr -> custom function must be called!
        ns["getattr"] = lambda o, a: f"shadow:{a}"
        self.assertEqual(f(d, "x"), "shadow:x")

    def test_dynamic_hasattr(self):
        def check(obj, attr):
            return hasattr(obj, attr)

        class Obj:
            cls_v = 1

            def __init__(self):
                self.a = 2

            def meth(self):
                return 3

        class Hook:
            def __getattr__(self, name):
                return name == "yes"

        class PropErr:
            @property
            def bad(self):
                raise RuntimeError("boom")

        o = Obj()
        d = {"a": 1}
        h = Hook()
        p = PropErr()

        for _ in range(1500):
            self.assertTrue(check(o, "a"))
            self.assertTrue(check(o, "cls_v"))
            self.assertTrue(check(o, "meth"))
            self.assertFalse(check(o, "missing"))
            self.assertFalse(check(d, "a"))
            self.assertTrue(check(d, "get"))

        self.assertTrue(check(h, "yes"))
        with self.assertRaises(RuntimeError):
            check(p, "bad")
        with self.assertRaises(TypeError):
            check(d, 999)
        non_int = "".join(["cl", "s_", "v"])
        self.assertTrue(check(o, non_int))
        unhashed = ("miss" + "ing_h" + "X")[:-1]
        self.assertFalse(check(d, unhashed))

    def test_l1_multiway_dynamic_keys(self):
        # Probe many distinct interned keys on exact dict and object to exercise
        # L1 ways 0, 1, and 2 inside the same 64B cache line.
        def get_or_item(obj, attr):
            try:
                return getattr(obj, attr)
            except AttributeError:
                pass
            return obj[attr]

        keys = [sys.intern(f"dyn_key_{i}") for i in range(64)]
        d = {k: i for i, k in enumerate(keys)}

        for _ in range(200):
            for i, k in enumerate(keys):
                self.assertEqual(get_or_item(d, k), i)


class TestIter25bUnifiedPicLadderAndDictCold(unittest.TestCase):
    def test_poly_pic_getattr_getmethod_setattr_typeattr(self):
        # 4 distinct classes -> exercises 4-way unified emit_poly_pic_ladder
        # across GetAttr, GetMethod, StoreAttr, and TypeAttr (custom metaclass).
        class Meta(type):
            pass

        class A(metaclass=Meta):
            tag = "A"

            def __init__(self, x):
                self.x = x

            def compute(self, n):
                return self.x + n

        class B(metaclass=Meta):
            tag = "B"

            def __init__(self, x):
                self.pad = 0
                self.x = x

            def compute(self, n):
                return self.x * n

        class C(metaclass=Meta):
            __slots__ = ("x",)
            tag = "C"

            def __init__(self, x):
                self.x = x

            def compute(self, n):
                return self.x - n

        class D(metaclass=Meta):
            tag = "D"

            def __init__(self, x):
                self.p1 = 1
                self.p2 = 2
                self.x = x

            def compute(self, n):
                return self.x ^ n

        def poly_get(objs):
            return [o.x for o in objs]

        def poly_set(objs, v):
            for o in objs:
                o.x = v

        def poly_meth(objs, n):
            return [o.compute(n) for o in objs]

        def poly_type(clss):
            return [c.tag for c in clss]

        objs = [A(10), B(10), C(10), D(10)]
        clss = [A, B, C, D]
        for i in range(600):
            v = (i % 17) + 1
            poly_set(objs, v)
            self.assertEqual(poly_get(objs), [v, v, v, v])
            self.assertEqual(poly_meth(objs, 3), [v + 3, v * 3, v - 3, v ^ 3])
            self.assertEqual(poly_type(clss), ["A", "B", "C", "D"])

        # Mutate one class and verify PIC invalidates cleanly
        B.tag = "B2"
        self.assertEqual(poly_type(clss), ["A", "B2", "C", "D"])

    def test_dict_u8_u16_u32_probe_get_contains_store(self):
        # Exercises hot u8 (log2 3..7), cold u16 (log2 8..15), and cold u32
        # (log2 >= 16) for GET, CONTAINS, and STORE (overwrite + empty insert).
        def probe_ops(d, keys):
            total = 0
            for k in keys:
                if k in d:
                    v = d[k]
                    total += v
                    d[k] = v + 1
            return total

        def insert_ops(d, keys):
            for i, k in enumerate(keys):
                d[k] = i

        # u8 dict (small: log2=4)
        u8_str_keys = [f"s{i}" for i in range(10)]
        d_u8_str = {k: i for i, k in enumerate(u8_str_keys)}
        u8_int_keys = list(range(10))
        d_u8_int = {k: k * 2 for k in u8_int_keys}

        # u16 dict (medium: 500 entries -> log2=10)
        u16_str_keys = [f"m{i}" for i in range(500)]
        d_u16_str = {k: i for i, k in enumerate(u16_str_keys)}
        u16_int_keys = list(range(500))
        d_u16_int = {k: k for k in u16_int_keys}

        # u32 dict (large: 45000 entries -> log2=16)
        u32_str_keys = [f"L{i}" for i in range(45000)]
        d_u32_str = {k: i for i, k in enumerate(u32_str_keys)}
        u32_sample = u32_str_keys[:20] + u32_str_keys[-20:]

        for _ in range(300):
            probe_ops(d_u8_str, u8_str_keys)
            probe_ops(d_u8_int, u8_int_keys)
            probe_ops(d_u16_str, u16_str_keys[:25])
            probe_ops(d_u16_int, u16_int_keys[:25])
            probe_ops(d_u32_str, u32_sample)

        self.assertEqual(d_u8_str["s0"], 300)
        self.assertEqual(d_u8_int[0], 300)
        self.assertEqual(d_u16_str["m0"], 300)
        self.assertEqual(d_u16_int[0], 300)
        self.assertEqual(d_u32_str["L0"], 300)

        # Empty-slot inserts into fresh u8 and u16 dicts (verifies ownership/RC)
        for _ in range(50):
            fresh_u8 = {}
            insert_ops(fresh_u8, u8_str_keys)
            self.assertEqual(len(fresh_u8), len(u8_str_keys))
            self.assertEqual(fresh_u8["s9"], 9)

            fresh_u16 = {}
            insert_ops(fresh_u16, u16_str_keys)
            self.assertEqual(len(fresh_u16), len(u16_str_keys))
            self.assertEqual(fresh_u16["m499"], 499)

        # BaseContext-style dict lookup loop
        class BaseCtx:
            def __init__(self, dicts):
                self.dicts = dicts

            def __getitem__(self, key):
                for d in reversed(self.dicts):
                    if key in d:
                        return d[key]
                raise KeyError(key)

        ctx = BaseCtx([d_u8_str, d_u16_str])
        for _ in range(1000):
            self.assertEqual(ctx["s0"], 300)
            self.assertEqual(ctx["m0"], 300)
        with self.assertRaises(KeyError):
            _ = ctx["definitely_absent"]

    def test_super_lookup_many_sites_tpl_bounds(self):
        # Exercise TryInlineSuperLookup (both instance and class receiver)
        # across many super() calls in one function to stress tpl_slot allocation.
        class Base:
            val = 7

            def f(self, x):
                return x + 1

            def g(self, x):
                return x + 2

        class Child(Base):
            def __new__(cls):
                return super().__new__(cls)

            def many(self, x):
                s = 0
                s += super().f(x) + super().g(x) + super().val
                s += super().f(x) + super().g(x) + super().val
                s += super().f(x) + super().g(x) + super().val
                s += super().f(x) + super().g(x) + super().val
                return s

        for _ in range(600):
            c = Child()
            self.assertEqual(c.many(10), 4 * (11 + 12 + 7))

        gc.collect()


if __name__ == "__main__":
    unittest.main()
