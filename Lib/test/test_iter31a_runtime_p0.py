"""Behavioral regression tests for Iter 31A runtime & container soundness fixes.

Covers all 9 Runtime P0s and 3 P1s from the Iter 31 cold-eyes audit:
  - P0-1:  _PyGen_ConsumeBool uses PySet_GET_SIZE(o) (active count, not fill)
  - P0-2:  subtype_dict_value / subtype_setdict_value handle inline int/float
  - P1-4:  subtype_setdict_value delegates to read-only builtin __dict__ descriptors
  - P0-3:  attrgetter_single_value_vectorcall rechecks Py_TYPE(o) == tp after getattr
  - P0-4:  set.intersection(dict) preserves the dict's key representative
  - P0-5:  set.intersection(dict) / set.isdisjoint(dict) preserve __eq__ direction,
           __hash__ callbacks, and dict size-change RuntimeError
  - P0-6:  _PyGen_DrainToTuple / _PyGen_ConsumeBool / _PyEval_ProcessError guard
           generator_return_kind against finalizers advancing another generator
  - P1-6:  _PyGen_DrainToTuple stack-buffer error cleanup closes items in LIFO order
  - P0-7:  _PyObject_VectorcallDictTstate & _PyValue_WindowFromDictValues revalidate
           dict size after allocations (grow / shrink / clear during allocator hook)
  - P1-5:  direct object vectorcall in _PyObject_VectorcallDictTstate opens a borrow scope
  - P0-8:  legacy PyCell_GET + PyCell_SET + Py_XDECREF on inline int51/float boxes
  - P0-15: converttuple keeps temporary sequence tuple alive for borrowed heap items
"""

import gc
import operator
import sys
import types
import unittest
import warnings
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")
_testinternalcapi = import_helper.import_module("_testinternalcapi")


class TestP0_1_GenConsumeBoolContainers(unittest.TestCase):
    """P0-1: _PyGen_ConsumeBool must read active size (used), not fill."""

    def test_empty_set_after_deletion(self):
        # Single removal leaves fill == 1, used == 0.
        s = {1}
        s.remove(1)
        self.assertEqual(len(s), 0)

        def yield_s():
            yield s

        self.assertFalse(any(yield_s()))
        self.assertFalse(all(yield_s()))
        self.assertFalse(any(x for x in [s]))
        self.assertFalse(all(x for x in [s]))

        # Multiple inserts and removals (many dummy slots, used == 0).
        s2 = set(range(50))
        for i in range(50):
            s2.discard(i)
        self.assertEqual(len(s2), 0)
        self.assertFalse(any(x for x in [s2]))
        self.assertFalse(all(x for x in [s2]))

        # Non-empty set after deletions must still be truthy.
        s3 = {1, 2, 3}
        s3.remove(1)
        s3.remove(2)
        self.assertTrue(any(x for x in [s3]))
        self.assertTrue(all(x for x in [s3]))

    def test_short_circuit_not_corrupted_by_dummy_set(self):
        s = {1}
        s.remove(1)
        visited = []

        def gen():
            visited.append("first")
            yield s
            visited.append("second")
            yield 1

        self.assertTrue(any(gen()))
        self.assertEqual(visited, ["first", "second"])

        visited.clear()
        self.assertFalse(all(gen()))
        self.assertEqual(visited, ["first"])

    def test_other_containers_empty_and_nonempty_after_deletion(self):
        d_empty = {"a": 1, "b": 2}
        del d_empty["a"]
        del d_empty["b"]
        d_nonempty = {"a": 1, "b": 2}
        del d_nonempty["a"]

        lst_empty = [1, 2]
        lst_empty.clear()
        lst_nonempty = [1]

        fs_empty = frozenset()
        fs_nonempty = frozenset({42})

        t_empty = ()
        t_nonempty = (0,)

        for falsy in (d_empty, lst_empty, fs_empty, t_empty):
            def g_falsy():
                yield falsy
            self.assertFalse(any(g_falsy()))
            self.assertFalse(all(g_falsy()))

        for truthy in (d_nonempty, lst_nonempty, fs_nonempty, t_nonempty):
            def g_truthy():
                yield truthy
            self.assertTrue(any(g_truthy()))
            self.assertTrue(all(g_truthy()))


