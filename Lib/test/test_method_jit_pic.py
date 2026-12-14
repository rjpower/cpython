"""Tests for Method JIT Regalloc v2, 2-way L1 / FB_POLY Attr PIC, and r12
freelist / mi_heap inline allocation fast paths."""

import gc
import sys
import tracemalloc
import unittest


class TestMethodJitAttrPicAndL1(unittest.TestCase):
    def test_getattr_poly_and_mega_all_kinds(self):
        # Mix inline-slot, NULL-slot class fallback, INST_NO_DICT,
        # INST_NOT_IN_KEYS, and __slots__ (PyMemberDescr_Type _Py_T_VALUE_EX).
        class InlineA:
            x = "class_a"
            def __init__(self, v=None):
                if v is not None:
                    self.x = v

        class InlineB:
            x = "class_b"
            def __init__(self, v=None):
                self.pad = 0
                if v is not None:
                    self.x = v

        class NoDictC:
            __slots__ = ()
            x = "nodict_c"

        class NotInKeysD:
            x = "nik_d"
            def __init__(self):
                self.other = 123

        class SlottedE:
            __slots__ = ("x", "y")
            def __init__(self, v):
                self.x = v
                self.y = 0

        # 4-way FB_POLY (mixed handlers -> stays GetAttr.Generic + PIC ladder)
        def read_poly(objs):
            out = []
            for o in objs:
                out.append(o.x)
            return out

        poly_objs = [InlineA(1), InlineA(), NoDictC(), NotInKeysD(), SlottedE(42)]
        for _ in range(300):
            res = read_poly(poly_objs)
        self.assertEqual(res, [1, "class_a", "nodict_c", "nik_d", 42])

        # Materialize __dict__ on NotInKeysD and override x: values->valid becomes 0
        d_mat = NotInKeysD()
        d_mat.__dict__["x"] = "shadowed_d"
        self.assertEqual(read_poly([d_mat]), ["shadowed_d"])

        # Class mutation invalidates tp_version_tag; PIC + L1 must see new value
        NoDictC.x = "nodict_c_v2"
        self.assertEqual(read_poly([NoDictC()]), ["nodict_c_v2"])

        # Megamorphic (16 distinct classes -> forces FB_MEGA + L1 Way-0/Way-1)
        classes = []
        for i in range(16):
            if i % 4 == 0:
                ns = {"x": f"cls_{i}"}
                c = type(f"MegaInline{i}", (), ns)
            elif i % 4 == 1:
                ns = {"__slots__": (), "x": f"nodict_{i}"}
                c = type(f"MegaNoDict{i}", (), ns)
            elif i % 4 == 2:
                ns = {"__slots__": ("x",)}
                c = type(f"MegaSlot{i}", (), ns)
            else:
                ns = {"x": f"nik_{i}"}
                c = type(f"MegaNIK{i}", (), ns)
            classes.append(c)

        mega_objs = []
        expected = []
        for i, c in enumerate(classes):
            o = c()
            if i % 4 == 0:
                if i % 8 == 0:
                    o.x = i * 10
                    expected.append(i * 10)
                else:
                    # Leave slot NULL (set another attr so inline values exist)
                    o.other = i
                    expected.append(f"cls_{i}")
            elif i % 4 == 1:
                expected.append(f"nodict_{i}")
            elif i % 4 == 2:
                o.x = f"slot_{i}"
                expected.append(f"slot_{i}")
            else:
                o.other = i
                expected.append(f"nik_{i}")
            mega_objs.append(o)

        def read_mega(objs):
            return [o.x for o in objs]

        for _ in range(300):
            got = read_mega(mega_objs)
        self.assertEqual(got, expected)

    def test_getattr_member_descr_c_types_and_foreign_descr(self):
        # Exercise Py_T_OBJECT_EX / _Py_T_OBJECT on slice (both int/float
        # inline-canonicalized values AND non-number objects AND None)
        class HasStart:
            def __init__(self, v):
                self.start = v

        class SlotStart:
            __slots__ = ("start",)
            def __init__(self, v):
                self.start = v

        class NoDictStart:
            __slots__ = ()
            start = "nd"

        def get_start(items):
            return [x.start for x in items]

        items = [
            slice(1, 2, 3),
            slice(1.5, 2.5, None),
            slice("abc", None, None),
            slice(None, 10, 1),
            HasStart(7),
            SlotStart(8),
            NoDictStart(),
        ]
        for _ in range(300):
            res = get_start(items)
        self.assertEqual(res, [1, 1.5, "abc", None, 7, 8, "nd"])

        # Foreign PyMemberDescr_Type assigned to unrelated class must raise TypeError
        class Foreign:
            start = SlotStart.start

        f = Foreign()
        with self.assertRaises(TypeError):
            get_start([f])

        # Unset __slots__ member must raise AttributeError
        empty_slot = SlotStart.__new__(SlotStart)
        with self.assertRaises(AttributeError):
            get_start([empty_slot])

    def test_getmethod_poly_and_mega(self):
        classes = []
        for i in range(10):
            if i % 2 == 0:
                def make_fn(k):
                    return lambda self, v: k + v
                c = type(f"MethNoDict{i}", (), {"__slots__": (), "f": make_fn(i)})
            else:
                def make_fn(k):
                    return lambda self, v: k * 10 + v
                c = type(f"MethVals{i}", (), {"f": make_fn(i)})
            classes.append(c)

        objs = [c() for c in classes]
        for i, o in enumerate(objs):
            if i % 2 == 1:
                o.tag = i

        def call_all(items):
            total = 0
            for o in items:
                total += o.f(1)
            return total

        # Warm first 3 (FB_POLY), then all 10 (FB_MEGA)
        for _ in range(250):
            r_poly = call_all(objs[:3])
        self.assertEqual(r_poly, (0 + 1) + (10 + 1) + (2 + 1))

        for _ in range(300):
            r_mega = call_all(objs)
        expected = sum((i + 1) if i % 2 == 0 else (i * 10 + 1) for i in range(10))
        self.assertEqual(r_mega, expected)

        # Instance shadowing method via __dict__ must override class method
        shadow = classes[1]()
        shadow.f = lambda v: 9999 + v
        self.assertEqual(call_all([shadow]), 10000)

    def test_setattr_poly_and_mega_semantics(self):
        # Polymorphic + megamorphic existing-slot overwrites, new-slot growth,
        # materialized __dict__, __del__ finalizer on replaced value, and custom
        # __setattr__ / read-only property guards.
        finalized = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag
            def __del__(self):
                finalized.append(self.tag)

        classes = []
        for i in range(8):
            c = type(f"SetCls{i}", (), {})
            classes.append(c)

        objs = []
        for i, c in enumerate(classes):
            o = c()
            o.a = i
            o.val = i
            objs.append(o)

        def set_val(items, v):
            for o in items:
                o.val = v

        # First 3 classes -> FB_POLY PIC; then all 8 -> FB_MEGA 2-way L1
        for k in range(250):
            set_val(objs[:3], k)
        self.assertEqual([o.val for o in objs[:3]], [249, 249, 249])

        for k in range(300):
            set_val(objs, k)
        self.assertEqual([o.val for o in objs], [299] * 8)

        # Finalizer must run when old inline slot value is overwritten
        objs[0].val = Tracked("replaced_0")
        set_val([objs[0]], 12345)
        gc.collect()
        self.assertIn("replaced_0", finalized)
        self.assertEqual(objs[0].val, 12345)

        # New attribute (slot currently NULL) must still be stored via fallback
        fresh = classes[0]()
        set_val([fresh], 777)
        self.assertEqual(fresh.val, 777)

        # Materialized __dict__ must stay consistent
        mat = classes[1]()
        mat.val = 1
        d = mat.__dict__
        set_val([mat], 888)
        self.assertEqual(mat.val, 888)
        self.assertEqual(d["val"], 888)

        # Custom __setattr__ must NOT be bypassed
        calls = []
        class CustomSet:
            def __setattr__(self, name, value):
                calls.append((name, value))
                super().__setattr__(name, value)

        cs = CustomSet()
        cs.val = 0
        calls.clear()
        set_val([cs], 55)
        self.assertEqual(calls, [("val", 55)])
        self.assertEqual(cs.val, 55)

        # Read-only property must still raise AttributeError
        class ReadOnly:
            @property
            def val(self):
                return 1

        with self.assertRaises(AttributeError):
            set_val([ReadOnly()], 2)


