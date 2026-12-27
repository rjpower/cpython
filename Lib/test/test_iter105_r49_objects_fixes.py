"""Regression tests for Iter 105 Track 105B (Round 49 Objects/** fixes).

Covers:
- R49-O03: Objects/dictobject.c (compare_unicode_generic) — str subclass
  inheriting object.__eq__ still compares equal to exact str keys.
- R49-O04: Objects/dictobject.c (dict_tuple_is_leaf, dict_tuple_leaf_hash,
  dict_tuple_leaf_eq) — int/str subclasses inheriting object.__eq__ and
  object.__hash__ must not be treated as identity-only tuple leaves.
- R49-O05: Objects/dictobject.c (dict_equal_lock_held) — split-table equality
  iterates by key-table index so deleting a visited key in __eq__ does not
  skip the next entry.
- R49-O01 & R49-O02 / R49-N03: Objects/typeobject.c (call_legacy_del,
  subtype_dealloc, subtype_inline_leaf_dealloc) — weakrefs created during
  tp_del do not fire callbacks on the second dealloc pass, and mutating
  self.__class__ inside tp_del to a class with __del__ or to an inline-leaf
  class neither runs the new class's __del__ nor leaks legacy_del_ran.
- R49-N02 (Part 2): Objects/typeobject.c & Objects/dictobject.c — do not hold
  _PyTypeMutation_Begin across str-subclass __eq__ in type dict writes or
  across type watcher callbacks, while preserving post-write cache invalidation.
- R49-O09: Objects/tupleobject.c (PyTuple_SetValue / _PyTuple_ReplaceTakeValue)
  — GC-track previously untracked tuples when a GC-capable item is stored.
"""

import ctypes
import gc
import os
import sys
import threading
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


# Helper to craft hash collisions for 2-tuples matching CPython's xxHash tuple hash.
_P1 = 11400714785074694791
_P2 = 14029467366897019727
_P5 = 2870177450012600261
_MASK = (1 << 64) - 1
_INV_P1 = pow(_P1, -1, 1 << 64)
_INV_P2 = pow(_P2, -1, 1 << 64)


def _rotl64(x, r):
    return ((x << r) | (x >> (64 - r))) & _MASK


def _rotr64(x, r):
    return ((x >> r) | (x << (64 - r))) & _MASK


def _step_hash(acc, lane):
    return (_rotl64((acc + (lane & _MASK) * _P2) & _MASK, 31) * _P1) & _MASK


def _solve_lane(acc_before, target_acc):
    lane = (((_rotr64((target_acc * _INV_P1) & _MASK, 31) - acc_before) & _MASK) * _INV_P2) & _MASK
    return lane - (1 << 64) if lane >= (1 << 63) else lane


class TestDictStrSubclassObjectEq(unittest.TestCase):
    def test_str_subclass_with_object_eq_in_unicode_dict(self):
        # R49-O03: compare_unicode_generic must not treat str subclasses with
        # object.__eq__ as unequal to exact str keys.
        class S(str):
            __lt__ = object.__lt__
            __le__ = object.__le__
            __eq__ = object.__eq__
            __ne__ = object.__ne__
            __gt__ = object.__gt__
            __ge__ = object.__ge__
            __hash__ = str.__hash__

        k = S("alpha")
        d = {"alpha": 1}
        self.assertEqual(hash(k), hash("alpha"))
        self.assertTrue("alpha" == k)
        self.assertTrue(k == "alpha")
        self.assertIn(k, d)
        self.assertEqual(d.get(k), 1)
        self.assertEqual(d[k], 1)
        d[k] = 2
        self.assertEqual(len(d), 1)
        self.assertEqual(list(d.items()), [("alpha", 2)])
        self.assertEqual(d.setdefault(k, 99), 2)
        self.assertEqual(d.pop(k), 2)
        self.assertEqual(len(d), 0)

    def test_str_subclass_with_object_eq_in_split_dict(self):
        class S(str):
            __eq__ = object.__eq__
            __hash__ = str.__hash__

        class Holder:
            def __init__(self):
                self.a = 10
                self.b = 20

        h = Holder()
        d = vars(h)
        k = S("a")
        self.assertIn(k, d)
        self.assertEqual(d[k], 10)
        d[k] = 30
        self.assertEqual(h.a, 30)
        self.assertEqual(len(d), 2)

    def test_non_str_object_eq_hash_collision_still_unequal(self):
        h = hash("collide")

        class NonStr:
            __eq__ = object.__eq__

            def __hash__(self):
                return h

        k = NonStr()
        d = {"collide": 1}
        self.assertNotIn(k, d)
        self.assertIsNone(d.get(k))