class TestP0_2_And_P1_4_SharedDictDescriptor(unittest.TestCase):
    """P0-2 & P1-4: Shared __dict__ descriptor on inline scalars and builtin bases."""

    def setUp(self):
        class C:
            pass
        self.descr = C.__dict__["__dict__"]

    def test_inline_int_and_float_receivers_do_not_abort(self):
        for val, typ in [(42, int), (2**45, int), (-7, int), (3.14, float), (-0.0, float)]:
            with self.subTest(val=val, typ=typ):
                with self.assertRaisesRegex(AttributeError, "This object has no __dict__"):
                    self.descr.__get__(val, typ)
                with self.assertRaisesRegex(AttributeError, "This object has no __dict__"):
                    self.descr.__get__(val, None)
                with self.assertRaisesRegex(AttributeError, "This object has no __dict__"):
                    self.descr.__set__(val, {})
                with self.assertRaisesRegex(AttributeError, "This object has no __dict__"):
                    self.descr.__delete__(val)
                with self.assertRaisesRegex(
                    TypeError, r"__dict__ must be set to a dictionary, not a 'int'"
                ):
                    self.descr.__set__(val, 1)
                with self.assertRaisesRegex(
                    TypeError, r"__dict__ must be set to a dictionary, not a 'float'"
                ):
                    self.descr.__set__(val, 2.5)
                with self.assertRaisesRegex(
                    TypeError, r"__dict__ must be set to a dictionary, not a 'str'"
                ):
                    self.descr.__set__(val, "nope")

    def test_readonly_builtin_dict_descriptors_with_inline_values(self):
        # P1-4: SimpleNamespace and module have read-only builtin __dict__
        # descriptors that raise AttributeError before checking value type.
        ns = types.SimpleNamespace(a=1)
        mod = types.ModuleType("iter31a_dummy_mod")

        for obj in (ns, mod):
            with self.subTest(obj_type=type(obj).__name__):
                with self.assertRaisesRegex(AttributeError, "readonly attribute"):
                    self.descr.__set__(obj, 1)
                with self.assertRaisesRegex(AttributeError, "readonly attribute"):
                    self.descr.__set__(obj, 3.5)
                with self.assertRaisesRegex(AttributeError, "readonly attribute"):
                    self.descr.__set__(obj, 2**45)
                with self.assertRaisesRegex(AttributeError, "readonly attribute"):
                    self.descr.__set__(obj, {})
                with self.assertRaisesRegex(AttributeError, "readonly attribute"):
                    self.descr.__delete__(obj)
                self.assertIs(self.descr.__get__(obj, type(obj)), obj.__dict__)

    def test_regular_instance_setdict_still_checks_type(self):
        class C:
            pass
        c = C()
        with self.assertRaisesRegex(TypeError, "not a 'int'"):
            c.__dict__ = 123
        with self.assertRaisesRegex(TypeError, "not a 'float'"):
            c.__dict__ = 3.5
        c.__dict__ = {"ok": 99}
        self.assertEqual(c.ok, 99)


