from test.test_method_jit._support import *

@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitCodeSizeAndLoweringsPart2(unittest.TestCase):

    def test_str_equal_and_getitem_inlined(self):
        # Verify inline short ASCII EqualStrings (Compare.Str + TestBranch.Str)
        # and inline 1-char ASCII GetItem.Str (GetItem.Ascii + UnicodeAsciiChar)
        # across 1-char, empty, constant, dynamic, hashed/unhashed, non-ASCII,
        # negative/out-of-bounds indices, and str subclasses.
        out = run_m8("""
            import _testinternalcapi as capi

            class SubStr(str):
                pass

            def eq_const(s):
                a = (s == "x")
                b = (s != "x")
                c = 1 if s == "SELECT" else 0
                d = 1 if s != "" else 0
                return (a, b, c, d)

            def eq_dyn(a, b):
                r1 = (a == b)
                r2 = (a != b)
                r3 = 1 if a == b else 0
                r4 = 1 if a != b else 0
                return (r1, r2, r3, r4)

            def char_at(s, i):
                return s[i]

            capi.set_jit_warmup(16)
            for _ in range(40):
                assert eq_const("x") == (True, False, 0, 1)
                assert eq_const("y") == (False, True, 0, 1)
                assert eq_const("SELECT") == (False, True, 1, 1)
                assert eq_const("") == (False, True, 0, 0)
                assert eq_dyn("abc", "abc") == (True, False, 1, 0)
                assert eq_dyn("abc", "abd") == (False, True, 0, 1)
                assert char_at("abcdef", 0) == "a"
                assert char_at("abcdef", 5) == "f"

            for fn in (eq_const, eq_dyn, char_at):
                assert capi.jit_unit(fn.__code__) is not None

            # Dynamic non-interned strings (same & different, hashed & unhashed)
            s_sel = "".join(["SEL", "ECT"])
            s_sel2 = "".join(["SEL", "ECX"])
            assert eq_const(s_sel) == (False, True, 1, 1)
            assert eq_const(s_sel2) == (False, True, 0, 1)
            assert eq_dyn(s_sel, "SELECT") == (True, False, 1, 0)
            assert eq_dyn(s_sel, s_sel2) == (False, True, 0, 1)
            # Hash both and compare again (exercises cached-hash mismatch path)
            hash(s_sel)
            hash(s_sel2)
            assert eq_dyn(s_sel, s_sel2) == (False, True, 0, 1)
            assert eq_const(s_sel2) == (False, True, 0, 1)
            assert eq_dyn("", "") == (True, False, 1, 0)
            assert eq_dyn("a", "a") == (True, False, 1, 0)
            assert eq_dyn("a", "b") == (False, True, 0, 1)

            # Non-ASCII strings (Latin-1 / UCS-2 / UCS-4)
            u1 = "caf\u00e9"
            u2 = "".join(["caf", "\u00e9"])
            u3 = "caf\u00e8"
            assert eq_dyn(u1, u2) == (True, False, 1, 0)
            assert eq_dyn(u1, u3) == (False, True, 0, 1)
            assert eq_const("\u00e9") == (False, True, 0, 1)
            assert char_at(u1, 0) == "c"
            assert char_at(u1, 3) == "\u00e9"
            assert char_at("\U0001f600a", 1) == "a"
            assert char_at("\U0001f600a", 0) == "\U0001f600"

            # Negative index, out-of-bounds IndexError, and str subclass
            assert char_at("hello", -1) == "o"
            assert char_at("hello", -5) == "h"
            assert char_at(SubStr("xyz"), 1) == "y"
            assert eq_dyn(SubStr("abc"), "abc") == (True, False, 1, 0)
            for bad_idx in (5, -6, 100):
                try:
                    char_at("hello", bad_idx)
                    assert False, f"expected IndexError for {bad_idx}"
                except IndexError:
                    pass
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_getmethod_and_type_getattr_l1_inlined(self):
        # Verify megamorphic (FB_MEGA) GetMethod.Generic L1 probe (DESCR_FUNC,
        # DESCR_METHOD, INST_NO_DICT, INST_NOT_IN_KEYS, instance shadowing,
        # detached dicts, descriptors, class mutation) and Type-object
        # GetAttr.Generic L1 probe (DESCR_NONE/FUNC/METHOD + PyWrapperDescr_Type
        # as in pprint's type(obj).__repr__, plus metaclass data descriptors).
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            # 6 distinct classes to force FB_MEGA (>4 poly slots)
            class M1:
                tag = 1
                def compute(self, x): return x + 1
            class M2:
                tag = 2
                def compute(self, x): return x + 2
            class M3:
                tag = 3
                def compute(self, x): return x + 3
            class M4:
                tag = 4
                def compute(self, x): return x + 4
            class M5:
                __slots__ = ("v",)
                tag = 5
                def __init__(self, v=0): self.v = v
                def compute(self, x): return x + 5 + self.v
            class M6:
                tag = Box(6)
                def compute(self, x): return x + 6

            class MetaOverride(type):
                @property
                def tag(cls):
                    return "meta-prop"

            class WithMeta(metaclass=MetaOverride):
                tag = "class-attr"

            class WithCM:
                @classmethod
                def compute(cls, x):
                    return ("cm", x)

            class WithSM:
                @staticmethod
                def compute(x):
                    return ("sm", x)

            def call_compute(obj, x):
                return obj.compute(x)

            def call_copy(obj):
                return obj.copy()

            def read_repr(tp):
                return tp.__repr__

            def read_tag(tp):
                return tp.tag

            objs = [M1(), M2(), M3(), M4(), M5(10), M6()]
            builtins_copy = [{1: 2}, [1, 2], {1, 2}, bytearray(b"a"), M1(), M2()]
            M1.copy = lambda self: "m1"
            M2.copy = lambda self: "m2"
            types_repr = [dict, list, tuple, set, int, str, M1]
            types_tag = [M1, M2, M3, M4, M5, M6]

            capi.set_jit_warmup(64)
            for _ in range(30):
                for o in objs:
                    assert call_compute(o, 10) > 10
                for b in builtins_copy[:4]:
                    assert call_copy(b) == b
                assert call_copy(builtins_copy[4]) == "m1"
                assert call_copy(builtins_copy[5]) == "m2"
                for tp in types_repr:
                    assert read_repr(tp) is tp.__repr__
                for tp in types_tag:
                    assert read_tag(tp) is tp.tag

            for fn in (call_compute, call_copy, read_repr, read_tag):
                assert capi.jit_unit(fn.__code__) is not None

            # Instance shadowing + detached dict on INST_NOT_IN_KEYS
            m1_shadow = M1()
            m1_shadow.compute = lambda x: x * 100
            assert call_compute(m1_shadow, 3) == 300
            m2_det = M2()
            d = m2_det.__dict__
            d["compute"] = lambda x: x * 200
            assert call_compute(m2_det, 4) == 800

            # classmethod / staticmethod / missing method fallback
            assert call_compute(WithCM(), 7) == ("cm", 7)
            assert call_compute(WithSM(), 7) == ("sm", 7)
            try:
                call_compute(object(), 1)
                assert False, "expected AttributeError"
            except AttributeError:
                pass

            # Type getattr edge cases: metaclass data descriptor, classmethod,
            # missing attr, and dynamic class mutation invalidating L1 version.
            assert read_tag(WithMeta) == "meta-prop"
            class CustomRepr:
                def __repr__(self): return "custom"
            assert read_repr(CustomRepr) is CustomRepr.__repr__
            M3.tag = 333
            assert read_tag(M3) == 333
            M3.compute = lambda self, x: x + 300
            assert call_compute(M3(), 5) == 305
            try:
                read_tag(object)
                assert False, "expected AttributeError"
            except AttributeError:
                pass

            # Exact refcount balance on both GetMethod and Type GetAttr
            b = Box(99)
            ref = weakref.ref(b)
            M6.tag = b
            del b
            got = read_tag(M6)
            assert got.v == 99
            del got
            M6.tag = 0
            gc.collect()
            assert ref() is None

            inst = M1()
            iref = weakref.ref(inst)
            assert call_compute(inst, 1) == 2
            del inst
            gc.collect()
            assert iref() is None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_pea_temp_tuple_sinking_and_cold_materialization(self):
        # Verify Partial Escape Analysis (PEA) temp-tuple sinking across
        # inlined callees, constant tuple indexing, heap object refcounts,
        # and cold guard-miss materialization (finalizer drain exit).
        import gc, sys, weakref
        import _testinternalcapi as capi

        log = []

        class Box:
            def __init__(self, v):
                self.v = v

        class Finalizer:
            def __del__(self):
                log.append("del")

        def pair_arith(a, b):
            return (a + 1, b + 2)

        def call_unpack_loop(n):
            s = 0
            for i in range(n):
                a, b = pair_arith(i, i * 2)
                s += a + b
            return s

        def tuple_index_temp(a, b):
            return (a + 1, b + 2)[0] + (a + 3, b + 4)[1]

        def pair_with_tmp(x, y, obj):
            tmp = obj
            return (x, y)

        def caller_with_del(x, y, obj):
            a, b = pair_with_tmp(x, y, obj)
            return (a, b)

        b1, b2 = Box(10), Box(20)
        for _ in range(50):
            self.assertEqual(call_unpack_loop(5), 45)
            self.assertEqual(tuple_index_temp(3, 4), 12)
            self.assertEqual(caller_with_del(b1, b2, 0), (b1, b2))

        for fn in (call_unpack_loop, tuple_index_temp, caller_with_del):
            self.assertTrue(capi.jit_compile(fn.__code__))

        self.assertEqual(call_unpack_loop(5), 45)
        self.assertEqual(call_unpack_loop(0), 0)
        self.assertEqual(tuple_index_temp(3, 4), 12)
        self.assertEqual(tuple_index_temp(1.5, 2.5), 9.0)

        rc1, rc2 = sys.getrefcount(b1), sys.getrefcount(b2)
        self.assertEqual(caller_with_del(b1, b2, 0), (b1, b2))
        self.assertEqual(log, [])
        # Trigger cold guard-miss tuple materialization via pending __del__.
        self.assertEqual(caller_with_del(b1, b2, Finalizer()), (b1, b2))
        self.assertEqual(log, ["del"])
        self.assertEqual((sys.getrefcount(b1), sys.getrefcount(b2)), (rc1, rc2))

        w1, w2 = weakref.ref(b1), weakref.ref(b2)
        del b1, b2
        gc.collect()
        self.assertIsNone(w1())
        self.assertIsNone(w2())

        # Also verify PEA actually fires (pea_tuples >= 1) in method summary.
        res = script_helper.assert_python_ok(
            "-c",
            textwrap.dedent("""
                import _testinternalcapi as capi
                def pair(a, b):
                    return (a + 1, b + 2)
                def call_unpack(n):
                    s = 0
                    for i in range(n):
                        a, b = pair(i, i * 2)
                        s += a + b
                    return s
                def idx_temp(a, b):
                    return (a + 1, b + 2)[0] + (a + 3, b + 4)[1]
                for _ in range(50):
                    assert call_unpack(5) == 45
                    assert idx_temp(3, 4) == 12
                assert capi.jit_compile(call_unpack.__code__)
                assert capi.jit_compile(idx_temp.__code__)
                assert call_unpack(5) == 45
                assert idx_temp(3, 4) == 12
            """),
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="summary",
        )
        lines = (res.out.decode() + res.err.decode()).splitlines()
        call_lines = [l for l in lines if "call_unpack" in l]
        idx_lines = [l for l in lines if "idx_temp" in l]
        self.assertTrue(any("pea_tuples=1" in l for l in call_lines), lines)
        self.assertTrue(any("pea_tuples=2" in l for l in idx_lines), lines)

    def test_inlined_callee_special_fast_paths(self):
        # Verify unified method_special.c fast paths fire inside Mode-1 inlined
        # callees without materializing vframes, and cold fallbacks rejoin inline.
        out = run_m8("""
            import _testinternalcapi as capi

            class A: pass
            class B: pass
            class C: pass
            class D: pass
            class SubD(D): pass

            def callee(s, i, target, d, out, seen, obj):
                ch = s[i]
                same = (ch == target)
                v = d[ch] if ch in d else 0
                if same:
                    out.append(v)
                in_seen = ch in seen
                is_ok = isinstance(obj, (A, B, C, D))
                return v + (1 if in_seen else 0) + (10 if is_ok else 0)

            def driver(s, target, d, seen, obj):
                out = []
                total = 0
                for i in range(len(s)):
                    total += callee(s, i, target, d, out, seen, obj)
                return total, out

            d = {"a": 3, "b": 5, "c": 7}
            seen = {"a", "c"}
            a_obj = A()
            capi.set_jit_warmup(32)
            for _ in range(80):
                t, out = driver("abcba", "a", d, seen, a_obj)
                assert t == (3+1+10) + (5+10) + (7+1+10) + (5+10) + (3+1+10)
                assert out == [3, 3]
            assert capi.jit_unit(driver.__code__) is not None

            # Exercise cold fallbacks inside the inlined callee: non-ASCII str,
            # missing dict/set keys, subclass and non-matching isinstance.
            t2, out2 = driver("a\\u00e9z", "\\u00e9", {"a": 1, "\\u00e9": 2}, {"a"}, SubD())
            assert t2 == (1+1+10) + (2+10) + (0+10)
            assert out2 == [2]
            t3, out3 = driver("ab", "b", d, seen, 123)
            assert t3 == (3+1) + 5
            assert out3 == [5]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dict_int51_ptr_store_and_isinstance4(self):
        # Verify inline int51/ptr dict Probe-0 (small & wide dk_indices),
        # SetItem.Dict update-existing (with refcount balance and dict watchers),
        # and constant 4-tuple isinstance.
        out = run_m8("""
            import gc, weakref, _testcapi, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            class T1: pass
            class T2: pass
            class T3: pass
            class T4: pass
            class SubT4(T4): pass

            def dict_ops_int(d, keys):
                s = 0
                for k in keys:
                    if k in d:
                        v = d[k]
                        d[k] = v + 1
                        s += v
                return s

            def dict_ops_str_update(d, val):
                d["k1"] = val
                d["k2"] = val
                return d["k1"]

            def dict_ops_ptr(d, k):
                return (k in d, d[k] if k in d else -1)

            def check4(x):
                return isinstance(x, (T1, T2, T3, T4))

            capi.set_jit_warmup(32)

            # Small int51 dict (log2 < 8), including -1 (hash -2) and 1
            small_d = {-1: 10, 0: 20, 1: 30, 42: 40}
            keys_small = [-1, 0, 1, 42, 99]
            for _ in range(80):
                dict_ops_int(small_d, keys_small)
            assert small_d[-1] == 90 and small_d[42] == 120

            # Wide int51 dict (log2 >= 8, 2-byte dk_indices)
            wide_d = {i: i for i in range(400)}
            keys_wide = [0, 1, 150, 399, 500]
            for _ in range(80):
                dict_ops_int(wide_d, keys_wide)
            assert wide_d[0] == 80 and wide_d[399] == 479

            # Bool/float equality edge cases with int keys
            assert dict_ops_int(small_d, [True, 0.0, 10**30]) > 0

            # Pointer-hashed object keys (types)
            ptr_d = {int: 1, str: 2, list: 3, T1: 4}
            for _ in range(80):
                assert dict_ops_ptr(ptr_d, int) == (True, 1)
                assert dict_ops_ptr(ptr_d, T1) == (True, 4)
                assert dict_ops_ptr(ptr_d, tuple) == (False, -1)

            # Str SetItem.Dict update-existing: refcount parity + weakref
            sd = {"k1": Box(1), "k2": Box(2)}
            for i in range(80):
                dict_ops_str_update(sd, i)
            b = Box(77)
            ref = weakref.ref(b)
            dict_ops_str_update(sd, b)
            del b
            dict_ops_str_update(sd, 0)
            gc.collect()
            assert ref() is None

            # Watched dict MUST fall back to C so PyDict_Watch sees modifications
            wid = _testcapi.add_dict_watcher(0)
            try:
                _testcapi.watch_dict(wid, sd)
                _testcapi.get_dict_watcher_events()
                dict_ops_str_update(sd, 123)
                ev = _testcapi.get_dict_watcher_events()
                assert ev == ["mod:k1:123", "mod:k2:123"], ev
                _testcapi.unwatch_dict(wid, sd)
            finally:
                _testcapi.clear_dict_watcher(wid)

            # Constant 4-tuple isinstance
            objs = [T1(), T2(), T3(), T4(), SubT4(), object(), 42]
            for _ in range(80):
                res = [check4(o) for o in objs]
                assert res == [True, True, True, True, True, False, False]

            for fn in (dict_ops_int, dict_ops_str_update, dict_ops_ptr, check4):
                assert capi.jit_unit(fn.__code__) is not None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_freelist_inline_tuple_list_alloc(self):
        # Verify r12-direct tstate->freelists inline pop for Build.Tuple (n=0..4),
        # TupleTrack no-counted-refs fast path, enumerate, and Build.List (n=0..4).
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Node:
                def __init__(self, v):
                    self.v = v

            def make_tuples(a, b, c):
                t0 = ()
                t1 = (a,)
                t2 = (a, b)
                t3 = (a, b, c)
                t4 = (a, b, c, 99)
                return t0, t1, t2, t3, t4

            def make_lists(a, b, c, d):
                l0 = []
                l1 = [a]
                l2 = [a, b]
                l3 = [a, b, c]
                l4 = [a, b, c, d]
                l5 = [a, b, c, d, 5]
                return l0, l1, l2, l3, l4, l5

            def enum_sum(xs):
                total = 0
                for i, v in enumerate(xs):
                    total += i + v
                return total

            capi.set_jit_warmup(32)
            # Warmup populates freelists and compiles all three functions
            for i in range(100):
                t0, t1, t2, t3, t4 = make_tuples(i, i + 1, None)
                assert t0 == () and t1 == (i,) and t2 == (i, i + 1)
                assert t3 == (i, i + 1, None) and t4 == (i, i + 1, None, 99)
                l0, l1, l2, l3, l4, l5 = make_lists(i, i + 1, i + 2, i + 3)
                assert len(l0) == 0 and len(l4) == 4 and len(l5) == 5
                assert enum_sum([10, 20, 30, 40]) == 106

            for fn in (make_tuples, make_lists, enum_sum):
                assert capi.jit_unit(fn.__code__) is not None

            # Verify GC tracking invariants on inline-allocated tuples & lists
            t0, t1, t2, t3, t4 = make_tuples(1, 2, True)
            assert not gc.is_tracked(t0)
            assert not gc.is_tracked(t2)
            assert not gc.is_tracked(t3)

            # Mortal non-GC string inside 2/3-tuple: falls back to TupleTrack, untracked
            s = ("dyn_" + str(12345))
            _, _, ts2, ts3, _ = make_tuples(s, 7, None)
            assert not gc.is_tracked(ts2) and not gc.is_tracked(ts3)
            assert ts2 == (s, 7) and ts3 == (s, 7, None)

            # GC object inside 2/3-tuple: falls back to TupleTrack, MUST be tracked
            n = Node(55)
            nref = weakref.ref(n)
            _, _, tg2, tg3, tg4 = make_tuples(n, 7, None)
            assert gc.is_tracked(tg2) and gc.is_tracked(tg3) and gc.is_tracked(tg4)
            del n, tg2, tg3, tg4, _
            gc.collect()
            assert nref() is None

            # Empty embedded list (n=0) starts untracked and re-tracks on GC append;
            # non-empty embedded lists (n=1..4) with GC items are tracked and resize past 4.
            n2 = Node(88)
            nref2 = weakref.ref(n2)
            l0, l1, l2, l3, l4, l5 = make_lists(n2, 2, 3, 4)
            assert not gc.is_tracked(l0)
            l0.append(n2)
            assert gc.is_tracked(l0)
            for lst in (l1, l2, l3, l4, l5):
                assert gc.is_tracked(lst)
            l4.extend([10, 20, 30])
            assert len(l4) == 7 and l4[0] is n2
            del n2, l0, l1, l2, l3, l4, l5, lst
            gc.collect()
            assert nref2() is None

            # Empty freelist miss path (gc.collect clears freelists!)
            kept_t = [make_tuples(i, i + 1, i + 2) for i in range(60)]
            kept_l = [make_lists(i, i + 1, i + 2, i + 3) for i in range(100)]
            assert len(kept_t) == 60 and len(kept_l) == 100
            del kept_t, kept_l
            gc.collect()
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_post_pea_tuple_track_with_trailing_guard(self):
        # Regression test for Iter 5 sqlglot/chaos compile failure:
        # lower_post_pea_tuple_track splits a block with trailing guards and
        # must keep b->nguards == b->ir->nsnaps so subsequent guards compile.
        out = run_m8("""
            import _testinternalcapi as capi

            class Box:
                def __init__(self, x):
                    self.x = x

            def build_pair_then_guard(box, a, b):
                pair = (a, b)
                # Guarded attribute load in same EBB after TupleTrack
                v = box.x
                return pair, v

            box = Box(7)
            for i in range(25000):
                p, v = build_pair_then_guard(box, i, i + 1)
                assert p == (i, i + 1) and v == 7
            u = capi.jit_unit(build_pair_then_guard.__code__)
            assert u is not None and u["published"], u
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_int51_dict_probe1_collision_and_soundness(self):
        # Regression test for Iter 5 deepcopy_memo int51 probe-1 collision path
        # (16B-aligned pointer ids collide at slot 0 on probe-0, hit/miss at probe-1)
        # plus soundness with float/bool/custom-eq equal-hash keys at slot 0.
        out = run_m8("""
            import _testinternalcapi as capi

            def lookup_memo(memo, k):
                if k in memo:
                    return memo[k]
                return -1

            # 16-byte aligned int51 keys all hash to slot 0 (k & 7 == 0)
            k0, k1, k2 = 0x40000010, 0x40000020, 0x40000040
            k_miss = 0x40000060
            memo = {k0: 100, k1: 200, k2: 300}
            for _ in range(6000):
                assert lookup_memo(memo, k0) == 100
                assert lookup_memo(memo, k1) == 200
                assert lookup_memo(memo, k2) == 300
                assert lookup_memo(memo, k_miss) == -1
                assert lookup_memo(memo, -1) == -1

            # Soundness: float 1.0 at probe-0 has same hash as int 1
            fdict = {1.0: "float_one", 9: "nine"}
            assert lookup_memo(fdict, 1) == "float_one"
            assert lookup_memo(fdict, 9) == "nine"
            assert lookup_memo(fdict, 17) == -1

            # Soundness: custom __eq__ with colliding hash
            class EqOne:
                def __hash__(self):
                    return 1
                def __eq__(self, other):
                    return other == 1
            cdict = {EqOne(): "custom_one", 9: "nine"}
            assert lookup_memo(cdict, 1) == "custom_one"
            assert lookup_memo(cdict, 9) == "nine"

            # Negative int51 colliding keys (verify SAR vs SHR soundness)
            ndict = {-8: "m8", -16: "m16", -24: "m24", -2: "m2"}
            assert lookup_memo(ndict, -8) == "m8"
            assert lookup_memo(ndict, -16) == "m16"
            assert lookup_memo(ndict, -24) == "m24"
            assert lookup_memo(ndict, -2) == "m2"
            assert lookup_memo(ndict, -32) == -1

            # Wide 2-byte index dict (dk_log2_size >= 8) with colliding keys
            wdict = {i * 256: i for i in range(180)}
            assert lookup_memo(wdict, 0) == 0
            assert lookup_memo(wdict, 256) == 1
            assert lookup_memo(wdict, 512) == 2
            assert lookup_memo(wdict, 256 * 200) == -1

            u = capi.jit_unit(lookup_memo.__code__)
            assert u is not None and u["published"], u
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_post_close_slot_forwarding_and_finalizer_safety(self):
        # Verify post-own.Close forwarding on leaf locals / temps AND that
        # non-leaf own.Close with a __del__ finalizer stays sound.
        out = run_m8("""
            import gc, sys, weakref, _testinternalcapi as capi

            log = []
            class Finalizer:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    log.append(self.tag)

            def overwrite_leaf_and_reuse(items):
                cur = "init"
                total = 0
                for s in items:
                    cur = s + "!"
                    total += len(cur) + ord(cur[0])
                return total, cur

            def overwrite_finalizer_and_reuse(n):
                x = Finalizer(0)
                acc = 0
                for i in range(1, n + 1):
                    # Overwrites x, triggering Finalizer.__del__ via own.Close
                    x = Finalizer(i)
                    acc += x.tag
                return acc, x.tag

            capi.set_jit_warmup(32)
            words = ["alpha", "beta", "gamma", "delta"]
            for _ in range(80):
                t, last = overwrite_leaf_and_reuse(words)
                assert t == sum(len(w) + 1 + ord(w[0]) for w in words)
                assert last == "delta!"
                log.clear()
                acc, last_tag = overwrite_finalizer_and_reuse(5)
                assert acc == 15 and last_tag == 5
                assert log == [0, 1, 2, 3, 4, 5], log

            # Adversarial __del__ mutating caller's f_locals: non-leaf own.Close
            # must NOT forward the pre-close local value past the finalizer!
            class MutatingFinalizer:
                def __init__(self, new_val):
                    self.new_val = new_val
                def __del__(self):
                    f = sys._getframe(1)
                    if "x" in f.f_locals:
                        f.f_locals["x"] = self.new_val

            def overwrite_with_mutating_del(n):
                x = MutatingFinalizer(999)
                for _ in range(n):
                    x = MutatingFinalizer(777)
                # Overwriting x with 1 invokes MutatingFinalizer.__del__, which
                # replaces local x in f_locals with 777!
                x = 1
                return x

            for _ in range(80):
                assert overwrite_with_mutating_del(2) == 777

            # Verify refcount parity on finalizer object after loop
            log.clear()
            acc, last_tag = overwrite_finalizer_and_reuse(3)
            gc.collect()
            assert acc == 6 and last_tag == 3 and log == [0, 1, 2, 3], log
            assert capi.jit_unit(overwrite_leaf_and_reuse.__code__) is not None
            assert capi.jit_unit(overwrite_finalizer_and_reuse.__code__) is not None
            assert capi.jit_unit(overwrite_with_mutating_del.__code__) is not None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_selective_cold_rejoin_facts_and_hoisted_body_gate(self):
        # Verify selective cold-rejoin preserves unaffected facts while
        # invalidating slots mutated on a cold IC-miss path, and that hoisted
        # body gates divert cleanly on specialization invalidation.
        out = run_m8("""
            import _testinternalcapi as capi

            G = 10
            class Box:
                def __init__(self, v):
                    self.v = v

            def cold_rejoin_and_gate(box, xs):
                # Hot path keeps box.v exact int and G constant; cold path hits
                # float/str addition on x and still must observe exact results.
                base = box.v
                total = 0
                for x in xs:
                    y = x + 1
                    total = total + y + base + G
                return total

            capi.set_jit_warmup(32)
            b = Box(3)
            for _ in range(80):
                assert cold_rejoin_and_gate(b, [1, 2, 3, 4]) == 66

            assert capi.jit_unit(cold_rejoin_and_gate.__code__) is not None

            # Trigger cold IC-miss path (float addition) and rejoin hot loop
            r_float = cold_rejoin_and_gate(b, [1, 2.5, 3])
            assert r_float == (2 + 13) + (3.5 + 13) + (4 + 13), r_float

            # Invalidate global watcher + attribute shape to test gate diversion
            G = 20
            b.extra = 99
            assert cold_rejoin_and_gate(b, [1, 2, 3, 4]) == 106
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_unboxed_foriter_list_tuple_index_edges(self):
        # Verify de-retagged ForIter.List / ForIter.Tuple index across normal
        # completion, early break, mid-loop exception, and list mutation.
        out = run_m8("""
            import _testinternalcapi as capi

            def sum_list(xs, stop_at=-1, fail_at=-1):
                s = 0
                for x in xs:
                    if x == fail_at:
                        raise ValueError("boom")
                    if x == stop_at:
                        break
                    s += x
                return s

            def sum_tuple(ts, stop_at=-1):
                s = 0
                for x in ts:
                    if x == stop_at:
                        break
                    s += x
                return s

            def mutate_during_iter(xs):
                s = 0
                for x in xs:
                    s += x
                    if len(xs) > 3:
                        xs.pop()
                return s

            capi.set_jit_warmup(32)
            data_l = list(range(1, 51))
            data_t = tuple(range(1, 51))
            for _ in range(80):
                assert sum_list(data_l) == 1275
                assert sum_tuple(data_t) == 1275
                assert mutate_during_iter([1, 2, 3, 4, 5, 6]) == 6

            for fn in (sum_list, sum_tuple, mutate_during_iter):
                assert capi.jit_unit(fn.__code__) is not None

            # Edge cases: empty, break, exception, long list (> warmup)
            assert sum_list([]) == 0
            assert sum_tuple(()) == 0
            assert sum_list(data_l, stop_at=10) == 45
            assert sum_tuple(data_t, stop_at=10) == 45
            assert sum_list(list(range(2500))) == 2500 * 2499 // 2
            try:
                sum_list(data_l, fail_at=7)
                assert False, "expected ValueError"
            except ValueError as e:
                assert str(e) == "boom"
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_multi_return_inlining_pea_and_cold_budget(self):
        # Verify multi-return tuple-returning callees (including BranchTruth.Int
        # `if x & 1:`) tail-duplicate into UnpackSequence so PEA sinks each arm
        # (pea_tuples == 2 and pea_tuples == 3), and verify cold error-block
        # pruning allows >128-word callees to inline and raise properly.
        res = script_helper.assert_python_ok(
            "-c",
            textwrap.dedent("""
                import _testinternalcapi as capi

                def pair2(x):
                    if x & 1:
                        return (x + 1, x + 2)
                    return (x + 3, x + 4)

                def pair3(x):
                    r = x % 3
                    if r == 0:
                        return (x, x + 1)
                    if r == 1:
                        return (x + 2, x + 3)
                    return (x + 4, x + 5)

                def caller2(n):
                    s = 0
                    for i in range(n):
                        a, b = pair2(i)
                        s += a + b
                    return s

                def caller3(n):
                    s = 0
                    for i in range(n):
                        a, b = pair3(i)
                        s += a + b
                    return s

                # Callee with >128 raw words due to cold error branches,
                # but a small hot path (< 160 words).
                def checked_add(x, y):
                    if x < 0:
                        a = ("neg_x", x, y, x - 1, y - 1, x - 2, y - 2,
                             x - 3, y - 3, x - 4, y - 4, x - 5, y - 5)
                        b = (a, x * 2, y * 2, x * 3, y * 3, x * 4, y * 4,
                             x * 5, y * 5, x * 6, y * 6, x * 7, y * 7)
                        raise ValueError(b)
                    if y < 0:
                        a = ("neg_y", x, y, x + 1, y + 1, x + 2, y + 2,
                             x + 3, y + 3, x + 4, y + 4, x + 5, y + 5)
                        b = (a, x * 8, y * 8, x * 9, y * 9, x * 10, y * 10,
                             x * 11, y * 11, x * 12, y * 12, x * 13, y * 13)
                        raise ValueError(b)
                    return x + y

                def caller_checked(n):
                    s = 0
                    for i in range(n):
                        s += checked_add(i, 1)
                    return s

                capi.set_jit_warmup(32)
                for _ in range(50):
                    assert caller2(20) == 480
                    assert caller3(20) == 476
                    assert caller_checked(20) == 210
                assert capi.jit_compile(caller2.__code__)
                assert capi.jit_compile(caller3.__code__)
                assert capi.jit_compile(caller_checked.__code__)
                assert caller2(20) == 480
                assert caller3(20) == 476
                assert caller_checked(20) == 210

                # Exercise bigint fallback on BranchTruth.Int inside inlined pair2
                big = (1 << 80) + 1
                a, b = pair2(big)
                assert a == big + 1 and b == big + 2

                # Exercise cold error path on checked_add
                try:
                    checked_add(-1, 5)
                    assert False, "expected ValueError"
                except ValueError:
                    pass
                print("OK")
            """),
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="summary",
        )
        out_lines = res.out.decode().splitlines()
        self.assertEqual(out_lines[-1], "OK")
        err_lines = res.err.decode().splitlines()
        c2_lines = [l for l in err_lines if "caller2 " in l]
        c3_lines = [l for l in err_lines if "caller3 " in l]
        self.assertTrue(any("pea_tuples=2" in l for l in c2_lines), c2_lines)
        self.assertTrue(any("pea_tuples=3" in l for l in c3_lines), c3_lines)

    def test_borrowed_ro_inlined_args_and_poly_init(self):
        # Verify borrowed read-only local arguments across Mode-1 inlined
        # callees (both hot return and cold materialization/exception paths)
        # and 2-arm polymorphic Call.Init inlining.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Token:
                def __init__(self, v):
                    self.v = v

            class P1:
                def __init__(self, a, b):
                    self.x = a + b

            class P2:
                def __init__(self, a, b):
                    self.x = a * 2 + b

            class P3:
                def __init__(self, a, b):
                    self.x = a + b * 3

            def ro_callee(tok, scale, fail):
                if fail:
                    raise RuntimeError(tok.v)
                return tok.v * scale + 1

            def call_ro_driver(tok, n, fail_at=-1):
                s = 0
                for i in range(n):
                    s += ro_callee(tok, 3, i == fail_at)
                return s

            def poly_init_driver(classes, n):
                s = 0
                for i in range(n):
                    cls = classes[i & 1]
                    obj = cls(i, 5)
                    s += obj.x
                return s

            capi.set_jit_warmup(32)
            tok = Token(7)
            for _ in range(80):
                assert call_ro_driver(tok, 10) == 220
                assert poly_init_driver((P1, P2), 10) == sum(
                    (i + 5 if (i & 1) == 0 else i * 2 + 5) for i in range(10)
                )

            assert capi.jit_unit(call_ro_driver.__code__) is not None
            assert capi.jit_unit(poly_init_driver.__code__) is not None

            # Cold exception materialization path MUST dup borrowed arg safely
            t2 = Token(11)
            ref = weakref.ref(t2)
            try:
                call_ro_driver(t2, 10, fail_at=4)
                assert False, "expected RuntimeError"
            except RuntimeError as e:
                assert e.args == (11,)
            del t2
            gc.collect()
            assert ref() is None

            # 3rd class triggers polymorphic miss fallback cleanly
            assert poly_init_driver((P1, P3), 6) == sum(
                (i + 5 if (i & 1) == 0 else i + 15) for i in range(6)
            )
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_math_floor_ceil_and_int_float(self):
        out = run_m8("""
            import math, _testinternalcapi as capi

            class MyFloat(float):
                def __floor__(self):
                    return 777
                def __ceil__(self):
                    return 888
                def __int__(self):
                    return 999

            class MyInt(int):
                def __floor__(self):
                    return 111
                def __ceil__(self):
                    return 222
                def __int__(self):
                    return 333

            class CustomObj:
                def __floor__(self):
                    return -42
                def __ceil__(self):
                    return 42
                def __int__(self):
                    return 123

            def helper_round(x):
                return math.floor(x), math.ceil(x), int(x)

            def driver_floor(x):
                return math.floor(x)

            def driver_ceil(x):
                return math.ceil(x)

            def driver_int(x):
                return int(x)

            def driver_inlined(x):
                return helper_round(x)

            def driver_int_to_double_fold(n):
                s = 0
                for i in range(n):
                    d = i + 0.0
                    s += math.floor(d) + math.ceil(d) + int(d)
                return s

            capi.set_jit_warmup(32)
            for i in range(100):
                x = (i - 50) * 0.37
                assert driver_floor(x) == int(math.floor(x))
                assert driver_ceil(x) == int(math.ceil(x))
                assert driver_int(x) == math.trunc(x)
                assert driver_inlined(x) == (math.floor(x), math.ceil(x), math.trunc(x))
                assert driver_int_to_double_fold(5) == 30

            for fn in (driver_floor, driver_ceil, driver_int, driver_inlined,
                       driver_int_to_double_fold):
                u = capi.jit_unit(fn.__code__)
                assert u is not None and u["published"], f"{fn.__name__} not compiled"

            # Comprehensive edge cases on compiled JIT-M units
            b50 = 1 << 50
            cases = [
                (0.0, 0, 0, 0),
                (-0.0, 0, 0, 0),
                (0.5, 0, 1, 0),
                (-0.5, -1, 0, 0),
                (3.7, 3, 4, 3),
                (-3.7, -4, -3, -3),
                (3.0, 3, 3, 3),
                (-3.0, -3, -3, -3),
                (float(b50 - 1), b50 - 1, b50 - 1, b50 - 1),
                (float(b50) - 0.5, b50 - 1, b50, b50 - 1),
                (float(b50), b50, b50, b50),
                (float(-b50), -b50, -b50, -b50),
                (float(-b50) - 0.5, -b50 - 1, -b50, -b50),
                (float(-b50) - 1.0, -b50 - 1, -b50 - 1, -b50 - 1),
                (1e20, 100000000000000000000, 100000000000000000000, 100000000000000000000),
                (-1e20, -100000000000000000000, -100000000000000000000, -100000000000000000000),
                (42, 42, 42, 42),
                (-42, -42, -42, -42),
                (b50 - 1, b50 - 1, b50 - 1, b50 - 1),
                (-b50, -b50, -b50, -b50),
                (b50 + 5, b50 + 5, b50 + 5, b50 + 5),
                (True, 1, 1, 1),
                (False, 0, 0, 0),
                (MyFloat(2.5), 777, 888, 999),
                (MyInt(5), 111, 222, 333),
                (CustomObj(), -42, 42, 123),
            ]
            for x, wf, wc, wi in cases:
                rf = driver_floor(x)
                rc = driver_ceil(x)
                ri = driver_int(x)
                assert (rf, rc, ri) == (wf, wc, wi), f"mismatch for {x!r}: {(rf, rc, ri)} != {(wf, wc, wi)}"
                assert driver_inlined(x) == (wf, wc, wi)
                if isinstance(x, bool):
                    assert type(rf) is int and type(rc) is int and type(ri) is int

            # NaN and +/-inf must raise the exact Python exceptions
            for bad, exc in ((float("nan"), ValueError),
                             (float("inf"), OverflowError),
                             (float("-inf"), OverflowError)):
                for fn in (driver_floor, driver_ceil, driver_int):
                    try:
                        fn(bad)
                        assert False, f"{fn.__name__}({bad}) did not raise"
                    except exc:
                        pass

            # String arg to int() falls back cleanly
            assert driver_int("12345") == 12345

            # Rebinding callee `int` must bypass the inline guard
            def rebind_int(fn, x):
                return fn(x)
            for _ in range(100):
                assert rebind_int(int, 3.9) == 3
            assert capi.jit_unit(rebind_int.__code__) is not None
            assert rebind_int(float, 3) == 3.0
            assert rebind_int(lambda v: v * 10, 3) == 30
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_str_dict_wide_u16_and_u32_probes(self):
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            def probe_dynamic(d, keys, missing_key, update_val):
                total = 0
                hits = 0
                for k in keys:
                    if k in d:
                        hits += 1
                    total += d[k]
                    total += d.get(k, -1000)
                total += d.get(missing_key, 7)
                if missing_key in d:
                    total += 999999
                d[keys[0]] = update_val
                return total, hits

            def probe_const(d, val):
                h = "k_const" in d
                a = d["k_const"]
                b = d.get("k_const", -1)
                c = d.get("k_never_present", 13)
                d["k_const"] = val
                return h, a, b, c

            capi.set_jit_warmup(32)
            # Warmup on small u8 dict first
            small = {f"s{i}": i for i in range(16)}
            small["k_const"] = 5
            skeys = [f"s{i}" for i in range(8)]
            for _ in range(100):
                probe_dynamic(small, skeys, "nope", 0)
                probe_const(small, 5)
            assert capi.jit_unit(probe_dynamic.__code__) is not None
            assert capi.jit_unit(probe_const.__code__) is not None

            # u16 dict (dk_log2_size >= 8, e.g. 300 entries -> log2=9)
            d16 = {f"u16_{i}": i for i in range(300)}
            d16["k_const"] = 100
            # Delete some keys to introduce DKIX_DUMMY tombstones
            for i in range(0, 100, 3):
                del d16[f"u16_{i}"]
            k16 = [f"u16_{i}" for i in range(1, 300, 3)]
            tot, hits = probe_dynamic(d16, k16, "u16_0", 4242)
            assert hits == len(k16)
            assert tot == 2 * sum(range(1, 300, 3)) + 7
            assert d16[k16[0]] == 4242
            # Non-interned equal string key must fall back cleanly to value eq
            non_interned = "".join(["u", "1", "6", "_", "1"])
            assert non_interned is not k16[0]
            assert probe_dynamic(d16, [non_interned], "u16_0", 5151) == (4242 * 2 + 7, 1)
            assert d16[k16[0]] == 5151
            assert probe_const(d16, 200) == (True, 100, 100, 13)
            assert d16["k_const"] == 200

            # u32 dict (dk_log2_size >= 16, > 43690 entries -> log2=16)
            d32 = {f"u32_{i}": i for i in range(45000)}
            d32["k_const"] = 777
            for i in range(0, 500, 5):
                del d32[f"u32_{i}"]
            k32 = [f"u32_{i}" for i in range(1, 500, 5)] + ["u32_44999"]
            expected_sum = sum(range(1, 500, 5)) + 44999
            tot32, hits32 = probe_dynamic(d32, k32, "u32_0", 9876)
            assert hits32 == len(k32)
            assert tot32 == 2 * expected_sum + 7
            assert d32[k32[0]] == 9876
            assert probe_const(d32, 888) == (True, 777, 777, 13)
            assert d32["k_const"] == 888

            # Refcount / ownership check on u16 & u32 inline store overwrite
            def store_obj(d, k, v):
                d[k] = v
            for _ in range(100):
                store_obj(small, "s0", 0)
            b16, b32 = Box(16), Box(32)
            r16, r32 = weakref.ref(b16), weakref.ref(b32)
            d16["k_const"] = b16
            d32["k_const"] = b32
            del b16, b32
            store_obj(d16, "k_const", 1)
            store_obj(d32, "k_const", 2)
            gc.collect()
            assert r16() is None and r32() is None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_builtin_monkeypatch_before_warmup_no_miscompile(self):
        # P0-1 regression: monkey-patching builtins.getattr / hasattr /
        # issubclass to another PyCFunction before JIT warmup must NOT poison
        # the intrinsic matcher (which must resolve against immutable
        # interp->builtins_copy and verify ml_name).
        out = run_m8("""
            import builtins, math, _testinternalcapi as capi

            orig_getattr = builtins.getattr
            orig_hasattr = builtins.hasattr
            orig_issubclass = builtins.issubclass
            capi.set_jit_warmup(16)

            class Obj:
                x = 42

            def call_copysign(a, b):
                return math.copysign(a, b)

            def call_patched_getattr(a, b):
                return getattr(a, b)

            def call_real_getattr(o):
                return orig_getattr(o, "x")

            def call_real_hasattr(o):
                return orig_hasattr(o, "x")

            try:
                builtins.getattr = math.copysign
                builtins.hasattr = math.atan2
                builtins.issubclass = math.pow
                # Warm up while builtins.getattr is hijacked to math.copysign.
                # Previously this cached math.copysign as the getattr intrinsic!
                for _ in range(40):
                    assert call_patched_getattr(3.0, -1.0) == -3.0
                    assert call_copysign(5.0, -2.0) == -5.0
            finally:
                builtins.getattr = orig_getattr
                builtins.hasattr = orig_hasattr
                builtins.issubclass = orig_issubclass

            # After restore, math.copysign must still compute copysign (NOT getattr!),
            # and genuine getattr/hasattr must work and compile normally.
            obj = Obj()
            for _ in range(40):
                assert call_copysign(7.0, -3.0) == -7.0
                assert call_patched_getattr(obj, "x") == 42
                assert call_real_getattr(obj) == 42
                assert call_real_hasattr(obj) is True
            u = capi.jit_unit(call_real_getattr.__code__)
            assert u is not None and u["published"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_str_affix_9_to_16_bytes_inlined(self):
        # P1-4: Method JIT str.startswith/endswith routed through
        # _pyjit_sink_ascii_bytes_eq supports constant ASCII patterns up to 16B.
        out = run_m8("""
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def check_sw(s):
                return (
                    s.startswith("abcdefghi"),
                    s.startswith("0123456789abcdef"),
                )

            def check_ew(s):
                return (
                    s.endswith("abcdefghi"),
                    s.endswith("0123456789abcdef"),
                )

            samples = [
                ("", (False, False), (False, False)),
                ("short", (False, False), (False, False)),
                ("abcdefghi", (True, False), (True, False)),
                ("abcdefghi_tail", (True, False), (False, False)),
                ("head_abcdefghi", (False, False), (True, False)),
                ("0123456789abcdef", (False, True), (False, True)),
                ("0123456789abcdef_x", (False, True), (False, False)),
                ("x_0123456789abcdef", (False, False), (False, True)),
                ("0123456789abcdeX", (False, False), (False, False)),
                ("X123456789abcdef", (False, False), (False, False)),
                ("café_0123456789abcdef", (False, False), (False, True)),
            ]
            for _ in range(40):
                for s, wsw, wew in samples:
                    assert check_sw(s) == wsw, f"sw({s!r}) != {wsw}"
                    assert check_ew(s) == wew, f"ew({s!r}) != {wew}"
            assert capi.jit_unit(check_sw.__code__)["published"]
            assert capi.jit_unit(check_ew.__code__)["published"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_declarative_ascii_choices_and_isinstance_edges(self):
        # Verify declarative GetItem.Ascii + AddElement.Append and unified
        # isinstance (both Bound2 and BuiltinFast) in Method JIT.
        out = run_m8("""
            import abc
            import builtins
            import math
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def choices_floor(pop, rs):
                m = len(pop)
                return [pop[math.floor(r * m)] for r in rs]

            def choices_int(pop, rs):
                m = len(pop)
                return [pop[int(r * m)] for r in rs]

            def index_one(s, i):
                return s[i]

            pop = "abcdefghijklmnopqrstuvwxyz"
            rs = [(i * 0.037) % 1.0 for i in range(40)]
            for _ in range(30):
                a = choices_floor(pop, rs)
                b = choices_int(pop, rs)
                assert a == b and len(a) == 40
                assert index_one(pop, -1) == "z"
                assert index_one(pop, -26) == "a"
                assert index_one("caf\\xe9", -1) == "\\xe9"
                assert index_one("a\\u2603z", -2) == "\\u2603"
                assert index_one("a\\U0001f600z", -2) == "\\U0001f600"

            for s, bad_i in ((pop, 26), (pop, -27), ("", 0), ("", -1),
                             ("caf\\xe9", 4), ("caf\\xe9", -5)):
                try:
                    index_one(s, bad_i)
                    assert False
                except IndexError:
                    pass

            assert capi.jit_unit(choices_floor.__code__)["published"]
            assert capi.jit_unit(choices_int.__code__)["published"]

            class Base: pass
            class Sub(Base): pass
            class Other: pass
            class Mixin: pass
            class Combined(Base, Mixin): pass
            class Proxy:
                @property
                def __class__(self):
                    return Base
            class MyABC(metaclass=abc.ABCMeta): pass
            class Virtual: pass
            MyABC.register(Virtual)
            class OddMeta(type):
                def __instancecheck__(cls, inst):
                    return inst == "magic"
            class Odd(metaclass=OddMeta): pass

            D0 = type("D0", (), {})
            cur = D0
            for k in range(1, 12):
                cur = type(f"D{k}", (cur,), {})
            Deep = cur

            def check_direct(x, cls):
                return isinstance(x, cls)

            def check_builtin_fast(x, cls, fn):
                return fn(x, cls)

            def check_const_int(x):
                return isinstance(x, int)

            def check_const_bool(x):
                return isinstance(x, bool)

            def check_const_base(x):
                return isinstance(x, Base)

            cases = [
                (1, int, True), (True, int, True), (1, bool, False),
                (False, bool, True), (1.5, float, True), (None, type(None), True),
                ("a", str, True), ([], list, True), ({}, dict, True),
                (Sub(), Base, True), (Other(), Base, False),
                (Combined(), Mixin, True), (Combined(), Base, True),
                (Deep(), D0, True), (Proxy(), Base, True),
                (Virtual(), MyABC, True), ("magic", Odd, True),
                ("nope", Odd, False), (1, (int, str), True), (1.5, (int, str), False),
            ]
            for _ in range(30):
                for x, cls, want in cases:
                    assert check_direct(x, cls) is want, (x, cls)
                    assert check_builtin_fast(x, cls, isinstance) is want, (x, cls)
                assert check_const_int(7) is True
                assert check_const_int(True) is True
                assert check_const_int(1.5) is False
                assert check_const_bool(True) is True
                assert check_const_bool(1) is False
                assert check_const_base(Sub()) is True
                assert check_const_base(Proxy()) is True
                assert check_const_base(Other()) is False

            # __bases__ mutation after compilation
            class DynSub(Base): pass
            for _ in range(30):
                assert check_const_base(DynSub()) is True
            DynSub.__bases__ = (Other,)
            assert check_const_base(DynSub()) is False

            # builtins.isinstance monkeypatch
            orig = builtins.isinstance
            try:
                builtins.isinstance = lambda obj, cls: "patched"
                assert check_const_int(1) == "patched"
            finally:
                builtins.isinstance = orig
            assert check_const_int(1) is True

            assert capi.jit_unit(check_direct.__code__)["published"]
            assert capi.jit_unit(check_builtin_fast.__code__)["published"]
            assert capi.jit_unit(check_const_base.__code__)["published"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_unified_isinstance_builtin_fast_primitives_and_list_append(self):
        # Verify unified isinstance (including Call.BuiltinFast with inline
        # int/float primitives, bool, None, constant tuples, and runtime
        # 2-tuples) and unified list.append (both Call.BoundMethod2 and bound
        # PyCFunction Call.BuiltinFast using obj.ListPlaceItem).
        code = textwrap.dedent("""
            import sys
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def check_alias_primitives(fn):
                assert fn(42, int) is True
                assert fn(True, int) is True
                assert fn(3.14, float) is True
                assert fn(None, type(None)) is True
                assert fn(42, float) is False
                assert fn(3.14, int) is False
                assert fn(42, (int, float)) is True
                assert fn(3.14, (int, float)) is True
                assert fn("x", (int, float)) is False

            def check_alias_dyn(x, cls, fn):
                return fn(x, cls)

            def check_alias_pair(x, t0, t1, fn):
                return fn(x, (t0, t1))

            def append_method(xs, v):
                xs.append(v)

            def append_bound(ap, v):
                ap(v)

            class CustomList:
                def __init__(self):
                    self.items = []
                def append(self, v):
                    self.items.append(v)

            for _ in range(40):
                check_alias_primitives(isinstance)
                assert check_alias_dyn(42, int, isinstance) is True
                assert check_alias_dyn(True, int, isinstance) is True
                assert check_alias_dyn(3.14, float, isinstance) is True
                assert check_alias_dyn(None, type(None), isinstance) is True
                assert check_alias_dyn(42, str, isinstance) is False
                assert check_alias_pair(42, int, str, isinstance) is True
                assert check_alias_pair(3.14, int, float, isinstance) is True
                assert check_alias_pair(None, int, float, isinstance) is False

            # Unified list.append: growth, refcounts, and non-list fallback
            sentinel = object()
            rc0 = sys.getrefcount(sentinel)
            xs = []
            ap = xs.append
            for i in range(60):
                append_method(xs, sentinel)
                append_bound(ap, sentinel)
            assert len(xs) == 120
            assert sys.getrefcount(sentinel) == rc0 + 120
            xs.clear()
            assert sys.getrefcount(sentinel) == rc0

            assert capi.jit_unit(check_alias_primitives.__code__)["published"]
            assert capi.jit_unit(check_alias_dyn.__code__)["published"]
            assert capi.jit_unit(check_alias_pair.__code__)["published"]
            assert capi.jit_unit(append_method.__code__)["published"]
            assert capi.jit_unit(append_bound.__code__)["published"]

            c = CustomList()
            append_method(c, 99)
            append_bound(c.append, 100)
            assert c.items == [99, 100]
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        # Verify both list.append shapes emit obj.ListEnsureRoom + obj.ListPlaceItem
        # (append_method expanded directly from .rop Call.BoundMethod2.append,
        # append_bound via shared _PyJitIntrinsic_EmitListAppend).
        for fn_name in ("append_method", "append_bound"):
            marker = f"[method-jit] {fn_name} "
            idx = err.find(marker)
            self.assertNotEqual(idx, -1, f"missing IR dump for {fn_name}")
            next_idx = err.find("[method-jit] ", idx + len(marker))
            section = err[idx:next_idx] if next_idx != -1 else err[idx:]
            self.assertIn("obj.ListEnsureRoom", section,
                          f"expected obj.ListEnsureRoom in {fn_name}:\n{section}")
            self.assertIn("obj.ListPlaceItem", section,
                          f"expected obj.ListPlaceItem in {fn_name}:\n{section}")
            if fn_name == "append_method":
                self.assertNotIn("call.BoundMethod2", section,
                                 f"expected .rop bind expansion without call.BoundMethod2:\n{section}")
        # Verify Call.BuiltinFast isinstance handles inline int/float inline
        marker = "[method-jit] check_alias_dyn "
        idx = err.find(marker)
        self.assertNotEqual(idx, -1)
        next_idx = err.find("[method-jit] ", idx + len(marker))
        section = err[idx:next_idx] if next_idx != -1 else err[idx:]
        self.assertIn("val.BothInlineInt", section)
        self.assertIn("val.BothInlineFloat", section)
        self.assertIn("Type.primary_supers", section)

    def test_rop_bound_list_append_and_deque_cold_growth_edges(self):
        # Verify Method-JIT .rop Call.BoundMethod2.append expansion and
        # core.ColdCallIfFalse deque block growth across capacity doublings,
        # 64-item block crossings, subclasses, bounded deques, and refcounts.
        code = textwrap.dedent("""
            import collections, sys
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            class SubList(list):
                def __init__(self):
                    super().__init__()
                    self.calls = 0
                def append(self, x):
                    self.calls += 1
                    super().append(x)

            def listcomp_grow(n, item):
                return [item if i % 7 == 0 else i for i in range(n)]

            def list_method_grow(xs, n, item):
                for i in range(n):
                    xs.append(item if i % 7 == 0 else i)
                return xs

            def deque_grow(d, n, item):
                ap = d.append
                for i in range(n):
                    ap(item if i % 7 == 0 else i)
                return d

            sentinel = object()
            rc0 = sys.getrefcount(sentinel)
            for _ in range(30):
                lc = listcomp_grow(200, sentinel)
                lm = list_method_grow([], 200, sentinel)
                dq = deque_grow(collections.deque(), 260, sentinel)
                assert lc == lm
                assert list(dq)[:200] == lm
                assert len(dq) == 260
            lc = lm = dq = None
            assert sys.getrefcount(sentinel) == rc0

            assert capi.jit_unit(listcomp_grow.__code__)["published"]
            assert capi.jit_unit(list_method_grow.__code__)["published"]
            assert capi.jit_unit(deque_grow.__code__)["published"]

            # Subclass & bounded deque fallback safety after compilation
            sl = list_method_grow(SubList(), 50, sentinel)
            assert sl.calls == 50 and len(sl) == 50
            sl.clear()
            bd = deque_grow(collections.deque(maxlen=12), 100, sentinel)
            assert len(bd) == 12 and bd[-1] == 99
            bd.clear()
            assert sys.getrefcount(sentinel) == rc0
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        for fn_name, expected_op in (
            ("listcomp_grow", "obj.ListEnsureRoom"),
            ("list_method_grow", "obj.ListEnsureRoom"),
            ("deque_grow", "core.ColdCallIfFalse"),
        ):
            marker = f"[method-jit] {fn_name} "
            idx = err.find(marker)
            self.assertNotEqual(idx, -1, f"missing IR dump for {fn_name}")
            next_idx = err.find("[method-jit] ", idx + len(marker))
            section = err[idx:next_idx] if next_idx != -1 else err[idx:]
            self.assertIn(expected_op, section,
                          f"expected {expected_op} in {fn_name}:\n{section}")

    def test_rop_bound_templates_builtins_and_math(self):
        # Verify JIT-M expands _PyJit_BoundTemplates[] directly from .rop
        # for Call.Bound1 (abs, math.sqrt/fabs/floor/ceil) and Call.Bound2[_TT]
        # (min, max) with zero call.Bound* calls on the fast path, while
        # preserving refusal fallbacks and binding-identity guards.
        code = textwrap.dedent("""
            import math
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            from math import sqrt, fabs, floor, ceil

            def jit_abs(x):
                return abs(x)

            def jit_min(a, b):
                return min(a, b)

            def jit_max(a, b):
                return max(a, b)

            def jit_sqrt(x):
                return sqrt(x)

            def jit_fabs(x):
                return fabs(x)

            def jit_floor(x):
                return floor(x)

            def jit_ceil(x):
                return ceil(x)

            # Warm up and verify fast paths (int + float)
            for i in range(40):
                assert jit_abs(-i - 1) == i + 1
                assert jit_abs(-1.5 - i) == 1.5 + i
                assert jit_min(i, 20) == (i if i < 20 else 20)
                assert jit_min(float(i), 20.5) == (float(i) if i < 20.5 else 20.5)
                assert jit_max(i, 20) == (20 if i < 20 else i)
                assert jit_max(float(i), 20.5) == (20.5 if i < 20.5 else float(i))
                assert jit_sqrt(float(i * i)) == float(i)
                assert jit_fabs(-0.5 - i) == 0.5 + i
                assert jit_floor(i + 0.75) == i
                assert jit_floor(-i - 0.25) == -i - 1
                assert jit_floor(i) == i
                assert jit_ceil(i + 0.25) == i + 1
                assert jit_ceil(-i - 0.75) == -i
                assert jit_ceil(i) == i

            for fn in (jit_abs, jit_min, jit_max, jit_sqrt, jit_fabs,
                       jit_floor, jit_ceil):
                assert capi.jit_unit(fn.__code__)["published"], fn.__name__

            # Refusal / fallback edge cases after compilation
            assert jit_abs(-(1 << 50)) == (1 << 50)
            assert jit_min(3, 2.5) == 2.5
            assert jit_max(2.5, 3) == 3

            class Custom:
                def __abs__(self): return 42
                def __floor__(self): return -7
                def __ceil__(self): return 8

            c = Custom()
            assert jit_abs(c) == 42
            assert jit_floor(c) == -7
            assert jit_ceil(c) == 8

            for bad_fn, bad_arg, exc in (
                (jit_sqrt, -1.0, ValueError),
                (jit_floor, float("nan"), ValueError),
                (jit_ceil, float("inf"), OverflowError),
            ):
                try:
                    bad_fn(bad_arg)
                except exc:
                    pass
                else:
                    raise AssertionError(f"{bad_fn.__name__}({bad_arg}) did not raise")

            # Soundness of binding identity guard: rebinding global must miss cleanly
            saved_floor = floor
            floor = lambda x: 999
            try:
                assert jit_floor(1.5) == 999
            finally:
                floor = saved_floor
            assert jit_floor(1.5) == 1
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        for fn_name, expected_ops, forbidden_op in (
            ("jit_abs", ("arith.AbsChecked", "arith.AbsDouble"), "call.Bound1"),
            ("jit_min", ("arith.MinScaled", "arith.MinDoubles"), "call.Bound2"),
            ("jit_max", ("arith.MaxScaled", "arith.MaxDoubles"), "call.Bound2"),
            ("jit_sqrt", ("arith.SqrtDouble",), "call.Bound1"),
            ("jit_fabs", ("arith.AbsDouble",), "call.Bound1"),
            ("jit_floor", ("math.FloorDouble",), "call.Bound1"),
            ("jit_ceil", ("math.CeilDouble",), "call.Bound1"),
        ):
            marker = f"[method-jit] {fn_name} "
            idx = err.find(marker)
            self.assertNotEqual(idx, -1, f"missing IR dump for {fn_name}")
            next_idx = err.find("[method-jit] ", idx + len(marker))
            section = err[idx:next_idx] if next_idx != -1 else err[idx:]
            for op in expected_ops:
                self.assertIn(op, section,
                              f"expected {op} in {fn_name}:\n{section}")
            self.assertNotIn(forbidden_op, section,
                             f"unexpected {forbidden_op} in {fn_name}:\n{section}")

    def test_rop_bound_len_and_unified_str_affix(self):
        # Verify JIT-M expands Call.Bound1(len) from Python/bltinmodule.rop
        # with zero C calls for list/str/dict/tuple/set (no call.Bound1, no
        # val.SizeInline), and that unified str.startswith/endswith preserves
        # constant-pattern immediate folding + short-string False + dynamic
        # 1-char compares and fallback paths.
        code = textwrap.dedent("""
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def jit_len(x):
                return len(x)

            def jit_sw_http(s):
                return s.startswith("http")

            def jit_sw_1(s):
                return s.startswith("/")

            def jit_sw_empty(s):
                return s.startswith("")

            def jit_ew_py(s):
                return s.endswith(".py")

            def jit_sw_dyn(s, p):
                return s.startswith(p)

            def jit_ew_dyn(s, p):
                return s.endswith(p)

            class CustomLen:
                def __len__(self): return 77

            class SubList(list):
                def __len__(self): return 99

            class SubStr(str):
                pass

            for i in range(40):
                assert jit_len([1, 2, 3]) == 3
                assert jit_len("hello") == 5
                assert jit_len({"a": 1, "b": 2}) == 2
                assert jit_len((1, 2, 3, 4)) == 4
                assert jit_len({10, 20}) == 2
                assert jit_sw_http("http://example") is True
                assert jit_sw_http("https://x") is True
                assert jit_sw_http("ftp://x") is False
                assert jit_sw_http("ht") is False
                assert jit_sw_http("") is False
                assert jit_sw_1("/abc") is True
                assert jit_sw_1("abc") is False
                assert jit_sw_1("") is False
                assert jit_sw_empty("abc") is True
                assert jit_sw_empty("") is True
                assert jit_ew_py("mod.py") is True
                assert jit_ew_py("mod.c") is False
                assert jit_ew_py("py") is False
                assert jit_ew_py("") is False
                assert jit_sw_dyn("abc", "a") is True
                assert jit_sw_dyn("abc", "z") is False
                assert jit_sw_dyn("", "a") is False
                assert jit_ew_dyn("abc", "c") is True
                assert jit_ew_dyn("abc", "z") is False
                assert jit_ew_dyn("", "c") is False

            for fn in (jit_len, jit_sw_http, jit_sw_1, jit_sw_empty,
                       jit_ew_py, jit_sw_dyn, jit_ew_dyn):
                assert capi.jit_unit(fn.__code__)["published"], fn.__name__

            # Fallbacks after compilation
            assert jit_len(frozenset((1, 2, 3))) == 3
            assert jit_len(b"abcdef") == 6
            assert jit_len(CustomLen()) == 77
            assert jit_len(SubList([1, 2])) == 99
            try:
                jit_len(42)
            except TypeError:
                pass
            else:
                raise AssertionError("len(42) did not raise TypeError")

            assert jit_sw_http("http\\xe9") is True
            assert jit_sw_dyn("hello", "he") is True
            assert jit_sw_dyn("hello", ("xx", "he")) is True
            assert jit_sw_dyn("héllo", "hé") is True
            assert jit_ew_dyn("hellö", "lö") is True
            assert jit_sw_http(SubStr("http_sub")) is True

            # Rebinding len global must miss cleanly
            saved_len = len
            len = lambda x: 555
            try:
                assert jit_len([1, 2, 3]) == 555
            finally:
                len = saved_len
            assert jit_len([1, 2, 3]) == 3
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        marker = "[method-jit] jit_len "
        idx = err.find(marker)
        self.assertNotEqual(idx, -1, "missing IR dump for jit_len")
        next_idx = err.find("[method-jit] ", idx + len(marker))
        section = err[idx:next_idx] if next_idx != -1 else err[idx:]
        for op in ("List.size", "Unicode.length", "Dict.used",
                   "Tuple.size", "Set.used", "val.FromInlineInt"):
            self.assertIn(op, section, f"expected {op} in jit_len:\n{section}")
        self.assertNotIn("call.Bound1", section)
        self.assertNotIn("val.SizeInline", section)
        # Constant-prefix startswith("http") must fold to immediate mem.Load32
        sw_marker = "[method-jit] jit_sw_http "
        sidx = err.find(sw_marker)
        self.assertNotEqual(sidx, -1, "missing IR dump for jit_sw_http")
        snext = err.find("[method-jit] ", sidx + len(sw_marker))
        ssec = err[sidx:snext] if snext != -1 else err[sidx:]
        self.assertIn("mem.Load32", ssec)
        self.assertIn("Unicode.length", ssec)

    def test_buffer_protocol_1d_2d_indexing(self):
        """Generic C Buffer Protocol 1D/2D scalar indexing in JIT-M:
        memoryview (1D & 2D across d/q/i/B, strided, readonly, released, NaN,
        overflow, negative, OOB), bytearray, bytes, and array.array (including
        subclass __setitem__/__getitem__ overrides)."""
        code = textwrap.dedent("""
            import array, math

            # 1. memoryview 2D float64 store & load (fused Build.Tuple + SetItem)
            def mv2_store(mv, n):
                for i in range(n):
                    v = float(i)
                    mv[i, 0] = v
                    mv[i, 1] = v + 1.5
                    mv[i, 2] = i * 2  # int stored into 'd' memoryview

            def mv2_load(mv, n):
                s = 0.0
                for i in range(n):
                    s += mv[i, 0] + mv[i, 1] + mv[i, 2]
                return s

            raw_d = array.array("d", [0.0] * (300 * 3))
            mv_d2 = memoryview(raw_d).cast("B").cast("d", shape=[300, 3])
            for _ in range(4):
                mv2_store(mv_d2, 300)
                tot = mv2_load(mv_d2, 300)
            expected = sum(i + (i + 1.5) + (i * 2) for i in range(300))
            assert tot == expected, (tot, expected)

            # Non-contiguous strided 2D slice of memoryview
            mv_strided = mv_d2[::2]
            mv2_store(mv_strided, 150)
            assert mv_strided[10, 1] == 11.5
            assert mv_d2[20, 1] == 11.5

            # 2. memoryview 2D int64 ('q'), int32 ('i'), uint8 ('B')
            for fmt, lo, hi in (("q", -100, 100), ("i", -50, 50), ("B", 0, 200)):
                buf = array.array(fmt, [0] * (200 * 2))
                mv = memoryview(buf).cast("B").cast(fmt, shape=[200, 2])
                def fill_int(m, n, base):
                    for i in range(n):
                        m[i, 0] = base + (i % 20)
                        m[i, 1] = base + (i % 10)
                def sum_int(m, n):
                    s = 0
                    for i in range(n):
                        s += m[i, 0] + m[i, 1]
                    return s
                for _ in range(3):
                    fill_int(mv, 200, lo)
                    s = sum_int(mv, 200)
                assert s == sum((lo + (i % 20)) + (lo + (i % 10)) for i in range(200))

            # 3. memoryview edge cases: NaN, >51-bit int64, negative idx, OOB, readonly, released, overflow
            def mv1_store(m, idx, val):
                m[idx] = val
            def mv1_load(m, idx):
                return m[idx]

            arr_d1 = array.array("d", [0.0] * 10)
            mv_d1 = memoryview(arr_d1)
            for i in range(300):
                mv1_store(mv_d1, i % 10, float(i))
                assert mv1_load(mv_d1, i % 10) == float(i)
            mv1_store(mv_d1, -1, float("nan"))
            assert math.isnan(mv1_load(mv_d1, -1))
            try:
                mv1_store(mv_d1, 10, 1.0)
                raise AssertionError("expected IndexError")
            except IndexError:
                pass
            try:
                mv1_store(mv_d1, 0, "bad")
                raise AssertionError("expected TypeError")
            except TypeError:
                pass

            arr_q1 = array.array("q", [0] * 4)
            mv_q1 = memoryview(arr_q1)
            for i in range(300):
                mv1_store(mv_q1, i & 3, i)
                assert mv1_load(mv_q1, i & 3) == i
            big = (1 << 55) + 7
            mv1_store(mv_q1, 0, big)
            assert mv1_load(mv_q1, 0) == big

            # Read-only memoryview must raise TypeError on store
            mv_ro = memoryview(b"abcdef")
            for _ in range(300):
                assert mv1_load(mv_ro, 2) == ord("c")
            try:
                mv1_store(mv_ro, 0, 65)
                raise AssertionError("expected TypeError")
            except TypeError:
                pass

            # Released memoryview must raise ValueError
            mv_rel = memoryview(bytearray(4))
            for _ in range(300):
                mv1_store(mv_rel, 0, 1)
                assert mv1_load(mv_rel, 0) == 1
            mv_rel.release()
            try:
                mv1_load(mv_rel, 0)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass
            try:
                mv1_store(mv_rel, 0, 2)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass

            # 4. bytearray & bytes 1D store/load + edge cases + subclass override
            def ba_fill(b, n):
                for i in range(n):
                    b[i] = i & 255
            def ba_sum(b, n):
                s = 0
                for i in range(n):
                    s += b[i]
                return s
            ba = bytearray(400)
            for _ in range(3):
                ba_fill(ba, 400)
                assert ba_sum(ba, 400) == sum(i & 255 for i in range(400))
            bs = bytes(ba)
            for _ in range(3):
                assert ba_sum(bs, 400) == sum(i & 255 for i in range(400))

            def ba_one_store(b, i, v):
                b[i] = v
            for i in range(300):
                ba_one_store(ba, i & 255, i & 255)
            ba_one_store(ba, -1, 99)
            assert ba[-1] == 99
            try:
                ba_one_store(ba, 0, 256)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass
            try:
                ba_one_store(ba, 0, -1)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass

            class SubBA(bytearray):
                def __init__(self, n):
                    super().__init__(n)
                    self.writes = 0
                def __setitem__(self, k, v):
                    self.writes += 1
                    super().__setitem__(k, v)
            sba = SubBA(10)
            ba_one_store(sba, 0, 42)
            assert sba.writes == 1 and sba[0] == 42

            # 5. array.array 1D store/load across d/f/q/i/B + subclass override
            def arr_fill(a, n):
                for i in range(n):
                    a[i] = float(i)
            def arr_sum(a, n):
                s = 0.0
                for i in range(n):
                    s += a[i]
                return s
            ad = array.array("d", [0.0] * 400)
            for _ in range(3):
                arr_fill(ad, 400)
                assert arr_sum(ad, 400) == 400 * 399 / 2.0

            class SubArr(array.array):
                def __new__(cls, tc, init):
                    return super().__new__(cls, tc, init)
                def __setitem__(self, k, v):
                    super().__setitem__(k, v + 100.0)
            sa = SubArr("d", [0.0] * 10)
            arr_fill(sa, 10)
            assert sa[3] == 103.0

            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off", PYTHON_JIT_WARMUP="512",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        # Verify mv2_store lowered fused 2D memoryview store inline (mem.Store64, no AllocTuple)
        m_marker = "[method-jit] mv2_store "
        idx = err.find(m_marker)
        self.assertNotEqual(idx, -1, "missing IR dump for mv2_store")
        next_idx = err.find("[method-jit] ", idx + len(m_marker))
        sec = err[idx:next_idx] if next_idx != -1 else err[idx:]
        self.assertIn("mem.Store64", sec)
        self.assertNotIn("obj.AllocTuple", sec)
        # Verify ba_fill lowered bytearray store inline (mem.Store8)
        b_marker = "[method-jit] ba_fill "
        bidx = err.find(b_marker)
        self.assertNotEqual(bidx, -1, "missing IR dump for ba_fill")
        bnext = err.find("[method-jit] ", bidx + len(b_marker))
        bsec = err[bidx:bnext] if bnext != -1 else err[bidx:]
        self.assertIn("mem.Store8", bsec)

    def test_neon22_buffer_soundness_and_super_class_receiver(self):
        """Regression tests for Neon #22 soundness fixes and super() class-receiver
        fast path:
        1. P0: ctypes 2D array ((c_double * 4) * 4)()[1, 2] = 3.5 MUST raise
           TypeError (not silently mutate memory via direct buffer store).
        2. P1: memoryview format/itemsize edge cases (multi-char / endian
           formats, all table-driven scalar formats) and reentrant __del__
           between buffer stores.
        3. super().__new__(cls, s) class-receiver fast path and unbound
           super(Sub, Sub).method."""
        code = textwrap.dedent("""
            import array, ctypes, struct

            # 1. P0: ctypes 2D array must raise TypeError, never silently mutate
            def store_fused_2d(a, i, j, v):
                a[i, j] = v

            def store_key_2d(a, k, v):
                a[k] = v

            # Warm with valid 2D memoryview first, then pass ctypes 2D array
            mv_warm = memoryview(bytearray(4 * 4 * 8)).cast("d", shape=(4, 4))
            for _ in range(400):
                store_fused_2d(mv_warm, 1, 2, 3.5)
                store_key_2d(mv_warm, (1, 2), 3.5)

            ct_arr = ((ctypes.c_double * 4) * 4)()
            for _ in range(400):
                try:
                    store_fused_2d(ct_arr, 1, 2, 3.5)
                    raise AssertionError("ctypes 2D fused store should raise TypeError")
                except TypeError:
                    pass
                try:
                    store_key_2d(ct_arr, (1, 2), 3.5)
                    raise AssertionError("ctypes 2D key store should raise TypeError")
                except TypeError:
                    pass
            assert ct_arr[1][2] == 0.0, f"silent corruption: {ct_arr[1][2]}"

            # Also test hot function warmed ONLY on ctypes 2D array
            def store_ctypes_only(a, i, j, v):
                a[i, j] = v

            for _ in range(400):
                try:
                    store_ctypes_only(ct_arr, 1, 2, 7.25)
                    raise AssertionError("ctypes-only store should raise TypeError")
                except TypeError:
                    pass
            assert ct_arr[1][2] == 0.0

            # bytearray subclass overriding __getitem__/__setitem__ must NOT bypass
            class TrackedBA(bytearray):
                def __init__(self, n):
                    super().__init__(n)
                    self.gets = 0
                    self.sets = 0
                def __getitem__(self, idx):
                    self.gets += 1
                    return super().__getitem__(idx)
                def __setitem__(self, idx, val):
                    self.sets += 1
                    super().__setitem__(idx, val)

            def ba_rw(b, idx, v):
                b[idx] = v
                return b[idx]

            plain_ba = bytearray(16)
            for _ in range(400):
                assert ba_rw(plain_ba, 3, 77) == 77
            tba = TrackedBA(16)
            for i in range(50):
                assert ba_rw(tba, 3, i) == i
            assert tba.gets == 50 and tba.sets == 50

            # 2. P1: table-driven BufScalarFmtDesc formats + non-native format fallback
            def mv1_rw(m, i, v):
                m[i] = v
                return m[i]

            def mv2_rw(m, i, j, v):
                m[i, j] = v
                return m[i, j]

            for fmt, val in [
                ("d", 3.25), ("f", 1.5), ("q", -123456789012), ("Q", 123456789012),
                ("i", -42), ("I", 42), ("l", -99), ("L", 99),
                ("h", -7), ("H", 7), ("b", -3), ("B", 200),
            ]:
                sz = struct.calcsize(fmt)
                m1 = memoryview(bytearray(sz * 8)).cast(fmt)
                m2 = memoryview(bytearray(sz * 16)).cast(fmt, shape=(4, 4))
                for _ in range(60):
                    assert mv1_rw(m1, 3, val) == val
                    assert mv2_rw(m2, 2, 1, val) == val

            # Non-native / multi-char format falls back cleanly without crash
            import _testbuffer
            nd_be = _testbuffer.ndarray([1.0, 2.0, 3.0, 4.0], shape=[2, 2],
                                        format="@d", flags=_testbuffer.ND_WRITABLE)
            mv_at = memoryview(nd_be)
            for _ in range(200):
                assert mv2_rw(mv_at, 1, 0, 9.5) == 9.5

            # Reentrant __del__ between adjacent 2D buffer stores
            events = []
            extra_buf = bytearray(32)
            class ProbeDel:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(self.tag)
                    extra_buf.append(1)

            def loop_with_del(m, n):
                holder = None
                for i in range(n):
                    m[i % 4, 0] = float(i)
                    holder = ProbeDel(i)
                    m[i % 4, 1] = float(i + 1)
                return holder

            m_del = memoryview(bytearray(4 * 4 * 8)).cast("d", shape=(4, 4))
            for _ in range(5):
                events.clear()
                h = loop_with_del(m_del, 100)
                del h
                assert len(events) == 100
            assert m_del[3, 0] == 99.0 and m_del[3, 1] == 100.0

            # 3. super().__new__(cls, s) class-receiver fast path + unbound super
            class MarkupLike(str):
                def __new__(cls, s):
                    return super().__new__(cls, s)

            class MarkupSub(MarkupLike):
                pass

            def make_markups(n):
                out = None
                for i in range(n):
                    out = MarkupLike("hello")
                return out

            for _ in range(20):
                m = make_markups(50)
                assert type(m) is MarkupLike and m == "hello"
            ms = MarkupSub("world")
            assert type(ms) is MarkupSub and ms == "world"

            class BaseM:
                def f(self, x):
                    return (self, x + 1)
                @classmethod
                def cm(cls, x):
                    return (cls.__name__, x + 2)

            class SubM(BaseM):
                @classmethod
                def call_cm(cls, x):
                    return super().cm(x)
                @classmethod
                def call_unbound(cls, inst, x):
                    return super().f(inst, x)

            inst = SubM()
            for _ in range(400):
                assert SubM.call_cm(10) == ("SubM", 12)
                assert SubM.call_unbound(inst, 10) == (inst, 11)

            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")

    def test_iter22a_dict_empty_insert_set_fastpaths_and_try_elision(self):
        code = textwrap.dedent("""
            import gc
            import sys
            import _testinternalcapi as capi

            # 1. Empty-slot dict[k] = v and {k: v for ...} across u8 -> u16 resizes,
            #    GC-tracked values, int51 keys, overwrites, and dummy slots.
            def build_str_dict(keys):
                d = {}
                for k in keys:
                    d[k] = []
                return d

            def build_str_dict_comp(keys):
                return {k: [k] for k in keys}

            def build_int_dict(n):
                d = {}
                for i in range(n):
                    d[i] = i * 2
                for i in range(0, n, 3):
                    d[i] = i * 3
                return d

            keys = [f"k_{i}" for i in range(600)]
            for _ in range(40):
                d1 = build_str_dict(keys)
                assert len(d1) == 600 and d1["k_0"] == [] and d1["k_599"] == []
                assert gc.is_tracked(d1)
                d2 = build_str_dict_comp(keys)
                assert len(d2) == 600 and d2["k_42"] == ["k_42"]
                d3 = build_int_dict(600)
                assert len(d3) == 600 and d3[0] == 0 and d3[1] == 2 and d3[3] == 9

            # Cycle GC soundness on empty-slot inserted dict
            d_cyc = build_str_dict(["self"])
            d_cyc["self"].append(d_cyc)
            del d_cyc
            gc.collect()

            # Dict subclass and dummy slots must preserve semantics
            class SubDict(dict):
                def __init__(self):
                    super().__init__()
                    self.sets = 0
                def __setitem__(self, k, v):
                    self.sets += 1
                    super().__setitem__(k, v)

            def store_one(d, k, v):
                d[k] = v

            plain = {"a": 1}
            for _ in range(150):
                store_one(plain, "b", 2)
                del plain["b"]
            sd = SubDict()
            store_one(sd, "x", 9)
            assert sd["x"] == 9 and sd.sets == 1

            # 2. set() empty alloc, set.add, {x for ...}, and k in set (str & int51)
            def set_ops_str(items):
                s = set()
                for x in items:
                    s.add(x)
                for x in items:
                    s.add(x)
                hits = 0
                for x in items:
                    if x in s:
                        hits += 1
                misses = 0
                for x in ("__nope_0__", "__nope_1__", "__nope_2__"):
                    if x in s:
                        misses += 1
                return len(s), hits, misses

            def set_ops_int(n):
                s = {i for i in range(n)}
                for i in range(n):
                    s.add(i + n)
                hits = 0
                for i in range(2 * n):
                    if i in s:
                        hits += 1
                return len(s), hits

            for _ in range(40):
                assert set_ops_str(keys) == (600, 600, 0)
                assert set_ops_int(300) == (600, 600)

            # 1-char ASCII bitmap invalidation on set.add
            def add_and_check_ascii(s, ch):
                s.add(ch)
                return ch in s

            s_ascii = {"a", "c"}
            for _ in range(120):
                assert add_and_check_ascii(s_ascii, "a")
            assert add_and_check_ascii(s_ascii, "z")
            assert "z" in s_ascii and "b" not in s_ascii

            # Unhashable key must raise TypeError
            try:
                add_and_check_ascii(s_ascii, [])
            except TypeError:
                pass
            else:
                raise AssertionError("expected TypeError for unhashable list")

            # 3. ExceptMatch.Match exact / subclass / tuple / invalid pattern
            class MyErr(ValueError):
                pass

            def match_exact(e):
                try:
                    raise e
                except KeyError:
                    return "key"
                except ValueError:
                    return "val"
                except (TypeError, IndexError):
                    return "tup"

            for _ in range(120):
                assert match_exact(KeyError("k")) == "key"
                assert match_exact(MyErr("m")) == "val"
                assert match_exact(IndexError("i")) == "tup"

            # 4. MJTryHandlerInfo exception elision + soundness guards
            def try_dict_get(d, k, default):
                try:
                    return d[k]
                except KeyError:
                    return default

            def try_list_get(lst, i):
                try:
                    return lst[i]
                except IndexError:
                    return None

            def try_tuple_get(tup, i):
                try:
                    return tup[i]
                except IndexError:
                    return None

            class Node:
                def __init__(self, doc):
                    self.document = doc

            class HookAttr:
                def __getattr__(self, name):
                    return f"hook:{name}"

            def try_attr_doc(x):
                try:
                    return x.document
                except AttributeError:
                    return None

            class MissingDict(dict):
                def __missing__(self, k):
                    return f"missing:{k}"

            base_d = {"a": 1, "b": 2}
            base_l = [10, 20, 30]
            base_t = (100, 200)
            node = Node(42)

            for _ in range(200):
                assert try_dict_get(base_d, "a", -1) == 1
                assert try_dict_get(base_d, "zzz", -1) == -1
                assert try_list_get(base_l, 1) == 20
                assert try_list_get(base_l, -1) == 30
                assert try_list_get(base_l, 5) is None
                assert try_list_get(base_l, -5) is None
                assert try_tuple_get(base_t, 0) == 100
                assert try_tuple_get(base_t, -1) == 200
                assert try_tuple_get(base_t, 5) is None
                assert try_attr_doc(node) == 42
                assert try_attr_doc(None) is None

            # __missing__ dict subclass and __getattr__ hook must NOT be elided
            assert try_dict_get(MissingDict(), "zzz", -1) == "missing:zzz"
            assert try_attr_doc(HookAttr()) == "hook:document"

            # sys.monitoring RAISE / EXCEPTION_HANDLED must still fire!
            mon_events = []
            tool_id = sys.monitoring.DEBUGGER_ID
            sys.monitoring.use_tool_id(tool_id, "iter22a_test")
            try:
                E = sys.monitoring.events
                sys.monitoring.register_callback(
                    tool_id, E.RAISE, lambda code, off, exc: mon_events.append(("R", type(exc).__name__)))
                sys.monitoring.register_callback(
                    tool_id, E.EXCEPTION_HANDLED, lambda code, off, exc: mon_events.append(("H", type(exc).__name__)))
                sys.monitoring.set_events(tool_id, E.RAISE | E.EXCEPTION_HANDLED)
                assert try_dict_get(base_d, "zzz", -1) == -1
                assert try_list_get(base_l, 5) is None
                assert try_attr_doc(None) is None
            finally:
                sys.monitoring.set_events(tool_id, 0)
                sys.monitoring.free_tool_id(tool_id)
            assert ("R", "KeyError") in mon_events and ("H", "KeyError") in mon_events
            assert ("R", "IndexError") in mon_events and ("H", "IndexError") in mon_events
            assert ("R", "AttributeError") in mon_events and ("H", "AttributeError") in mon_events

            # Shadowing KeyError global after JIT compilation must NOT wrongly catch!
            KeyError = ValueError
            try:
                try_dict_get(base_d, "zzz", -1)
            except BaseException as exc:
                assert type(exc).__name__ == "KeyError"
            else:
                raise AssertionError("shadowed KeyError should not catch builtin KeyError")

            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")


if __name__ == "__main__":
    unittest.main()