class TestMethodJitFreelistAndMiHeap(unittest.TestCase):
    def test_empty_dict_freelist_and_mi_heap_burst(self):
        def make_dicts(n):
            out = []
            for _ in range(n):
                d = {}
                out.append(d)
            return out

        # Warm up JIT
        for _ in range(200):
            make_dicts(4)

        # Burst > freelist capacity (forces mi_heap pop + GC link)
        dicts = make_dicts(4000)
        self.assertEqual(len(dicts), 4000)
        self.assertEqual(len({id(d) for d in dicts}), 4000)
        for i, d in enumerate(dicts):
            self.assertEqual(type(d), dict)
            self.assertEqual(len(d), 0)
            if i % 200 == 0:
                d["k"] = i
                self.assertEqual(d["k"], i)
        del dicts
        gc.collect()

    def test_short_ascii_concat_all_lengths_and_burst(self):
        def concat(a, b):
            return a + b

        # Warm up Add.Text
        for _ in range(300):
            self.assertEqual(concat("ab", "cd"), "abcd")

        # Exhaustive length matrix: 0..20 x 0..20 covering empty shortcuts,
        # ascii_48 (2..15), ascii_64 (16..31), and slow path (32..40),
        # exercising 1..3, 4..7, 8..16, and 17..30 byte copy buckets.
        alpha = "abcdefghijklmnopqrstuvwxyz0123456789ABCD"
        kept = []
        for l1 in range(0, 21):
            s1 = alpha[:l1]
            for l2 in range(0, 21):
                s2 = alpha[20:20 + l2]
                got = concat(s1, s2)
                exp = "".join((s1, s2))
                self.assertEqual(got, exp, f"mismatch for len {l1}+{l2}")
                self.assertEqual(len(got), l1 + l2)
                self.assertEqual(hash(got), hash(exp))
                kept.append(got)

        # Burst past ascii_48 / ascii_64 freelist capacity to exercise mi_heap
        burst48 = [concat("abc", "defg") for _ in range(2000)]
        burst64 = [concat("0123456789", "abcdefghij") for _ in range(2000)]
        self.assertTrue(all(s == "abcdefg" for s in burst48))
        self.assertTrue(all(s == "0123456789abcdefghij" for s in burst64))

        # Non-ASCII must fall back cleanly
        self.assertEqual(concat("caf\xe9", "!"), "caf\xe9!")
        self.assertEqual(concat("a", "\u2603"), "a\u2603")
        self.assertEqual(concat("\U0001f600", "x"), "\U0001f600x")
        del kept, burst48, burst64

    def test_embedded_list_and_init_mi_heap_burst(self):
        class Point:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def make_points_and_lists(n):
            out = []
            for i in range(n):
                p = Point(i, i + 1)
                out.append([p, i])
            return out

        for _ in range(150):
            make_points_and_lists(4)

        items = make_points_and_lists(3000)
        self.assertEqual(len(items), 3000)
        self.assertEqual(items[0][0].x, 0)
        self.assertEqual(items[-1][0].y, 3000)
        self.assertEqual(items[-1][1], 2999)
        del items
        gc.collect()

    def test_tracemalloc_dynamic_toggle_and_gc_threshold(self):
        def alloc_mix(n):
            out = []
            for i in range(n):
                d = {}
                s = "ab" + "cd"
                l = [d, s]
                out.append(l)
            return out

        # Compile while default mimalloc is active
        for _ in range(200):
            alloc_mix(3)

        # Dynamically enable tracemalloc AFTER JIT compilation: runtime
        # allocator guard must catch it and track allocations cleanly!
        was_tracing = tracemalloc.is_tracing()
        if not was_tracing:
            tracemalloc.start()
        try:
            snap1 = tracemalloc.take_snapshot()
            held = alloc_mix(500)
            snap2 = tracemalloc.take_snapshot()
            self.assertEqual(len(held), 500)
            self.assertEqual(held[0][1], "abcd")
            self.assertEqual(held[0][0], {})
            # Snapshot diff must work without crashes or corruption
            _ = snap2.compare_to(snap1, "lineno")
            del held
        finally:
            if not was_tracing:
                tracemalloc.stop()

        # Verify gc.set_threshold(0) (disabled) and tight threshold both work
        old_thresh = gc.get_threshold()
        try:
            gc.set_threshold(0, 0, 0)
            res = alloc_mix(200)
            self.assertEqual(len(res), 200)
            gc.set_threshold(50, 10, 10)
            res2 = alloc_mix(200)
            self.assertEqual(len(res2), 200)
        finally:
            gc.set_threshold(*old_thresh)
        gc.collect()