class TestP0_3_AttrgetterClassMutationUAF(unittest.TestCase):
    """P0-3: attrgetter must recheck Py_TYPE(o) == tp before touching tp."""

    def test_descriptor_mutating_class_and_freeing_heap_type(self):
        class TargetB:
            x = "from_B"

        holder = []

        class MutatingDescr:
            def __get__(self, inst, owner=None):
                if inst is None:
                    return self
                inst.__class__ = TargetB
                owner = None
                holder.clear()
                gc.collect()
                return "from_descr"

        ag = operator.attrgetter("x")
        for _ in range(20):
            def make():
                class HeapA:
                    x = MutatingDescr()
                holder.append(HeapA)
                return HeapA(), weakref.ref(HeapA)

            obj, ref_a = make()
            gc.collect()
            self.assertEqual(ag(obj), "from_descr")
            self.assertIs(type(obj), TargetB)
            # Subsequent call on mutated object must see TargetB.x cleanly.
            self.assertEqual(ag(obj), "from_B")
            gc.collect()
            self.assertIsNone(ref_a())

    def test_property_mutating_class_and_freeing_old_type(self):
        class TargetB:
            pass

        holder = []

        def prop_get(self):
            self.__class__ = TargetB
            holder.clear()
            gc.collect()
            return 777

        ag = operator.attrgetter("x")
        for _ in range(20):
            def make():
                class HeapA:
                    x = property(prop_get)
                holder.append(HeapA)
                return HeapA(), weakref.ref(HeapA)

            obj, ref_a = make()
            gc.collect()
            self.assertEqual(ag(obj), 777)
            self.assertIs(type(obj), TargetB)
            gc.collect()
            self.assertIsNone(ref_a())

    def test_getattr_mutating_class_and_collecting_old_type_immediately(self):
        class TargetB:
            x = "B_val"

        holder = []
        ag = operator.attrgetter("x")

        for _ in range(10):
            def make():
                class HeapA:
                    def __getattr__(self, name):
                        self.__class__ = TargetB
                        holder.clear()
                        gc.collect()
                        return "A_getattr"
                holder.append(HeapA)
                return HeapA(), weakref.ref(HeapA)

            obj, ref_a = make()
            gc.collect()
            self.assertEqual(ag(obj), "A_getattr")
            self.assertIsNone(ref_a())
            self.assertEqual(ag(obj), "B_val")

    def test_slot_mismatch_not_cached_after_class_swap(self):
        # Ensure attrgetter does not populate cache for old class when __class__
        # changed during lookup.
        class TargetB:
            def __init__(self):
                self.x = "dict_x"

        class HeapA:
            @property
            def x(self):
                self.__class__ = TargetB
                self.__dict__["x"] = "swapped_x"
                return "first_call"

        ag = operator.attrgetter("x")
        obj = HeapA()
        self.assertEqual(ag(obj), "first_call")
        self.assertEqual(ag(obj), "swapped_x")