class TestDictTupleLeafObjectEq(unittest.TestCase):
    def _run_collision_lookup(self, lookup_elem0, stored_elem0, uncached=False):
        lk = (lookup_elem0, 0)
        target_acc = (hash(lk) - (2 ^ (_P5 ^ 3527539))) & _MASK
        lane1 = _solve_lane(_step_hash(_P5, hash(stored_elem0)), target_acc)

        flag = False

        class Match0:
            def __hash__(self):
                return lane1

            def __eq__(self, other):
                return flag and (other == 0)

        st = (stored_elem0, Match0())
        self.assertEqual(hash(st), hash(lk))
        d = {st: "FIRST", lk: "SECOND"}
        flag = True

        def lookup(mapping, elem0):
            res = None
            for _ in range(80):
                k = (elem0, 0) if uncached else lk
                res = mapping[k]
            return res

        return lookup(d, lookup_elem0)

    def test_int_subclass_object_eq_as_lookup_key(self):
        # R49-O04 exact repro (cached and uncached tuple hashes).
        class I(int):
            __lt__ = object.__lt__
            __le__ = object.__le__
            __eq__ = object.__eq__
            __ne__ = object.__ne__
            __gt__ = object.__gt__
            __ge__ = object.__ge__
            __hash__ = object.__hash__

        self.assertEqual(self._run_collision_lookup(I(42), 42, uncached=False), "FIRST")
        self.assertEqual(self._run_collision_lookup(I(42), 42, uncached=True), "FIRST")

    def test_int_subclass_object_eq_as_stored_key(self):
        # Reverse direction: exact int lookup key vs stored I(42) (exercises dict_tuple_leaf_eq btp).
        class I(int):
            __eq__ = object.__eq__
            __hash__ = object.__hash__

        self.assertEqual(self._run_collision_lookup(42, I(42), uncached=False), "FIRST")
        self.assertEqual(self._run_collision_lookup(42, I(42), uncached=True), "FIRST")

    def test_str_subclass_object_eq_both_directions(self):
        class S(str):
            __eq__ = object.__eq__
            __hash__ = object.__hash__

        self.assertEqual(self._run_collision_lookup(S("hello"), "hello", uncached=False), "FIRST")
        self.assertEqual(self._run_collision_lookup(S("hello"), "hello", uncached=True), "FIRST")
        self.assertEqual(self._run_collision_lookup("hello", S("hello"), uncached=False), "FIRST")
        self.assertEqual(self._run_collision_lookup("hello", S("hello"), uncached=True), "FIRST")

    def test_plain_identity_leaf_tuple_lookup(self):
        class Token:
            pass

        t1, t2 = Token(), Token()
        d = {(t1, 1, "a"): "one", (t2, 1, "a"): "two"}
        for _ in range(80):
            self.assertEqual(d[(t1, 1, "a")], "one")
            self.assertEqual(d[(t2, 1, "a")], "two")


class TestDictEqualSplitTableMutation(unittest.TestCase):
    def test_split_table_delete_during_eq_does_not_skip_next_entry(self):
        # R49-O05 exact repro.
        class X:
            def __eq__(self, other):
                del d["x"]
                return True

            __hash__ = None

        class C:
            def __init__(self):
                self.x = X()
                self.y = 1
                self.z = 2

        o = C()
        d = vars(o)
        b = {"x": 0, "y": 99, "z": 2}
        self.assertFalse(d == b)

    def test_split_table_delete_during_eq_when_rest_equal(self):
        class X:
            def __eq__(self, other):
                del d["x"]
                return True

            __hash__ = None

        class C:
            def __init__(self):
                self.x = X()
                self.y = 1
                self.z = 2

        o = C()
        d = vars(o)
        b = {"x": 0, "y": 1, "z": 2}
        self.assertTrue(d == b)

    def test_split_table_converts_to_combined_during_eq(self):
        class X:
            def __eq__(self, other):
                d[123] = "non-str"
                return True

            __hash__ = None

        class C:
            def __init__(self):
                self.x = X()
                self.y = 1
                self.z = 2

        o = C()
        d = vars(o)
        b = {"x": 0, "y": 99, "z": 2}
        self.assertFalse(d == b)

    def test_split_table_clear_during_eq(self):
        class X:
            def __eq__(self, other):
                d.clear()
                return True

            __hash__ = None

        class C:
            def __init__(self):
                self.x = X()
                self.y = 1

        o = C()
        d = vars(o)
        b = {"x": 0, "y": 99}
        self.assertTrue(d == b)