class TestMethodJitRegallocV2(unittest.TestCase):
    def test_zero_call_loop_three_pins_and_slot_carries(self):
        # Zero-call inner loop with 3+ hot locals + internal diamond branch
        # exercising loop-aware 3-pin (R15/R14/RBX) and Frame.slots carries.
        def hot_loop(n, a, b, c):
            i = 0
            while i < n:
                if i & 1:
                    a = a + b
                    b = b + 1
                else:
                    c = c + a
                    b = b + 2
                i = i + 1
            return (a, b, c, i)

        # Reference computation in pure Python before JIT warms up
        def ref_loop(n, a, b, c):
            for i in range(n):
                if i & 1:
                    a += b
                    b += 1
                else:
                    c += a
                    b += 2
            return (a, b, c, n)

        expected = ref_loop(500, 3, 5, 7)
        for _ in range(100):
            got = hot_loop(500, 3, 5, 7)
        self.assertEqual(got, expected)

    def test_carried_slot_canonical_memory_on_exception(self):
        # Ensure canonical Frame.slots[s] memory is up-to-date when a guard
        # fails or an exception is raised inside a block with carried slots.
        def loop_with_div(items):
            acc = 0
            last = -1
            for x in items:
                if x > 0:
                    acc = acc + x
                else:
                    acc = acc - x
                last = x
                try:
                    acc = acc + (100 // x)
                except ZeroDivisionError:
                    return (acc, last)
            return (acc, last)

        for _ in range(200):
            self.assertEqual(loop_with_div([2, 5, 10]), (2 + 50 + 5 + 20 + 10 + 10, 10))
        self.assertEqual(loop_with_div([2, 5, 0, 10]), (2 + 50 + 5 + 20, 0))

    def test_unpack_tuple2_inline_recycle(self):
        # Producer prevented from inlining via try/except so Unpack.Tuple(2)
        # receives refcnt-1 temporary 2-tuples from a call.
        def make_pair(i):
            try:
                return (i, i + 1)
            except ZeroDivisionError:
                return (0, 0)

        def sum_pairs(n):
            total = 0
            for i in range(n):
                a, b = make_pair(i)
                total += a + b
            return total

        def alias_unpack(n):
            last = 0
            for i in range(n):
                a, a = make_pair(i)
                last = a
            return last

        shared = [(i, i * 2) for i in range(20)]
        def unpack_shared(items):
            total = 0
            for pair in items:
                a, b = pair
                total += a + b
            return total

        d = {f"k{i}": i for i in range(32)}
        def unpack_dict_items(m):
            total = 0
            for k, v in m.items():
                total += len(k) + v
            return total

        for _ in range(150):
            self.assertEqual(sum_pairs(40), sum(2 * i + 1 for i in range(40)))
            self.assertEqual(alias_unpack(20), 20)
            self.assertEqual(unpack_shared(shared), sum(3 * i for i in range(20)))
            self.assertEqual(unpack_dict_items(d),
                             sum(len(k) + v for k, v in d.items()))
        # Verify shared tuples were not corrupted by recycle.
        self.assertEqual(shared[5], (5, 10))

    def test_attr_frame_claimable_inline(self):
        class Plain:
            def __init__(self, x):
                self.x = x

        class WithProp:
            def __init__(self, x):
                self._x = x
            @property
            def x(self):
                return self._x * 2

        class CustomGA:
            def __getattribute__(self, name):
                if name == "x":
                    return 99
                return super().__getattribute__(name)

        def read_x(obj):
            return obj.x

        def read_real(v):
            return v.real

        p = Plain(7)
        wp = WithProp(7)
        cg = CustomGA()
        for _ in range(200):
            self.assertEqual(read_x(p), 7)
            self.assertEqual(read_x(wp), 14)
            self.assertEqual(read_x(cg), 99)
            self.assertEqual(read_real(42), 42)
            self.assertEqual(read_real(3.5), 3.5)

    def test_dynamic_set_contains_ascii_bitmap(self):
        # Dynamic parameter frozenset/set (MASK64 and MASK128) + mutation.
        fs_small = frozenset("0123456789+-.:")  # all ord < 64 -> MASK64
        fs_large = frozenset(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-"
        )  # > 64 chars -> MASK128
        s_mut = set("abcdefghijklmnopqrstuvwxyz")

        def check_in(chars, seq):
            hits = 0
            for ch in seq:
                if ch in chars:
                    hits += 1
            return hits

        probe = ["a", "Z", "5", "+", "", "ab", "\u00e9", 1, "!", "_"]
        for _ in range(200):
            self.assertEqual(check_in(fs_small, probe), 2)   # "5", "+"
            self.assertEqual(check_in(fs_large, probe), 4)   # "a", "Z", "5", "_"
            self.assertEqual(check_in(s_mut, probe), 1)      # "a"

        # Mutate set to verify ASCII bitmap invalidation.
        s_mut.add("ab")
        self.assertEqual(check_in(s_mut, probe), 2)          # "a", "ab"
        s_mut.remove("ab")
        s_mut.add("!")
        for _ in range(100):
            self.assertEqual(check_in(s_mut, probe), 2)      # "a", "!"

    def test_isinstance_runtime_tuple2_and_nonobj(self):
        import collections.abc

        class MyDict(dict):
            pass

        class MyList(list):
            pass

        def check_pair(x, t0, t1):
            return isinstance(x, (t0, t1))

        def check_single(x, t):
            return isinstance(x, t)

        samples = [
            ({}, True),
            ([], True),
            (MyDict(), True),
            (MyList(), True),
            ("abc", False),
            (42, False),
            (3.14, False),
            (None, False),
            (True, False),
        ]
        for _ in range(200):
            for val, expected in samples:
                self.assertIs(check_pair(val, dict, list), expected)
            self.assertIs(check_pair(42, int, float), True)
            self.assertIs(check_pair(3.14, int, float), True)
            self.assertIs(check_pair("x", int, float), False)
            self.assertIs(check_pair(42, object, str), True)
            self.assertIs(check_pair(3.14, str, object), True)
            self.assertIs(check_single(42, int), True)
            self.assertIs(check_single(42, float), False)
            self.assertIs(check_single(3.14, float), True)
            self.assertIs(check_single(3.14, object), True)
            self.assertIs(check_single({}, collections.abc.Mapping), True)
            self.assertIs(check_single(42, collections.abc.Mapping), False)

        # Left-to-right short-circuit and TypeError preservation.
        self.assertIs(check_pair({}, dict, 123), True)
        with self.assertRaises(TypeError):
            check_pair([], dict, 123)
        with self.assertRaises(TypeError):
            check_pair(42, dict, 123)
        with self.assertRaises(TypeError):
            check_pair({}, 123, dict)

    def test_type_getattro_l1_and_custom_metaclass(self):
        class MetaWithDataDescr(type):
            @property
            def dyn(cls):
                return cls.__name__ + "_meta"

        class MetaPlain(type):
            meta_tag = "plain_meta"

        class C1(metaclass=MetaWithDataDescr):
            val = 10
            dyn = "shadowed_by_data_descr"

        class C2(metaclass=MetaPlain):
            val = 20

        class PlainCls:
            val = 30

        def get_val(cls):
            return cls.val

        def get_dyn(cls):
            return cls.dyn

        for _ in range(200):
            self.assertEqual(get_val(PlainCls), 30)
            self.assertEqual(get_val(C1), 10)
            self.assertEqual(get_val(C2), 20)
            self.assertEqual(get_dyn(C1), "C1_meta")

        C2.val = 200
        PlainCls.val = 300
        self.assertEqual(get_val(C2), 200)
        self.assertEqual(get_val(PlainCls), 300)

    def test_fast_entry_tuple2_dynamic_non_tuple_bailout(self):
        # Regression test for P0-1: mj_dedup_empty_exits must not merge
        # MJ_T2_UNPACK's bail_bid (has_fast_ret == 0) with exit_bid
        # (has_fast_ret == 2) when a fast_entry_tuple2 callee dynamically
        # returns a non-2-tuple value.
        def maybe_pair(mode, x):
            y = x + 1
            if mode == 0:
                res = (x, y)
            elif mode == 1:
                res = y
            elif mode == 2:
                res = (x,)
            else:
                res = (x, y, y + 1)
            return res

        def caller(mode, x):
            a, b = maybe_pair(mode, x)
            return a + b

        for i in range(250):
            self.assertEqual(caller(0, i), 2 * i + 1)

        with self.assertRaises(TypeError):
            caller(1, 42)
        with self.assertRaises(ValueError):
            caller(2, 42)
        with self.assertRaises(ValueError):
            caller(3, 42)
        # Fast path still works cleanly after bailouts.
        self.assertEqual(caller(0, 100), 201)

    def test_poly_setattr_slots_member_pic(self):
        # Polymorphic StoreAttr PIC with __slots__ (MJ_PIC_MEMBER_VAL):
        # first-time store (NULL -> obj), overwrite (obj -> obj), shared slot
        # offset across subclasses, mixed __dict__ + __slots__, and fallback.
        class SlotBase:
            __slots__ = ("val",)

        class SlotSubA(SlotBase):
            __slots__ = ("extra_a",)

        class SlotSubB(SlotBase):
            __slots__ = ("extra_b",)

        class SlotOther:
            __slots__ = ("pad", "val")

        class DictObj:
            def __init__(self, v):
                self.val = v

        class ReadOnlyObj:
            @property
            def val(self):
                return 0

        def set_val(obj, v):
            obj.val = v

        # First-time store + overwrite on 3 __slots__ classes + 1 __dict__ class
        a = SlotSubA()
        b = SlotSubB()
        c = SlotOther()
        d = DictObj(0)
        for i in range(250):
            set_val(a, i)
            set_val(b, i + 1)
            set_val(c, i + 2)
            set_val(d, i + 3)
        self.assertEqual((a.val, b.val, c.val, d.val), (249, 250, 251, 252))

        # Fresh uninitialized __slots__ instance after PIC warmup
        fresh = SlotSubA()
        set_val(fresh, "hello")
        self.assertEqual(fresh.val, "hello")

        # Read-only property fallback must raise AttributeError
        with self.assertRaises(AttributeError):
            set_val(ReadOnlyObj(), 1)

    def test_poly_getattr_shared_payload_and_2way(self):
        class Base:
            __slots__ = ("x", "y")
            def __init__(self, x, y):
                self.x = x
                self.y = y
            def tag(self):
                return self.x

        class Sub1(Base):
            __slots__ = ()

        class Sub2(Base):
            __slots__ = ()

        class Sub3(Base):
            __slots__ = ()
            def tag(self):
                return self.y * 10

        class DictSub:
            def __init__(self, x):
                self.x = x
            def tag(self):
                return self.x + 100

        def get_x_and_tag(o):
            return o.x + o.tag()

        objs = [Base(1, 2), Sub1(3, 4), Sub2(5, 6), Sub3(7, 8)]
        for _ in range(250):
            got = [get_x_and_tag(o) for o in objs]
        self.assertEqual(got, [2, 6, 10, 87])
        # Miss past 4-way PIC falls back cleanly.
        self.assertEqual(get_x_and_tag(DictSub(9)), 118)

    def test_foriter_range_and_exact_sequence_inline(self):
        def sum_iter(it):
            total = 0
            for x in it:
                total += x
            return total

        def check_seq(item, seq):
            return item in seq

        class CustomIter:
            def __init__(self, n):
                self.i = 0
                self.n = n
            def __iter__(self):
                return self
            def __next__(self):
                if self.i >= self.n:
                    raise StopIteration
                v = self.i
                self.i += 1
                return v

        class CustomSeq:
            def __contains__(self, item):
                return item == "magic"

        for _ in range(250):
            self.assertEqual(sum_iter(range(10)), 45)
            self.assertEqual(sum_iter(range(0)), 0)
            self.assertEqual(sum_iter(range(10, 0, -2)), 30)
            self.assertTrue(check_seq("b", "abc"))
            self.assertFalse(check_seq("z", "abc"))
            self.assertTrue(check_seq(2, (1, 2, 3)))
            self.assertTrue(check_seq(3, [1, 2, 3]))
            self.assertFalse(check_seq(9, [1, 2, 3]))

        # Non-range iterable and non-sequence container fallback
        self.assertEqual(sum_iter(CustomIter(6)), 15)
        self.assertEqual(sum_iter([10, 20, 30]), 60)
        self.assertTrue(check_seq("magic", CustomSeq()))
        self.assertFalse(check_seq("other", CustomSeq()))

    def test_consecutive_leaf_calls_dom_opt_and_fallback(self):
        # Large enough to avoid inlining while staying eligible for leaf_entry
        # (pure arithmetic/branches, <= MJ_LEAF_MAX_WORDS).
        def leaf_fn(x):
            a = x + 1
            b = a * 3
            if b > 50:
                b = b - 7
            else:
                b = b + 5
            c = (b ^ 13) + a
            if c > 100:
                c = c - 19
            else:
                c = c + 11
            return c + x

        def call_twice(fn, x, y):
            r1 = fn(x)
            r2 = fn(y)
            return r1 + r2

        # Warm leaf_fn first so jit_leaf_entry is installed before call_twice
        # compiles to Tier 2 and emits consecutive leaf_call terminators.
        for i in range(400):
            leaf_fn(i)
        for i in range(400):
            got = call_twice(leaf_fn, i, i + 1)
            self.assertEqual(got, leaf_fn(i) + leaf_fn(i + 1))

        # Trigger fallback on second call (non-int triggers bailout inside leaf_fn).
        with self.assertRaises(TypeError):
            call_twice(leaf_fn, 5, "bad")
        # Trigger guard fallback with a different callable.
        self.assertEqual(call_twice(lambda v: v * 2, 3, 4), 14)

    def test_builtin_issubclass_and_getattr_intrinsics(self):
        class Base:
            x = 10
            def __init__(self, v):
                self.v = v

        class Sub(Base):
            pass

        class SubSub(Sub):
            pass

        class Meta(type):
            def __subclasscheck__(cls, sub):
                return sub is int

        class VirtualBase(metaclass=Meta):
            pass

        class DynAttr:
            def __getattr__(self, name):
                return f"dyn:{name}"

        def check_sub(a, b):
            return issubclass(a, b)

        def get_repr_attr(t):
            return getattr(t, "__repr__", None)

        def get_v_default(o):
            return getattr(o, "v", -1)

        def get_v_strict(o):
            return getattr(o, "v")

        for _ in range(400):
            self.assertTrue(check_sub(Sub, Base))
            self.assertTrue(check_sub(SubSub, Base))
            self.assertTrue(check_sub(Base, Base))
            self.assertFalse(check_sub(Base, Sub))
            self.assertFalse(check_sub(str, int))
            self.assertTrue(check_sub(bool, int))
            self.assertIs(get_repr_attr(dict), dict.__repr__)
            self.assertIs(get_repr_attr(list), list.__repr__)
            self.assertIs(get_repr_attr(tuple), tuple.__repr__)
            self.assertIs(get_repr_attr(int), int.__repr__)
            self.assertEqual(get_v_default(Base(42)), 42)
            self.assertEqual(get_v_strict(Base(7)), 7)

        # Fallbacks: tuple classinfo, custom metaclass __subclasscheck__, TypeError.
        self.assertTrue(check_sub(Sub, (int, Base)))
        self.assertFalse(check_sub(str, (int, Base)))
        self.assertTrue(check_sub(int, VirtualBase))
        self.assertFalse(check_sub(str, VirtualBase))
        with self.assertRaises(TypeError):
            check_sub(123, Base)
        with self.assertRaises(TypeError):
            check_sub(Base, 123)

        # getattr fallbacks: missing attr default, AttributeError, __getattr__, non-obj.
        self.assertEqual(get_v_default(object()), -1)
        self.assertEqual(get_v_default(42), -1)
        self.assertEqual(get_v_default(DynAttr()), "dyn:v")
        with self.assertRaises(AttributeError):
            get_v_strict(object())

    def test_call_poly_exact_inline_pic_and_fallbacks(self):
        class A:
            def __init__(self, x):
                self.x = x
            def compute(self, y):
                return self.x + y

        class B(A):
            def compute(self, y):
                return self.x * y

        class C(A):
            def compute(self, y):
                return self.x - y

        class D(A):
            def compute(self, y):
                return self.x + y * 2

        class E(A):
            def compute(self, y):
                return self.x + y * 3

        def dispatch(obj, y):
            return obj.compute(y)

        objs = [A(10), B(10), C(10), D(10)]
        for _ in range(400):
            got = [dispatch(o, 3) for o in objs]
        self.assertEqual(got, [13, 30, 7, 16])

        # 5th callee falls back cleanly to slow PolyProbe / miss path.
        self.assertEqual(dispatch(E(10), 3), 19)

        # Replacing __code__ invalidates func_version and falls back cleanly.
        orig_code = A.compute.__code__
        try:
            A.compute.__code__ = (lambda self, y: self.x + y + 100).__code__
            self.assertEqual(dispatch(A(10), 3), 113)
        finally:
            A.compute.__code__ = orig_code
        self.assertEqual(dispatch(A(10), 3), 13)

    def test_typed_tuple_close_and_trace_set_contains(self):
        chars = frozenset("abcde\n\t")
        dyn_chars = set("xyz0123456789")

        def count_hits(s):
            n = 0
            for ch in s:
                if ch in chars:
                    n += 1
                if ch in dyn_chars:
                    n += 2
            return n

        sample = "abcde\n\tzzz0123hello world!" * 20
        expected = sum((1 if ch in chars else 0) + (2 if ch in dyn_chars else 0)
                       for ch in sample)
        for _ in range(50):
            self.assertEqual(count_hits(sample), expected)
        # Non-ASCII key exercises guard exit cleanly.
        self.assertEqual(count_hits("a\u00e9x\u2603"), 3)
        # Mutating dynamic set invalidates / updates bitmap properly.
        dyn_chars.add("!")
        self.assertEqual(count_hits("a!"), 3)

        # Exercise 2-tuple closes with uncounted, counted, and aliased elements.
        def churn_tuples(n):
            acc = 0
            box = [1, 2]
            for i in range(n):
                t_int = (i, i + 1)
                t_same = (box, box)
                t_mix = (box, i)
                acc += t_int[0] + t_same[0][0] + t_mix[1]
            return acc

        for _ in range(50):
            self.assertEqual(churn_tuples(100), 10000)

    def test_front_pic_mega_and_partial_poly_invalidation(self):
        """Verify FB_MEGA front-PIC -> L1 chaining and partial FB_POLY sites
        (mixing inline-slot / class-attr / @property / GetAttr.Class) stay
        coherent across class mutations, descriptor overrides, MRO changes,
        and materialized __dict__."""
        class BaseNode:
            tag = "base"
            def __init__(self, v=None):
                if v is not None:
                    self.tag = v
                self.other = 1

        class NodeA(BaseNode):
            pass

        class NodeB(BaseNode):
            pass

        class NodeC(BaseNode):
            pass

        class NodeD(BaseNode):
            pass

        class NodeE(BaseNode):
            tag = "node_e"

        class NodeF:
            __slots__ = ("tag",)
            def __init__(self, v):
                self.tag = v

        class PropNode:
            def __init__(self, v):
                self._v = v
            @property
            def tag(self):
                return f"prop:{self._v}"

        # 1) Partial FB_POLY: 1 inline-slot class + 1 @property class
        def read_partial_poly(items):
            return [o.tag for o in items]

        p_items = [NodeA("a1"), PropNode("p1"), NodeA()]
        for _ in range(300):
            self.assertEqual(read_partial_poly(p_items), ["a1", "prop:p1", "base"])

        # Override class attr with data descriptor on front-PIC type NodeA
        NodeA.tag = property(lambda self: "a_prop_override")
        try:
            self.assertEqual(
                read_partial_poly(p_items),
                ["a_prop_override", "prop:p1", "a_prop_override"],
            )
        finally:
            del NodeA.tag
        self.assertEqual(read_partial_poly(p_items), ["a1", "prop:p1", "base"])

        # 2) FB_MEGA with >4 classes (front-PIC for initial classes + L1 tail)
        def read_mega_front(items):
            return [o.tag for o in items]

        m_items = [
            NodeA("a"), NodeB("b"), NodeC("c"), NodeD("d"),
            NodeE(), NodeF("f"), PropNode("p"),
        ]
        for _ in range(300):
            self.assertEqual(
                read_mega_front(m_items),
                ["a", "b", "c", "d", "node_e", "f", "prop:p"],
            )

        # Materialize __dict__ on a front-PIC instance (values->valid becomes 0)
        mat_a = NodeA()
        mat_a.__dict__["tag"] = "mat_a"
        self.assertEqual(read_mega_front([mat_a]), ["mat_a"])

        # Mutate BaseNode.tag -> invalidates tp_version_tag of all subclasses
        BaseNode.tag = "base_v2"
        self.assertEqual(
            read_mega_front([NodeA(), NodeB(), NodeE()]),
            ["base_v2", "base_v2", "node_e"],
        )

        # 3) FB_MEGA GetMethod front-PIC -> L1 chaining + method mutation
        class M1:
            def calc(self, x):
                return x + 1
        class M2:
            __slots__ = ()
            def calc(self, x):
                return x + 2
        class M3:
            def calc(self, x):
                return x + 3
        class M4:
            __slots__ = ()
            def calc(self, x):
                return x + 4
        class M5:
            def calc(self, x):
                return x + 5
        class M6:
            __slots__ = ()
            def calc(self, x):
                return x + 6

        def call_mega(items, x):
            acc = 0
            for o in items:
                acc += o.calc(x)
            return acc

        mobjs = [M1(), M2(), M3(), M4(), M5(), M6()]
        for _ in range(300):
            self.assertEqual(call_mega(mobjs, 10), 81)
        M1.calc = lambda self, x: x + 100
        self.assertEqual(call_mega(mobjs, 10), 180)

    def test_builtin_getattr_default_and_hasattr_intrinsics(self):
        """Verify 3-arg getattr(obj, const, default) absent fast path and
        hasattr(obj, const) intrinsic across all L1 kinds, materialized dicts,
        mutations, raising properties, foreign descriptors, and __getattr__."""
        class Plain:
            def __init__(self, set_x=True):
                if set_x:
                    self.x = "inst_x"
                self.y = 1
            def meth(self):
                return 42

        class NoDict:
            __slots__ = ()
            present = "nd_val"
            def meth(self):
                return 7

        class NotInKeys:
            def __init__(self):
                self.only_other = 99

        class WithCustomGetAttr:
            def __getattr__(self, name):
                if name == "x":
                    return "custom_x"
                raise AttributeError(name)

        class RaisingProp:
            @property
            def x(self):
                raise AttributeError("missing via prop")

            @property
            def boom(self):
                raise ValueError("must propagate")

        sentinel = object()

        def do_getattr_x(o, d):
            return getattr(o, "x", d)

        def do_getattr_boom(o, d):
            return getattr(o, "boom", d)

        def do_hasattr_x(o):
            return hasattr(o, "x")

        def do_hasattr_meth(o):
            return hasattr(o, "meth")

        def do_hasattr_boom(o):
            return hasattr(o, "boom")

        p_set = Plain(True)
        p_unset = Plain(False)
        nd = NoDict()
        nik = NotInKeys()
        cust = WithCustomGetAttr()
        rp = RaisingProp()

        # Warm hot JIT paths for both present and absent attributes
        for _ in range(300):
            self.assertEqual(do_getattr_x(p_set, sentinel), "inst_x")
            self.assertIs(do_getattr_x(p_unset, sentinel), sentinel)
            self.assertIs(do_getattr_x(nd, sentinel), sentinel)
            self.assertIs(do_getattr_x(nik, sentinel), sentinel)
            self.assertEqual(do_getattr_x(cust, sentinel), "custom_x")
            self.assertIs(do_getattr_x(rp, sentinel), sentinel)

            self.assertTrue(do_hasattr_x(p_set))
            self.assertFalse(do_hasattr_x(p_unset))
            self.assertFalse(do_hasattr_x(nd))
            self.assertFalse(do_hasattr_x(nik))
            self.assertTrue(do_hasattr_x(cust))
            self.assertFalse(do_hasattr_x(rp))

            self.assertTrue(do_hasattr_meth(p_set))
            self.assertTrue(do_hasattr_meth(nd))
            self.assertFalse(do_hasattr_meth(nik))

        # Materialize __dict__ on NotInKeys and add "x"
        nik_mat = NotInKeys()
        nik_mat.__dict__["x"] = "shadow_nik"
        self.assertEqual(do_getattr_x(nik_mat, sentinel), "shadow_nik")
        self.assertTrue(do_hasattr_x(nik_mat))

        # Dynamic class attribute addition invalidates cached absence
        NotInKeys.x = "cls_x"
        try:
            self.assertEqual(do_getattr_x(nik, sentinel), "cls_x")
            self.assertTrue(do_hasattr_x(nik))
        finally:
            del NotInKeys.x
        self.assertIs(do_getattr_x(nik, sentinel), sentinel)
        self.assertFalse(do_hasattr_x(nik))

        # Non-AttributeError from @property must propagate in both getattr & hasattr
        for _ in range(5):
            with self.assertRaises(ValueError):
                do_getattr_boom(rp, sentinel)
            with self.assertRaises(ValueError):
                do_hasattr_boom(rp)

        # Foreign method descriptor on unrelated class must raise TypeError in hasattr
        class ForeignMeth:
            meth = str.upper

        fm = ForeignMeth()
        with self.assertRaises(TypeError):
            do_hasattr_meth(fm)

    def test_type_getattr_poly_and_custom_metaclass_pic(self):
        """Verify FB_POLY GetAttr.Class (plain type & custom metaclass) and
        FB_MEGA custom-metaclass L1 paths stay coherent across mutations and
        metaclass data-descriptor overrides."""
        # 1) Plain-type FB_POLY GetAttr.Class (exercises poly->aux[i] class_version)
        class P1:
            tag = "p1"
        class P2:
            tag = "p2"
        class P3:
            tag = "p3"

        def read_cls_tag(cls):
            return cls.tag

        plain_classes = [P1, P2, P3]
        for _ in range(300):
            self.assertEqual([read_cls_tag(c) for c in plain_classes],
                             ["p1", "p2", "p3"])
        P2.tag = "p2_updated"
        self.assertEqual([read_cls_tag(c) for c in plain_classes],
                         ["p1", "p2_updated", "p3"])

        # 2) Custom metaclass FB_POLY GetAttr.Class
        class MetaA(type):
            meta_only = "from_meta_a"

        class MA1(metaclass=MetaA):
            val = 10
        class MA2(metaclass=MetaA):
            val = 20
        class MA3(metaclass=MetaA):
            val = 30

        def read_meta_val(cls):
            return cls.val

        def read_meta_only(cls):
            return cls.meta_only

        ma_classes = [MA1, MA2, MA3]
        for _ in range(300):
            self.assertEqual([read_meta_val(c) for c in ma_classes], [10, 20, 30])
            self.assertEqual([read_meta_only(c) for c in ma_classes],
                             ["from_meta_a"] * 3)

        # Mutating class attr and metaclass attr invalidates PIC cleanly.
        MA1.val = 101
        MetaA.meta_only = "from_meta_a_v2"
        self.assertEqual([read_meta_val(c) for c in ma_classes], [101, 20, 30])
        self.assertEqual([read_meta_only(c) for c in ma_classes],
                         ["from_meta_a_v2"] * 3)

        # Adding a data descriptor on the metaclass must shadow class attrs.
        MetaA.val = property(lambda cls: f"shadow:{cls.__name__}")
        try:
            self.assertEqual([read_meta_val(c) for c in ma_classes],
                             ["shadow:MA1", "shadow:MA2", "shadow:MA3"])
        finally:
            del MetaA.val
        self.assertEqual([read_meta_val(c) for c in ma_classes], [101, 20, 30])

        # 3) Custom metaclass FB_MEGA (>4 classes -> alt_meta_ver L1 path)
        class MetaB(type):
            pass

        mb_classes = [
            MetaB(f"MB{i}", (), {"kind": i * 10}) for i in range(6)
        ]

        class PlainFallback:
            kind = 999

        def read_mega_kind(cls):
            return cls.kind

        for _ in range(300):
            self.assertEqual([read_mega_kind(c) for c in mb_classes],
                             [0, 10, 20, 30, 40, 50])
        # Plain-type class mixed into custom-metaclass FB_MEGA site works cleanly.
        self.assertEqual(read_mega_kind(PlainFallback), 999)
        # Metaclass data descriptor invalidates alt_meta_ver L1 guard.
        MetaB.kind = property(lambda cls: f"mb:{cls.__name__}")
        try:
            self.assertEqual([read_mega_kind(c) for c in mb_classes],
                             [f"mb:MB{i}" for i in range(6)])
        finally:
            del MetaB.kind
        self.assertEqual([read_mega_kind(c) for c in mb_classes],
                         [0, 10, 20, 30, 40, 50])

    def test_getattr_hook_poly_pic_and_inline_slot_method(self):
        """Verify FB_POLY GetAttr/GetMethod on __getattr__-hooked types,
        __getattribute__ override safety, and GetMethod on INST_INLINE_SLOT."""
        class HookA:
            cls_tag = "ha"
            def __init__(self, x):
                self.x = x
            def __getattr__(self, name):
                return f"hookA:{name}"
            def compute(self, y):
                return self.x + y

        class HookB:
            __slots__ = ("x",)
            cls_tag = "hb"
            def __init__(self, x):
                self.x = x
            def __getattr__(self, name):
                return f"hookB:{name}"
            def compute(self, y):
                return self.x * y

        class HookC:
            cls_tag = "hc"
            def __init__(self, x):
                self.x = x
            def __getattr__(self, name):
                return f"hookC:{name}"
            def compute(self, y):
                return self.x - y

        def read_x(o):
            return o.x

        def read_missing(o):
            return o.missing_attr

        def call_compute(o, y):
            return o.compute(y)

        objs = [HookA(10), HookB(10), HookC(10)]
        for _ in range(300):
            self.assertEqual([read_x(o) for o in objs], [10, 10, 10])
            self.assertEqual([read_missing(o) for o in objs],
                             ["hookA:missing_attr", "hookB:missing_attr",
                              "hookC:missing_attr"])
            self.assertEqual([call_compute(o, 3) for o in objs], [13, 30, 7])

        # Shadowing compute on an instance of HookA (INST_INLINE_SLOT) must win.
        shadow_a = HookA(10)
        shadow_a.compute = lambda y: y + 1000
        self.assertEqual(call_compute(shadow_a, 3), 1003)

        # Dynamically overriding __getattribute__ must NOT be bypassed by PIC.
        HookA.__getattribute__ = lambda self, name: f"intercept:{name}"
        try:
            self.assertEqual(read_x(objs[0]), "intercept:x")
        finally:
            del HookA.__getattribute__
        self.assertEqual(read_x(objs[0]), 10)

    def test_type_cache_l1_ways_and_mru_invalidation(self):
        """Exercise _PyType_LookupValueAndVersion across L1 ways 0..3, MRU
        promotion, uncached misses, and version invalidation."""
        # Create enough distinct types sharing attribute names to populate
        # multiple L1 ways in the same sets and trigger MRU shifts.
        classes = [
            type(f"L1Way{i}", (), {"a": i, "b": i * 2, "c": i * 3})
            for i in range(64)
        ]

        def probe_all(cls_list):
            total = 0
            for c in cls_list:
                total += getattr(c, "a") + getattr(c, "b") + getattr(c, "c")
            return total

        expected = sum(i * 6 for i in range(64))
        for _ in range(40):
            self.assertEqual(probe_all(classes), expected)

        # Mutate a subset of classes to invalidate their cached L1 versions.
        for i in range(0, 64, 7):
            classes[i].a = i + 100
        expected2 = expected + 100 * len(range(0, 64, 7))
        for _ in range(10):
            self.assertEqual(probe_all(classes), expected2)

        # Absent attributes hit uncached/negative L1 entries cleanly.
        for c in classes[:16]:
            self.assertEqual(getattr(c, "definitely_missing_attr", -1), -1)

    def test_member_descr_slots_fast_path_and_after_items(self):
        """Exercise PyMemberDescr (__slots__, tuple+__slots__ _Py_AFTER_ITEMS,
        and C scalar/object member descriptors) in JIT-M attr PIC and
        generic_getattr_value_nonfast_way0."""
        class SlotBase:
            __slots__ = ("a", "b")
            def __init__(self, a, b):
                self.a = a
                self.b = b

        class SlotSub(SlotBase):
            __slots__ = ("c",)
            def __init__(self, a, b, c):
                super().__init__(a, b)
                self.c = c

        class SlotOverride(SlotBase):
            __slots__ = ()
            def __init__(self, b):
                self.b = b
            @property
            def a(self):
                return 999

        class TupleSlot(tuple):
            __slots__ = ("tag", "extra")
            def __new__(cls, items, tag, extra=None):
                self = super().__new__(cls, items)
                self.tag = tag
                if extra is not None:
                    self.extra = extra
                return self

        class TupleSlotSub(TupleSlot):
            __slots__ = ("meta",)
            def __new__(cls, items, tag, extra, meta):
                self = super().__new__(cls, items, tag, extra)
                self.meta = meta
                return self

        def read_a(obj):
            return obj.a

        def read_tag(obj):
            return obj.tag

        def read_extra(obj):
            return obj.extra

        def read_c_members(sl, z):
            return (sl.start, sl.stop, sl.step, z.real, z.imag)

        def make_tuples(n):
            out = []
            for i in range(n):
                out.append((i,))
                out.append((i, i + 1))
                out.append((i, i + 1, i + 2))
                out.append((i, i + 1, i + 2, i + 3))
            return out

        sb = SlotBase(1, 2)
        ss = SlotSub(3, 4, 5)
        so = SlotOverride(6)
        ts0 = TupleSlot((), "t0", 10)
        ts2 = TupleSlot((1, 2), "t2", 20)
        ts4 = TupleSlot((1, 2, 3, 4), "t4")
        tss = TupleSlotSub((7, 8, 9), "sub", 30, "m")

        # Warm up monomorphic, polymorphic, and _Py_AFTER_ITEMS sites
        for _ in range(1500):
            self.assertEqual(read_a(sb), 1)
            self.assertEqual(read_a(ss), 3)
            self.assertEqual(read_a(so), 999)
            self.assertEqual(read_tag(ts0), "t0")
            self.assertEqual(read_tag(ts2), "t2")
            self.assertEqual(read_tag(ts4), "t4")
            self.assertEqual(read_tag(tss), "sub")
            self.assertEqual(read_extra(ts0), 10)
            self.assertEqual(read_extra(ts2), 20)
            self.assertEqual(read_extra(tss), 30)
            self.assertEqual(read_c_members(slice(1, 10, 2), 3 + 4j),
                             (1, 10, 2, 3.0, 4.0))

        # Unset __slots__ (both regular and _Py_AFTER_ITEMS) must raise AttributeError
        unset_base = SlotBase.__new__(SlotBase)
        with self.assertRaises(AttributeError):
            read_a(unset_base)
        with self.assertRaises(AttributeError):
            read_extra(ts4)

        # Mutate _Py_AFTER_ITEMS slot and verify read-back
        ts4.extra = 44
        self.assertEqual(read_extra(ts4), 44)
        self.assertEqual(tuple(ts4), (1, 2, 3, 4))

        # Polymorphic megamorphic __slots__ lookup (hits generic_getattr_value_nonfast_way0)
        slot_classes = [
            type(f"PolySlot{i}", (), {"__slots__": ("v",)})
            for i in range(12)
        ]
        slot_objs = []
        for i, cls in enumerate(slot_classes):
            inst = cls()
            inst.v = i * 10
            slot_objs.append(inst)

        def read_v(o):
            return o.v

        for _ in range(300):
            self.assertEqual([read_v(o) for o in slot_objs],
                             [i * 10 for i in range(12)])

        # Unset slot on megamorphic site
        unset_poly = slot_classes[5]()
        with self.assertRaises(AttributeError):
            read_v(unset_poly)

        # Descriptor shadowing on subclass must invalidate/bypass cleanly
        slot_classes[0].v = property(lambda self: -777)
        self.assertEqual(read_v(slot_objs[0]), -777)

        # Read-only C member descriptor cannot be written
        with self.assertRaises(AttributeError):
            slice(1, 2, 3).start = 9

        # Inline 1..4-tuple freelist allocation bursts (exercises mem.Prefetch on pop)
        for _ in range(150):
            make_tuples(4)
        burst = make_tuples(400)
        self.assertEqual(len(burst), 1600)
        self.assertEqual(burst[-1], (399, 400, 401, 402))
        del burst

    def test_base_slot_pic_polymorphic_subclasses_and_cha_invalidation(self):
        # 12+ subclasses inheriting Base.__slots__ ('x', 'y') -> FB_MEGA
        # exercises GetAttr.BaseSlot and StoreAttr.BaseSlot CHA fast paths.
        class Base:
            __slots__ = ("x", "y")

        # Build 12 clean subclasses (mix of empty slots, extra slots, __dict__,
        # and 3-level grandchildren).
        subs = []
        for i in range(10):
            if i % 3 == 0:
                c = type(f"BaseSlotSub{i}", (Base,), {"__slots__": ()})
            elif i % 3 == 1:
                c = type(f"BaseSlotSub{i}", (Base,), {"__slots__": (f"extra_{i}",)})
            else:
                # Has __dict__: __slots__ data descriptor still wins over __dict__
                c = type(f"BaseSlotSub{i}", (Base,), {})
            subs.append(c)
        # 2 grandchildren (depth 4)
        grand0 = type("BaseSlotGrand0", (subs[0],), {"__slots__": ("g0",)})
        grand1 = type("BaseSlotGrand1", (subs[1],), {"__slots__": ()})
        subs.extend([grand0, grand1])

        objs = []
        for i, cls in enumerate(subs):
            o = cls()
            o.x = i * 10
            o.y = i + 100
            if hasattr(o, "__dict__"):
                # Instance __dict__ entry must NEVER shadow __slots__ data descr
                o.__dict__["x"] = "dict_must_not_win"
            objs.append(o)

        def read_x(o):
            return o.x

        def write_x(o, v):
            o.x = v

        # Warm well past Tier-2 JIT compilation across all 12 subclasses
        for r in range(600):
            for i, o in enumerate(objs):
                self.assertEqual(read_x(o), i * 10 + r)
                write_x(o, i * 10 + r + 1)
                self.assertEqual(read_x(o), i * 10 + r + 1)

        # Unset slot on subclass must raise AttributeError
        unset_obj = subs[7]()
        with self.assertRaises(AttributeError):
            read_x(unset_obj)

        # Subclass with __getattr__: returns slot when set, calls __getattr__ when unset
        class WithGetattr(Base):
            __slots__ = ()
            def __getattr__(self, name):
                return f"fallback:{name}"

        wg_set = WithGetattr()
        wg_set.x = "present"
        wg_unset = WithGetattr()
        self.assertEqual(read_x(wg_set), "present")
        self.assertEqual(read_x(wg_unset), "fallback:x")

        # Subclass with __getattribute__ and __setattr__
        set_log = []
        class WithCustomHooks(Base):
            __slots__ = ()
            def __getattribute__(self, name):
                if name == "x":
                    return "custom_getattribute"
                return super().__getattribute__(name)
            def __setattr__(self, name, value):
                set_log.append((name, value))
                super().__setattr__(name, value)

        wch = WithCustomHooks()
        write_x(wch, 1234)
        self.assertEqual(set_log, [("x", 1234)])
        self.assertEqual(read_x(wch), "custom_getattribute")

        # Multiple-inheritance mixin before Base (tp_mro_in_primary == 0):
        # Mixin.x MUST shadow Base.x
        class Mixin:
            x = "from_mixin"

        class MISub(Mixin, Base):
            __slots__ = ()

        mi = MISub()
        self.assertEqual(read_x(mi), "from_mixin")

        # Creating a NEW subclass with a static shadow AFTER JIT compilation
        # must immediately invalidate BaseSlot guards on Base!
        class StaticShadowSub(Base):
            __slots__ = ()
            x = "static_shadow"

        self.assertEqual(read_x(StaticShadowSub()), "static_shadow")
        # Duplicate __slots__ = ('x',) allocates a distinct slot at a new offset
        class DupSlotSub(Base):
            __slots__ = ("x",)

        ds = DupSlotSub()
        Base.x.__set__(ds, "base_slot_val")
        DupSlotSub.x.__set__(ds, "sub_slot_val")
        self.assertEqual(read_x(ds), "sub_slot_val")
        write_x(ds, "sub_slot_v2")
        self.assertEqual(DupSlotSub.x.__get__(ds), "sub_slot_v2")
        self.assertEqual(Base.x.__get__(ds), "base_slot_val")

        # Dynamic shadowing on an already-warmed clean Base2 hierarchy:
        class Base2:
            __slots__ = ("x",)

        b2_subs = [type(f"B2Sub{i}", (Base2,), {"__slots__": ()}) for i in range(8)]
        b2_objs = []
        for i, cls in enumerate(b2_subs):
            o = cls()
            o.x = i
            b2_objs.append(o)

        def read_x2(o):
            return o.x

        def write_x2(o, v):
            o.x = v

        for _ in range(600):
            for i, o in enumerate(b2_objs):
                self.assertEqual(read_x2(o), i)
                write_x2(o, i)

        # Dynamically shadow with a property, then a plain class attr, then delete & re-add
        prop_writes = []
        b2_subs[2].x = property(
            lambda self: "dyn_prop",
            lambda self, v: prop_writes.append(v),
        )
        self.assertEqual(read_x2(b2_objs[2]), "dyn_prop")
        write_x2(b2_objs[2], "pw1")
        self.assertEqual(prop_writes, ["pw1"])
        # Other siblings stay unaffected
        self.assertEqual(read_x2(b2_objs[3]), 3)

        b2_subs[4].x = 4242
        self.assertEqual(read_x2(b2_objs[4]), 4242)
        del b2_subs[4].x
        self.assertEqual(read_x2(b2_objs[4]), 4)
        b2_subs[4].x = 9999
        self.assertEqual(read_x2(b2_objs[4]), 9999)

        # Lifetime / GC safety: compile BaseSlot against an ephemeral Base3,
        # destroy Base3 + subclasses, allocate unrelated types, and call again.
        def read_ephem(o):
            return o.x

        def make_and_warm():
            class EphemBase:
                __slots__ = ("x",)
            ephem_subs = [
                type(f"EphemSub{i}", (EphemBase,), {"__slots__": ()})
                for i in range(6)
            ]
            ephem_objs = []
            for i, c in enumerate(ephem_subs):
                inst = c()
                inst.x = i
                ephem_objs.append(inst)
            for _ in range(600):
                for i, inst in enumerate(ephem_objs):
                    self.assertEqual(read_ephem(inst), i)

        make_and_warm()
        gc.collect()

        class Unrelated:
            __slots__ = ("x",)
        u = Unrelated()
        u.x = "still_safe"
        self.assertEqual(read_ephem(u), "still_safe")

    def test_function_call_meta_and_code_reassignment(self):
        # Exercises _PyEval_VectorValue CL0 func_call_meta fast path (0..4 args),
        # defaults slow path, varargs/kwonly, and dynamic f.__code__ mutation.
        def f0():
            return 10

        def f1(a):
            return a + 1

        def f2(a, b=5):
            return a + b

        def f4(a, b, c, d):
            return a + b + c + d

        def f5(a, b, c, d, e):
            return a + b + c + d + e

        def f_kw(*, k=7):
            return k

        def f_var(*args):
            return len(args)

        # Call via C vectorcall (map / sorted / operator-like C callers hit _PyEval_VectorValue)
        for _ in range(300):
            self.assertEqual(f0(), 10)
            self.assertEqual(list(map(f1, [1, 2, 3])), [2, 3, 4])
            self.assertEqual(list(map(f2, [1, 2])), [6, 7])
            self.assertEqual(list(map(f2, [1, 2], [10, 20])), [11, 22])
            self.assertEqual(f4(1, 2, 3, 4), 10)
            self.assertEqual(f5(1, 2, 3, 4, 5), 15)
            self.assertEqual(f_kw(), 7)
            self.assertEqual(f_kw(k=9), 9)
            self.assertEqual(f_var(1, 2, 3), 3)

        # Reassign __code__ dynamically: func_call_meta must update immediately!
        def target_1(x):
            return x * 2

        def target_2(x, y):
            return x * 10 + y

        def target_var(*xs):
            return sum(xs)

        def target_kw(x, *, scale=3):
            return x * scale

        def mut(x):
            return x + 100

        for _ in range(200):
            self.assertEqual(list(map(mut, [1, 2])), [101, 102])

        mut.__code__ = target_2.__code__
        with self.assertRaises(TypeError):
            list(map(mut, [1]))
        self.assertEqual(list(map(mut, [1, 2], [3, 4])), [13, 24])

        mut.__code__ = target_var.__code__
        self.assertEqual(list(map(mut, [5, 6])), [5, 6])
        self.assertEqual(mut(1, 2, 3, 4), 10)

        mut.__code__ = target_kw.__code__
        with self.assertRaises(TypeError):
            mut(4)
        self.assertEqual(mut(4, scale=5), 20)
        mut.__kwdefaults__ = {"scale": 3}
        self.assertEqual(mut(4), 12)
        mut.__kwdefaults__ = None

        mut.__code__ = target_1.__code__
        self.assertEqual(list(map(mut, [3, 4])), [6, 8])

    def test_mega_attr_pic_and_l1_nondata_and_gen_inline(self):
        # 1. Megamorphic GetAttr mixing __getattr__-hooked types with plain types
        class WithGetattrA:
            def __init__(self, x):
                self.x = x
            def __getattr__(self, name):
                return f"A:{name}"

        class WithGetattrB:
            def __init__(self, x):
                self.x = x
            def __getattr__(self, name):
                return f"B:{name}"

        class Plain1:
            def __init__(self, x):
                self.x = x

        class Plain2:
            def __init__(self, x):
                self.x = x

        class Plain3:
            def __init__(self, x):
                self.x = x

        class Plain4:
            def __init__(self, x):
                self.x = x

        def read_x(obj):
            return obj.x

        def read_y(obj):
            return obj.y

        objs = [
            WithGetattrA(1), WithGetattrB(2),
            Plain1(3), Plain2(4), Plain3(5), Plain4(6),
        ]
        # Make read_x megamorphic (> FB_POLY_SIZE) while hot on __getattr__ types.
        for _ in range(250):
            self.assertEqual([read_x(o) for o in objs], [1, 2, 3, 4, 5, 6])
        # Verify __getattr__ still fires when attribute is deleted on instance.
        del objs[0].x
        self.assertEqual(read_x(objs[0]), "A:x")
        objs[0].x = 11
        self.assertEqual(read_x(objs[0]), 11)

        # 2. General-basicsize inline slots (0x20..0x3F) in megamorphic GetAttr & SetAttr
        class SlottedBase:
            __slots__ = ("s0", "s1")
            def __init__(self):
                self.s0 = 100
                self.s1 = 200

        sub_classes = []
        for idx in range(6):
            ns = {}
            cls = type(f"GenSub{idx}", (SlottedBase,), ns)
            sub_classes.append(cls)

        gen_objs = []
        for idx, cls in enumerate(sub_classes):
            o = cls()
            o.val = idx * 10
            gen_objs.append(o)

        def get_val(o):
            return o.val

        def set_val(o, v):
            o.val = v

        for _ in range(250):
            for idx, o in enumerate(gen_objs):
                set_val(o, idx * 10 + 1)
                self.assertEqual(get_val(o), idx * 10 + 1)

        # Materialize __dict__ on one general-basicsize instance and verify SetAttr/GetAttr
        gen_objs[2].__dict__["extra"] = 99
        set_val(gen_objs[2], 777)
        self.assertEqual(get_val(gen_objs[2]), 777)

        # 3. Non-data descriptor shadowing (0x40..0x7F) in megamorphic GetAttr & GetMethod
        meth_classes = []
        for idx in range(6):
            def make_fn(k):
                def fn(self):
                    return k * 100
                return fn
            cls = type(f"MethCls{idx}", (), {"tag": idx, "fn": make_fn(idx)})
            meth_classes.append(cls)

        unshadowed = [cls() for cls in meth_classes]
        shadowed = []
        for idx, cls in enumerate(meth_classes):
            o = cls()
            o.fn = (lambda k=idx: k * 100 + 7)
            shadowed.append(o)

        def get_fn(o):
            return o.fn

        def call_fn(o):
            return o.fn()

        for _ in range(250):
            for idx in range(6):
                self.assertEqual(get_fn(unshadowed[idx])(), idx * 100)
                self.assertEqual(get_fn(shadowed[idx])(), idx * 100 + 7)
                self.assertEqual(call_fn(unshadowed[idx]), idx * 100)
                self.assertEqual(call_fn(shadowed[idx]), idx * 100 + 7)

        # Unshadow an instance and verify bound class method is restored immediately.
        del shadowed[3].fn
        self.assertEqual(call_fn(shadowed[3]), 300)
        self.assertEqual(get_fn(shadowed[3])(), 300)
        # Re-shadow with a non-callable value for GetAttr.
        shadowed[3].fn = 4242
        self.assertEqual(get_fn(shadowed[3]), 4242)

    def test_getattr_hook_generic_fastpath(self):
        """__getattr__-hooked heap types with default object.__getattribute__
        specialize inline for present attributes (both inline-values and
        materialized managed-dict instances like BaseModel) while preserving
        __getattr__ fallback on missing attributes and dynamic __getattribute__
        overrides."""
        class HookedBase:
            def __getattr__(self, name):
                if name == "fallback_val":
                    return 999
                raise AttributeError(name)

        class HookedMaterialized(HookedBase):
            def __init__(self, x, y):
                # Materialize __dict__ directly (leaving inline values invalid)
                object.__setattr__(self, "__dict__", {"x": x, "y": y})

        # 1. Monomorphic materialized __dict__ + __getattr__ hook
        hm = HookedMaterialized(42, 3.5)

        def read_mono(o):
            return o.x

        def read_missing(o):
            return o.fallback_val

        for _ in range(400):
            self.assertEqual(read_mono(hm), 42)
            self.assertEqual(read_missing(hm), 999)

        hm.x = 123
        self.assertEqual(read_mono(hm), 123)
        del hm.x
        with self.assertRaises(AttributeError):
            read_mono(hm)
        hm.x = 77
        self.assertEqual(read_mono(hm), 77)

        # 2. Polymorphic and megamorphic __getattr__-hooked subclasses
        subs = [type(f"HookSub{i}", (HookedMaterialized,), {}) for i in range(6)]
        objs = [cls(i * 10, float(i)) for i, cls in enumerate(subs)]

        def read_mega(o):
            return o.x

        for _ in range(300):
            for i, o in enumerate(objs):
                self.assertEqual(read_mega(o), i * 10)

        # Missing attribute on one subclass must invoke __getattr__
        del objs[2].x
        subs[2].__getattr__ = lambda self, name: f"hook:{name}"
        self.assertEqual(read_mega(objs[2]), "hook:x")
        self.assertEqual(read_mega(objs[3]), 30)

        # Dynamically installing __getattribute__ must invalidate _Py_TPATTR_GENERIC_GETATTRO
        subs[4].__getattribute__ = lambda self, name: "intercepted"
        self.assertEqual(read_mega(objs[4]), "intercepted")
        del subs[4].__getattribute__
        self.assertEqual(read_mega(objs[4]), 40)

    def test_c_extension_member_descriptors(self):
        """C-extension PyMemberDef scalar and pointer-object descriptors
        (Py_T_DOUBLE, Py_T_PYSSIZET, Py_T_INT, Py_T_BOOL, _Py_T_OBJECT,
        Py_T_OBJECT_EX) lower inline with exact boxing/NaN/big-int/NULL semantics."""
        import math

        # complex.real / complex.imag (Py_T_DOUBLE)
        def read_real(z):
            return z.real

        def read_imag(z):
            return z.imag

        zs = [complex(i * 0.5, -i * 0.25) for i in range(4)]
        for _ in range(300):
            for i, z in enumerate(zs):
                self.assertEqual(read_real(z), i * 0.5)
                self.assertEqual(read_imag(z), -i * 0.25)
        nan_z = complex(float("nan"), float("inf"))
        self.assertTrue(math.isnan(read_real(nan_z)))
        self.assertTrue(math.isinf(read_imag(nan_z)))

        # slice.start / stop / step (Py_T_OBJECT_EX / _Py_T_OBJECT)
        def read_start(obj):
            return obj.start

        s_int = slice(7, 20, 2)
        s_big = slice(1 << 80, 20, 1)
        s_flt = slice(1.5, 2.5, 0.5)
        s_nan = slice(float("nan"), 1, 1)
        s_str = slice("abc", None, None)
        s_none = slice(None, 5, 1)

        for _ in range(300):
            self.assertEqual(read_start(s_int), 7)
        self.assertEqual(read_start(s_big), 1 << 80)
        self.assertEqual(read_start(s_flt), 1.5)
        self.assertTrue(math.isnan(read_start(s_nan)))
        self.assertEqual(read_start(s_str), "abc")
        self.assertIsNone(read_start(s_none))

        # Polymorphic C-extension + Python object mix on `.start` (slice + range + custom)
        class CustomStart:
            def __init__(self, start):
                self.start = start

        mixed = [slice(11, 20, 1), range(22, 30, 1), CustomStart(33)]

        def read_poly_start(o):
            return o.start

        for _ in range(300):
            self.assertEqual(read_poly_start(mixed[0]), 11)
            self.assertEqual(read_poly_start(mixed[1]), 22)
            self.assertEqual(read_poly_start(mixed[2]), 33)

        # Py_T_PYSSIZET / Py_T_BOOL / Py_T_INT on builtin C objects (e.g. BaseException / memoryview / type)
        def read_basicsize(t):
            return t.__basicsize__

        types_list = [int, float, str, list, dict, tuple]
        for _ in range(300):
            for t in types_list:
                self.assertGreater(read_basicsize(t), 0)

    def test_scalar_member_descr_baseslot_and_l1(self):
        """Unified MJMemberDesc emits scalar PyMemberDef fast paths across
        BaseSlot (megamorphic complex subclasses) and L1 (megamorphic mix)."""
        import math

        # 8 subclasses of complex inheriting Py_T_DOUBLE real/imag PyMemberDef
        complex_subs = [type(f"CSub{i}", (complex,), {}) for i in range(8)]
        objs = [cls(i + 0.5, -(i + 0.25)) for i, cls in enumerate(complex_subs)]

        def read_real(z):
            return z.real

        def read_imag(z):
            return z.imag

        for _ in range(400):
            for i, z in enumerate(objs):
                self.assertEqual(read_real(z), i + 0.5)
                self.assertEqual(read_imag(z), -(i + 0.25))

        # NaN / Inf round-trip accurately
        nan_sub = complex_subs[3](float("nan"), float("inf"))
        self.assertTrue(math.isnan(read_real(nan_sub)))
        self.assertTrue(math.isinf(read_imag(nan_sub)))

        # Dynamic property override on one subclass invalidates BaseSlot/L1
        complex_subs[2].real = property(lambda self: 999.0)
        try:
            self.assertEqual(read_real(objs[2]), 999.0)
            self.assertEqual(read_real(objs[0]), 0.5)
        finally:
            del complex_subs[2].real
        self.assertEqual(read_real(objs[2]), 2.5)


if __name__ == "__main__":
    unittest.main()