class TestP0_4_And_P0_5_SetDictSemantics(unittest.TestCase):
    """P0-4 & P0-5: set.intersection(dict) and set.isdisjoint(dict) exact semantics."""

    def test_intersection_returns_dict_key_representative_bool_int_float(self):
        res = {True}.intersection({1: "v"})
        self.assertEqual(len(res), 1)
        elem = next(iter(res))
        self.assertEqual(elem, 1)
        self.assertIs(type(elem), int)

        res2 = {1}.intersection({1.0: "v", 2: "w"})
        elem2 = next(iter(res2))
        self.assertEqual(elem2, 1.0)
        self.assertIs(type(elem2), float)

    def test_intersection_returns_dict_key_identity_for_unicode_fast_path(self):
        # Even on the Unicode-only fast path (len(set) <= len(dict)), the
        # returned key must be the exact str object from the dict, not the set.
        s_key = "".join(["iter31a_key_", "alpha"])
        d_key = "".join(["iter31a_key_", "alpha"])
        self.assertEqual(s_key, d_key)
        self.assertIsNot(s_key, d_key)

        d = {d_key: 1, "other1": 2, "other2": 3}
        res = {s_key}.intersection(d)
        self.assertEqual(len(res), 1)
        winner = next(iter(res))
        self.assertIs(winner, d_key)
        self.assertIsNot(winner, s_key)

        # Also test split-table dict (instance __dict__).
        class Holder:
            pass
        h = Holder()
        setattr(h, d_key, 10)
        h.extra1 = 20
        h.extra2 = 30
        res_split = {s_key}.intersection(h.__dict__)
        self.assertEqual(len(res_split), 1)
        self.assertIs(next(iter(res_split)), next(k for k in h.__dict__ if k == d_key))

    def test_eq_operand_order_and_hash_invocation(self):
        log = []

        class TrackKey:
            def __init__(self, tag):
                self.tag = tag

            def __hash__(self):
                log.append(("hash", self.tag))
                return 42

            def __eq__(self, other):
                log.append(("eq", self.tag, other.tag))
                return True

        ks = TrackKey("set")
        kd = TrackKey("dict")
        s = {ks}
        d = {kd: "v", "pad1": 1, "pad2": 2}

        log.clear()
        res = s.intersection(d)
        self.assertIs(next(iter(res)), kd)
        self.assertEqual(log, [("hash", "dict"), ("eq", "set", "dict")])

        log.clear()
        self.assertFalse(s.isdisjoint(d))
        self.assertEqual(log, [("hash", "dict"), ("eq", "set", "dict")])

    def test_asymmetric_eq_exception_direction(self):
        class AsymKey:
            def __init__(self, boom):
                self.boom = boom

            def __hash__(self):
                return 12345

            def __eq__(self, other):
                if self.boom:
                    raise ValueError("left_boom")
                return False

        # Upstream iterates dict and probes set -> set_key.__eq__(dict_key).
        s_boom = {AsymKey(True)}
        d_ok = {AsymKey(False): 1, "a": 2, "b": 3}
        with self.assertRaisesRegex(ValueError, "left_boom"):
            s_boom.intersection(d_ok)
        with self.assertRaisesRegex(ValueError, "left_boom"):
            s_boom.isdisjoint(d_ok)

        # Reverse: set_key does not raise, dict_key would raise if called first.
        s_ok = {AsymKey(False)}
        d_boom = {AsymKey(True): 1, "a": 2, "b": 3}
        self.assertEqual(s_ok.intersection(d_boom), set())
        self.assertTrue(s_ok.isdisjoint(d_boom))

    def test_dict_mutation_during_eq_raises_runtime_error(self):
        class MutatingKey:
            def __init__(self, target_dict=None):
                self.target_dict = target_dict

            def __hash__(self):
                return 777

            def __eq__(self, other):
                if self.target_dict is not None:
                    self.target_dict["mutated_key"] = 999
                return False

        # len(s) <= len(d) so pre-fix reversed fast path skipped dict iteration.
        d1 = {}
        d1[MutatingKey()] = 1
        d1["pad1"] = 2
        d1["pad2"] = 3
        s1 = {MutatingKey(d1)}
        with self.assertRaisesRegex(RuntimeError, "dictionary changed size during iteration"):
            s1.intersection(d1)

        d2 = {}
        d2[MutatingKey()] = 1
        d2["pad1"] = 2
        d2["pad2"] = 3
        s2 = {MutatingKey(d2)}
        with self.assertRaisesRegex(RuntimeError, "dictionary changed size during iteration"):
            s2.isdisjoint(d2)

    def test_empty_set_still_hashes_general_dict_keys(self):
        class BoomHash:
            def __init__(self):
                self.armed = False

            def __hash__(self):
                if self.armed:
                    raise ZeroDivisionError("hash boom")
                return 1

        bh = BoomHash()
        d = {bh: 1}
        bh.armed = True
        with self.assertRaisesRegex(ZeroDivisionError, "hash boom"):
            set().intersection(d)
        with self.assertRaisesRegex(ZeroDivisionError, "hash boom"):
            set().isdisjoint(d)

    def test_custom_key_in_set_against_unicode_dict_raises_in_dict_order(self):
        # Set contains a custom key matching an earlier dict key's hash and
        # raising, plus an exact str matching a later dict key. Dict iteration
        # order must be respected (exception raised, not early False).
        class StrCollidingBoom:
            def __hash__(self):
                return hash("first")

            def __eq__(self, other):
                if other == "first":
                    raise RuntimeError("collided_first")
                return False

        d = {"first": 1, "second": 2, "third": 3}
        s = {StrCollidingBoom(), "second"}
        with self.assertRaisesRegex(RuntimeError, "collided_first"):
            s.isdisjoint(d)
        with self.assertRaisesRegex(RuntimeError, "collided_first"):
            s.intersection(d)