class TestLegacyDelWeakrefsAndClassChange(unittest.TestCase):
    def test_weakref_created_in_tp_del_does_not_fire_callback(self):
        # R49-O01: weakrefs created inside tp_del must be cleared without callbacks.
        refs = []
        log = []

        @_testcapi.with_tp_del
        class A:
            def __tp_del__(self):
                refs.append(weakref.ref(self, lambda r: log.append("callback")))

        a = A()
        del a
        for _ in range(50):
            pass
        gc.collect()
        self.assertEqual(log, [])
        self.assertEqual(len(refs), 1)
        self.assertIsNone(refs[0]())

    def test_weakref_created_in_tp_del_with_class_change_to_plain_leaf(self):
        # Sibling corner case: weakref created in tp_del AND self.__class__ = Plain
        # (subtype_inline_leaf_dealloc) must neither fire callback nor leak legacy_del_ran.
        refs = []
        log = []
        del_log = []

        class Plain:
            pass

        @_testcapi.with_tp_del
        class A:
            def __tp_del__(self):
                del_log.append("tp_del")
                if len(del_log) == 1:
                    refs.append(weakref.ref(self, lambda r: log.append("callback")))
                    self.__class__ = Plain

        pool = [A() for _ in range(32)]
        a = pool.pop()
        addr = id(a)
        del a
        gc.collect()
        self.assertEqual(log, [])
        self.assertEqual(len(refs), 1)
        self.assertIsNone(refs[0]())
        self.assertEqual(len(del_log), 1)

        # Ensure legacy_del_ran was cleared so reused address still runs __tp_del__.
        kept = []
        reused = False
        for _ in range(4000):
            c = A()
            if id(c) == addr:
                reused = True
                before = len(del_log)
                del c
                self.assertEqual(len(del_log) - before, 1)
                break
            kept.append(c)
        self.assertTrue(reused, "expected allocator address reuse")
        kept.clear()
        pool.clear()

    def test_class_change_in_tp_del_does_not_run_new_del_or_resurrect(self):
        # R49-O02 & R49-N03: changing self.__class__ inside tp_del to a class
        # with __del__ must not invoke the new class's __del__ or resurrect self.
        log = []
        rescued = []

        class WithFinalizer:
            def __del__(self):
                log.append("WithFinalizer.__del__")
                rescued.append(self)

        @_testcapi.with_tp_del
        class Legacy:
            def __tp_del__(self):
                log.append("Legacy.__tp_del__")
                self.__class__ = WithFinalizer

        obj = Legacy()
        del obj
        gc.collect()
        self.assertEqual(log, ["Legacy.__tp_del__"])
        self.assertEqual(len(rescued), 0)

    def test_class_change_in_tp_del_with_weakref_and_new_del(self):
        refs = []
        log = []

        class WithFinalizer:
            def __del__(self):
                log.append("WithFinalizer.__del__")

        @_testcapi.with_tp_del
        class Legacy:
            def __tp_del__(self):
                refs.append(weakref.ref(self, lambda r: log.append("callback")))
                self.__class__ = WithFinalizer

        obj = Legacy()
        del obj
        gc.collect()
        self.assertEqual(log, [])
        self.assertEqual(len(refs), 1)
        self.assertIsNone(refs[0]())