class TestP0_6_And_P1_6_GenErrorUnwindAndOrder(unittest.TestCase):
    """P0-6 & P1-6: generator_return_kind corruption on error unwind & LIFO cleanup."""

    def _make_parked_finalizer_gen(self, finalizer_events, other_gen):
        class ParkedFinalizer:
            def __del__(self):
                finalizer_events.append(next(other_gen))

        def park_and_raise():
            # Writing caller's f_locals while caller waits parks the displaced
            # ParkedFinalizer so it is cleared in _PyFrame_ClearExceptCode and
            # drained during _PyEval_ProcessError.
            sys._getframe(1).f_locals["x"] = None
            raise ValueError("gen_error_expected")

        def bad_gen():
            x = ParkedFinalizer()
            yield 0
            park_and_raise()

        return bad_gen()

    def test_finalizer_advancing_other_gen_during_tuple_any_all_list_next(self):
        for consumer_name, consumer in [
            ("tuple", tuple),
            ("any", any),
            ("all_truthy", lambda g: all(g)),
            ("list", list),
        ]:
            with self.subTest(consumer=consumer_name):
                def helper():
                    yield "a"
                    yield "b"

                h = helper()
                events = []

                class ParkedFinalizer:
                    def __del__(self):
                        events.append(next(h))

                def park_and_raise():
                    sys._getframe(1).f_locals["x"] = None
                    raise ValueError("expected_err")

                def gen():
                    x = ParkedFinalizer()
                    # For `all`, first yield must be truthy so it advances to raise.
                    yield (1 if consumer_name == "all_truthy" else 0)
                    park_and_raise()

                with self.assertRaisesRegex(ValueError, "expected_err"):
                    consumer(gen())
                self.assertEqual(events, ["a"])

    def test_finalizer_advancing_other_gen_during_next(self):
        def helper():
            yield 100
            yield 200

        h = helper()
        events = []

        class ParkedFinalizer:
            def __del__(self):
                events.append(next(h))

        def park_and_raise():
            sys._getframe(1).f_locals["x"] = None
            raise KeyError("next_expected")

        def gen():
            x = ParkedFinalizer()
            yield 1
            park_and_raise()

        g = gen()
        self.assertEqual(next(g), 1)
        with self.assertRaises(KeyError):
            next(g)
        self.assertEqual(events, [100])

    def test_drain_to_tuple_stack_buffer_error_closes_in_reverse_lifo_order(self):
        # P1-6: Stack buffer (<= 8 items) error cleanup must match spilled list
        # (> 8 items) and sequence-tuple LIFO order: [n-1, ..., 1, 0].
        for count in (1, 3, 8, 10):
            with self.subTest(count=count):
                closed = []

                class TrackClose:
                    def __init__(self, idx):
                        self.idx = idx

                    def __del__(self):
                        closed.append(self.idx)

                def g():
                    for i in range(count):
                        yield TrackClose(i)
                    raise RuntimeError("abort_drain")

                with self.assertRaisesRegex(RuntimeError, "abort_drain"):
                    tuple(g())
                self.assertEqual(closed, list(range(count - 1, -1, -1)))


class TestP0_7_And_P1_5_VectorcallDict(unittest.TestCase):
    """P0-7 & P1-5: PyObject_VectorcallDict post-alloc revalidation & borrow scope."""

    def test_mutating_allocator_grow_shrink_clear_small_and_large(self):
        def py_callee(*args, **kwargs):
            return (args, dict(kwargs))

        # Test value-native Python function and C dict constructor across
        # grow, shrink, clear on PYMEM_DOMAIN_OBJ (PyTuple_New) and PYMEM_DOMAIN_MEM (vbuf).
        for mode in ("grow", "shrink", "clear"):
            with self.subTest(mode=mode, size="small_obj"):
                # Clear tuple freelist so PyTuple_New(7) hits PYMEM_DOMAIN_OBJ.
                kw = {
                    "a": 1, "drop_me": 2.5, "c": 10**6,
                    "d": 4, "e": 5.5, "f": 6, "g": 7,
                }
                gc.collect()
                (res_args, res_kw), triggered = _testcapi.iter31a_vectorcall_dict_mutating_alloc(
                    py_callee, (10, 20), kw, mode, "obj"
                )
                self.assertEqual(triggered, 1)
                self.assertEqual(res_args, (10, 20))
                self.assertEqual(res_kw, kw)

            with self.subTest(mode=mode, size="large_heap_vbuf_mem"):
                # > 16 total args forces heap PyMem_Malloc(vbuf) on PYMEM_DOMAIN_MEM.
                kw = {f"k{i}": i + 0.5 for i in range(20)}
                kw["drop_me"] = 999999
                (res_args, res_kw), triggered = _testcapi.iter31a_vectorcall_dict_mutating_alloc(
                    py_callee, (1, 2), kw, mode, "mem"
                )
                self.assertEqual(triggered, 1)
                self.assertEqual(res_args, (1, 2))
                self.assertEqual(res_kw, kw)

            with self.subTest(mode=mode, size="c_callee_dict_obj"):
                # > 20 kwargs bypasses tuple freelist unconditionally on PYMEM_DOMAIN_OBJ.
                kw = {f"x{i}": i for i in range(21)}
                kw["drop_me"] = 3.5
                res, triggered = _testcapi.iter31a_vectorcall_dict_mutating_alloc(
                    dict, (), kw, mode, "obj"
                )
                self.assertEqual(triggered, 1)
                self.assertEqual(res, kw)

    def test_direct_object_vectorcall_opens_borrow_scope(self):
        # P1-5: Calling PyObject_VectorcallDict in a native loop on an
        # object-vectorcall callee that borrows inline scalars must release
        # borrow entries on each call (delta == 0), for exact dict, dict
        # subclass, and NULL kwargs.
        class DictSub(dict):
            pass

        lst_inline = [2**40, 3.5]
        for label, kw in [
            ("exact_dict", {"a": 1, "b": 2.5}),
            ("dict_subclass", DictSub(a=1, b=2.5)),
            ("no_kwargs", None),
        ]:
            with self.subTest(label=label):
                delta = _testcapi.iter31a_vectorcall_dict_borrow_loop(
                    _testinternalcapi.borrow_depth, lst_inline, kw, 500
                )
                self.assertEqual(delta, 0)


class TestP0_8_CellRawInlineScalars(unittest.TestCase):
    """P0-8: legacy PyCell_GET + PyCell_SET + Py_XDECREF on inline scalars."""

    def test_cell_raw_replace_heap_int51_float_and_interleaved(self):
        # Run repeatedly to catch any borrow-scope double-free / UAF cleanly.
        for _ in range(50):
            self.assertTrue(_testcapi.iter31a_test_cell_raw_inline_scalars())


class TestP0_15_ConverttupleTemporaryTupleLifetime(unittest.TestCase):
    """P0-15: converttuple must keep temporary tuple alive for borrowed heap items."""

    def test_non_tuple_sequence_yielding_fresh_heap_objects_OO(self):
        class FreshHeapSeq:
            def __len__(self):
                return 2

            def __getitem__(self, idx):
                if idx == 0:
                    return ["fresh_list", idx, 10**30]
                if idx == 1:
                    return {"fresh_dict": "value_" + str(idx)}
                raise IndexError(idx)

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            for _ in range(30):
                a, b = _testcapi.iter31a_parse_nested_tuple_seq("OO", FreshHeapSeq())
                self.assertEqual(a, ["fresh_list", 0, 10**30])
                self.assertEqual(b, {"fresh_dict": "value_1"})

    def test_non_tuple_sequence_yielding_fresh_string_is(self):
        class FreshIntStrSeq:
            def __len__(self):
                return 2

            def __getitem__(self, idx):
                if idx == 0:
                    return 424242
                if idx == 1:
                    return "".join(["dynamic_", "heap_", "string_", str(idx)])
                raise IndexError(idx)

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            for _ in range(30):
                n, s = _testcapi.iter31a_parse_nested_tuple_seq("is", FreshIntStrSeq())
                self.assertEqual(n, 424242)
                self.assertEqual(s, "dynamic_heap_string_1")

    def test_parse_then_churn_nested_fresh_heap_seq(self):
        class FreshHeapSeq:
            def __len__(self):
                return 2

            def __getitem__(self, idx):
                if idx == 0:
                    return [1, 2, 3, 4]
                if idx == 1:
                    return {"k": "v"}
                raise IndexError(idx)

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            delta, values = _testinternalcapi.parse_then_churn("(OO)", (FreshHeapSeq(),))
        self.assertGreaterEqual(delta, 1)
        self.assertEqual(values, ([1, 2, 3, 4], {"k": "v"}))


if __name__ == "__main__":
    unittest.main()