class TestTypeMutationDepthAndCacheCoherence(unittest.TestCase):
    def test_evilstr_eq_in_type_set_doc_and_fork(self):
        # R49-N02 exact repro: setattr(A, "__doc__", "new") must not hold
        # mutation_depth across EvilStr.__eq__.
        class Unrelated:
            pass

        ready = threading.Event()
        release = threading.Event()
        armed = False
        inside = []

        class EvilStr(str):
            def __hash__(self):
                return str.__hash__(self)

            def __eq__(self, other):
                if armed and not ready.is_set():
                    inside.append(_testcapi.type_assign_version(Unrelated))
                    ready.set()
                    release.wait(timeout=5.0)
                return str.__eq__(self, other)

        A = type("A", (), {EvilStr("__doc__"): "orig"})
        armed = True

        t = threading.Thread(target=lambda: setattr(A, "__doc__", "new"))
        t.start()
        try:
            self.assertTrue(ready.wait(timeout=5.0))
            if hasattr(os, "fork"):
                r, w = os.pipe()
                pid = os.fork()
                if pid == 0:
                    os.close(r)
                    class ChildCls:
                        pass
                    cv = _testcapi.type_assign_version(ChildCls)
                    os.write(w, str(cv).encode())
                    os.close(w)
                    os._exit(0)
                os.close(w)
                _, status = os.waitpid(pid, 0)
                child_v = os.read(r, 64).decode()
                os.close(r)
                self.assertEqual(status, 0)
                self.assertEqual(child_v, "1")
        finally:
            release.set()
            t.join()

        self.assertEqual(inside, [1])
        self.assertEqual(A.__doc__, "new")
        class After:
            pass
        self.assertEqual(_testcapi.type_assign_version(After), 1)

    def test_evilstr_eq_in_all_type_mutators_and_retag_coherence(self):
        # Verify mutation_depth == 0 inside EvilStr.__eq__ across all type
        # attribute mutators AND verify that if EvilStr.__eq__ re-reads and
        # re-tags the mutated class mid-write, post-write invalidation still
        # ensures both the class and its subclasses see the new attribute value!
        cases = [
            ("x", "orig", "new", True, lambda cls, v: setattr(cls, "x", v), lambda cls: cls.x),
            ("__doc__", "orig", "new", False, lambda cls, v: setattr(cls, "__doc__", v), lambda cls: cls.__doc__),
            ("__module__", "m1", "m2", False, lambda cls, v: setattr(cls, "__module__", v), lambda cls: cls.__module__),
            ("__type_params__", (), (1,), False, lambda cls, v: setattr(cls, "__type_params__", v), lambda cls: cls.__type_params__),
            ("__annotations__", {"a": int}, {"b": str}, False, lambda cls, v: setattr(cls, "__annotations__", v), lambda cls: cls.__annotations__),
            ("__abstractmethods__", frozenset(), frozenset({"m"}), False, lambda cls, v: setattr(cls, "__abstractmethods__", v), lambda cls: cls.__abstractmethods__),
        ]

        for attr, orig, new, inherited, mutator, reader in cases:
            with self.subTest(attr=attr):
                armed = False
                observed_unrelated = []
                observed_mid_read = []
                A = None
                Child = None

                class Unrelated:
                    pass

                class EvilStr(str):
                    def __hash__(self):
                        return str.__hash__(self)

                    def __eq__(self, other):
                        nonlocal armed
                        if armed:
                            armed = False
                            observed_unrelated.append(
                                _testcapi.type_assign_version(Unrelated)
                            )
                            # Re-read and re-tag Child (and therefore A) mid-mutation!
                            observed_mid_read.append(reader(A))
                            _testcapi.type_assign_version(Child)
                        return str.__eq__(self, other)

                A = type("A", (), {EvilStr(attr): orig})

                class Child(A):
                    pass

                # Prime type cache on A and Child before mutation.
                self.assertEqual(reader(A), orig)
                if inherited:
                    self.assertEqual(reader(Child), orig)

                armed = True
                mutator(A, new)
                armed = False

                self.assertTrue(observed_unrelated)
                self.assertTrue(all(v == 1 for v in observed_unrelated))
                # Post-write invalidation must prevent stale cached orig values!
                for _ in range(50):
                    self.assertEqual(reader(A), new)
                    if inherited:
                        self.assertEqual(reader(Child), new)

    def test_type_watchers_many_subclasses_heap_growth(self):
        # Exercises the >16 watched subclasses growth path in
        # _PyType_Modified_Unlocked() and verifies post-order watcher delivery.
        class Root:
            x = 1

        children = [type(f"Child{i}", (Root,), {}) for i in range(24)]
        # Prime version tags on Root and all children.
        for c in children:
            self.assertEqual(c.x, 1)

        wid = _testcapi.add_type_watcher(0)
        try:
            _testcapi.watch_type(wid, Root)
            for c in children:
                _testcapi.watch_type(wid, c)
            Root.x = 2
            events = _testcapi.get_type_modified_events()
            self.assertEqual(len(events), 25)
            self.assertIs(events[-1], Root)
            self.assertEqual(set(events[:-1]), set(children))
            for c in children:
                self.assertEqual(c.x, 2)
        finally:
            _testcapi.clear_type_watcher(wid)

    def test_property_reinit_watcher_sees_zero_mutation_depth(self):
        # Re-initializing a property invalidates internal caches on non-static
        # types via _PyType_InvalidateAllNonStaticTypes() without emitting
        # spurious user PyType_Watch callbacks (matching upstream CPython),
        # while keeping watched classes' version tags armed so subsequent
        # class mutations notify watchers with mutation_depth == 0.
        p = property(lambda self: "old")

        class Owner:
            val = p

        class Unrelated:
            pass

        inst = Owner()
        for _ in range(20):
            self.assertEqual(inst.val, "old")

        observed_unrelated = []
        observed_mid_vals = []
        prev_hook = sys.unraisablehook

        def hook(unraisable):
            observed_unrelated.append(_testcapi.type_assign_version(Unrelated))
            # Re-reading inst.val re-tags Owner mid-watcher!
            observed_mid_vals.append(inst.val)

        wid = _testcapi.add_type_watcher(1)
        try:
            _testcapi.watch_type(wid, Owner)
            sys.unraisablehook = hook
            p.__init__(lambda self: "new")
            self.assertEqual(observed_unrelated, [])
            self.assertEqual(observed_mid_vals, [])
            for _ in range(50):
                self.assertEqual(inst.val, "new")
            # Owner's version tag remained armed: a real class mutation fires
            # the watcher cleanly with mutation_depth == 0.
            Owner.other = 1
        finally:
            sys.unraisablehook = prev_hook
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(observed_unrelated, [1])
        self.assertEqual(observed_mid_vals, ["new"])


class TestTupleSetItemGCTracking(unittest.TestCase):
    def _make_cycle_and_check_collected(self, make_tuple_ptr):
        api = ctypes.pythonapi
        O = ctypes.py_object
        setitem = api.PyTuple_SetItem
        setitem.argtypes = [ctypes.c_void_p, ctypes.c_ssize_t, O]
        setitem.restype = ctypes.c_int

        class L(list):
            pass

        gc.collect()
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            x = L()
            r = weakref.ref(x)
            p = make_tuple_ptr()
            api.Py_IncRef(O(x))
            rc = setitem(p, 0, x)
            self.assertEqual(rc, 0)
            t = ctypes.cast(p, O).value
            x.append(t)
            api.Py_DecRef(O(t))
            del t, x
            gc.collect()
            self.assertIsNone(r())
        finally:
            if was_enabled:
                gc.enable()

    def test_setitem_on_concat_primitive_tuple_tracks_for_gc(self):
        # R49-O09 exact repro.
        api = ctypes.pythonapi
        O = ctypes.py_object
        concat = api.PySequence_Concat
        concat.argtypes = [O, O]
        concat.restype = ctypes.c_void_p
        self._make_cycle_and_check_collected(lambda: concat((1,), (2,)))

    def test_setitem_on_repeat_primitive_tuple_tracks_for_gc(self):
        api = ctypes.pythonapi
        O = ctypes.py_object
        repeat = api.PySequence_Repeat
        repeat.argtypes = [O, ctypes.c_ssize_t]
        repeat.restype = ctypes.c_void_p
        self._make_cycle_and_check_collected(lambda: repeat((1,), 2))

    def test_setitem_on_slice_primitive_tuple_tracks_for_gc(self):
        api = ctypes.pythonapi
        O = ctypes.py_object
        getslice = api.PySequence_GetSlice
        getslice.argtypes = [O, ctypes.c_ssize_t, ctypes.c_ssize_t]
        getslice.restype = ctypes.c_void_p
        self._make_cycle_and_check_collected(lambda: getslice((1, 2, 3), 0, 2))

    def test_setitem_nested_untracked_tuples_cycle_collected(self):
        # Storing an untracked exact tuple into another untracked exact tuple
        # via PyTuple_SetItem, then mutating the inner tuple to complete a cycle.
        api = ctypes.pythonapi
        O = ctypes.py_object
        concat = api.PySequence_Concat
        concat.argtypes = [O, O]
        concat.restype = ctypes.c_void_p
        setitem = api.PyTuple_SetItem
        setitem.argtypes = [ctypes.c_void_p, ctypes.c_ssize_t, O]
        setitem.restype = ctypes.c_int

        class L(list):
            pass

        gc.collect()
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            x = L()
            r = weakref.ref(x)
            p_outer = concat((1,), (2,))
            p_inner = concat((3,), (4,))
            # Store p_inner (stealing its sole ref) into p_outer.
            inner_obj = ctypes.cast(p_inner, O).value
            self.assertEqual(setitem(p_outer, 0, inner_obj), 0)
            del inner_obj
            # Now store x into p_inner (uniquely referenced by p_outer).
            api.Py_IncRef(O(x))
            self.assertEqual(setitem(p_inner, 0, x), 0)
            outer_obj = ctypes.cast(p_outer, O).value
            x.append(outer_obj)
            api.Py_DecRef(O(outer_obj))
            del outer_obj, x
            gc.collect()
            self.assertIsNone(r())
        finally:
            if was_enabled:
                gc.enable()


if __name__ == "__main__":
    unittest.main()
