"""Tests for Iter 82 Track C:
- Headerless GC flat open-addressed gc_refs_table (ob_gc_refs >= 255 overflow,
  table growth, MRU cache hits/misses, unreachable cycles, and OOM resilience)
- Inline 2-digit PyLong fast path in _PyValue_FromObjectBorrow_inline across
  compact/2-digit/int51/3-digit boundaries
- PySet_Add borrow-pinning cleanup for new vs duplicate inline scalars and
  custom __hash__/__eq__ keys
"""

import ctypes
import gc
import sys
import unittest
import weakref
from test import support
from test.support import import_helper


class _CycleNode:
    __slots__ = ("refs", "__weakref__")

    def __init__(self):
        self.refs = []


class _ResurrectNode:
    __slots__ = ("refs", "__weakref__")
    kept = []

    def __init__(self):
        self.refs = []

    def __del__(self):
        self.kept.append(self)


class _IntSubclass(int):
    pass


class HeaderlessGCRefsOverflowTests(unittest.TestCase):

    def test_gc_traversal_reachable_high_refcount(self):
        # Exercises ob_gc_refs >= 255 overflow, flat table growth (>64 entries),
        # and back-to-back MRU hits (identical adjacent elements in each list).
        prev = []
        chain = [prev]
        for n in range(1, 360):
            cur = [prev] * n
            chain.append(cur)
            prev = cur
        # Mix non-adjacent references to exercise MRU misses + linear probing.
        hub = []
        for idx in range(250, 360):
            hub.append(chain[idx])
        gc.collect()
        self.assertEqual(len(chain), 360)
        self.assertIs(chain[300][0], chain[299])
        self.assertEqual(len(hub), 110)

    def test_single_self_cycle_above_overflow_threshold(self):
        # Single unreachable node with >255 self-references (exact 255, 256, 400).
        for count in (254, 255, 256, 400):
            with self.subTest(count=count):
                node = _CycleNode()
                node.refs = [node] * count
                ref = weakref.ref(node)
                del node
                gc.collect()
                self.assertIsNone(ref())

    def test_multi_node_cycle_forces_gc_refs_table_growth(self):
        # >100 distinct unreachable objects each with >=260 internal references:
        # forces flat table growth 64 -> 128 -> 256 while every node's net
        # external refcount must drop to exactly 0.
        n_nodes = 140
        nodes = [_CycleNode() for _ in range(n_nodes)]
        wrefs = [weakref.ref(nd) for nd in nodes]
        # Build dense internal cycles: each node gets 260 internal refs from
        # two neighbors (both consecutive MRU hits and alternating MRU misses).
        for i, nd in enumerate(nodes):
            nxt = nodes[(i + 1) % n_nodes]
            alt = nodes[(i + 7) % n_nodes]
            nd.refs = [nxt] * 200 + [alt] * 60
        del nodes, nd, nxt, alt
        gc.collect()
        alive = sum(1 for r in wrefs if r() is not None)
        self.assertEqual(alive, 0)

    def test_mixed_reachable_and_unreachable_overflow_boundary(self):
        # Mix objects at refcounts 254, 255, 256, 320 where half are rooted
        # and half form an isolated unreachable cycle.
        rooted = []
        dead_wrefs = []
        for fanin in (254, 255, 256, 320):
            live = _CycleNode()
            live.refs = [live] * fanin
            rooted.append(live)

            dead_a = _CycleNode()
            dead_b = _CycleNode()
            dead_a.refs = [dead_b] * fanin
            dead_b.refs = [dead_a] * fanin
            dead_wrefs.append(weakref.ref(dead_a))
            dead_wrefs.append(weakref.ref(dead_b))
            del dead_a, dead_b

        gc.collect()
        self.assertEqual(len(rooted), 4)
        for wr in dead_wrefs:
            self.assertIsNone(wr())

    def test_resurrection_cycle_above_overflow_threshold(self):
        # Post-finalizer resurrection re-runs deduce_unreachable_vec() with
        # held_ref=True on objects whose refcounts exceed 255.
        _ResurrectNode.kept.clear()
        try:
            a = _ResurrectNode()
            b = _CycleNode()
            a.refs = [b] * 280
            b.refs = [a] * 280
            wa = weakref.ref(a)
            wb = weakref.ref(b)
            del a, b
            gc.collect()
            self.assertEqual(len(_ResurrectNode.kept), 1)
            self.assertIsNotNone(wa())
            self.assertIsNotNone(wb())
            # Drop resurrected reference and collect again.
            _ResurrectNode.kept.clear()
            gc.collect()
            self.assertIsNone(wa())
            self.assertIsNone(wb())
        finally:
            _ResurrectNode.kept.clear()

    def test_gc_refs_table_oom_resilience(self):
        # Inject OOM into PYMEM_DOMAIN_RAW during gc.collect() while both
        # initial gc_refs_table allocation (64) and growth (64 -> 128) occur.
        # Collection must not crash, leak, or leave ob_gc_refs/COLLECTING dirty,
        # and a subsequent collection must collect the cycle cleanly.
        _testcapi = import_helper.import_module("_testcapi")
        if not hasattr(_testcapi, "set_nomemory"):
            self.skipTest("requires _testcapi.set_nomemory")

        # Keep 80 overflowed objects alive so gc_refs_grow hits both initial
        # alloc and 64->128 resize, plus an unreachable overflow cycle.
        anchors = []
        for _ in range(80):
            nd = _CycleNode()
            nd.refs = [nd] * 265
            anchors.append(nd)

        dead = _CycleNode()
        dead.refs = [dead] * 270
        dead_ref = weakref.ref(dead)
        del dead

        # Fail the 0th, 1st, 2nd raw allocations during gc.collect() in turn.
        for fail_at in range(4):
            _testcapi.set_nomemory(fail_at, fail_at + 1)
            try:
                gc.collect()
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

        # After hooks are removed, GC state must be clean and collect `dead`.
        gc.collect()
        self.assertIsNone(dead_ref())
        self.assertEqual(len(anchors), 80)


class TwoDigitInt51FastPathTests(unittest.TestCase):

    BOUNDARY_VALUES = (
        -(1 << 100),
        -(1 << 60) - 1,
        -(1 << 60),
        -(1 << 60) + 1,
        -(1 << 50) - 1,   # 2-digit, just below int51 min (boxed)
        -(1 << 50),       # 2-digit, exact Py_INT_MIN (inline)
        -(1 << 50) + 1,   # 2-digit, inline
        -(1 << 30) - 1,   # 2-digit, inline
        -(1 << 30),       # 2-digit boundary, inline
        -(1 << 30) + 1,   # compact 1-digit, inline
        -1,
        0,
        1,
        (1 << 30) - 1,    # compact 1-digit, inline
        (1 << 30),        # 2-digit boundary, inline
        (1 << 30) + 1,    # 2-digit, inline
        (1 << 50) - 2,    # 2-digit, inline
        (1 << 50) - 1,    # 2-digit, exact Py_INT_MAX (inline)
        (1 << 50),        # 2-digit, just above int51 max (boxed)
        (1 << 50) + 1,    # 2-digit, boxed
        (1 << 60) - 1,    # 2-digit max, boxed
        (1 << 60),        # 3-digit min, boxed
        (1 << 60) + 1,
        1 << 100,
    )

    @staticmethod
    def _fresh_int(v):
        # Force a fresh heap PyLongObject (not a constant-folded singleton).
        return int(f"{v}")

    def test_boundary_values_containers_and_identity(self):
        # Verify exact value preservation, hash, equality, and identity across
        # set, dict, list, tuple, and frozenset for every boundary value.
        s = set()
        d = {}
        lst = []
        for v in self.BOUNDARY_VALUES:
            x = self._fresh_int(v)
            y = self._fresh_int(v)
            self.assertEqual(x, v)
            self.assertEqual(hash(x), hash(v))
            s.add(x)
            d[x] = y
            lst.append(x)
            # In-set / in-dict lookup with a fresh box must always match.
            self.assertIn(y, s)
            self.assertEqual(d[y], v)
            # For exact ints fitting int51 [-(1<<50), (1<<50)-1], PyValue
            # identity matches id() across distinct boxes; outside int51,
            # two fresh heap boxes have distinct object identities.
            in_int51 = -(1 << 50) <= v <= (1 << 50) - 1
            if in_int51:
                self.assertEqual(id(x), id(y))
                self.assertTrue(x is y)
            else:
                self.assertNotEqual(id(x), id(y))
                self.assertFalse(x is y)

        self.assertEqual(len(s), len(self.BOUNDARY_VALUES))
        self.assertEqual(len(d), len(self.BOUNDARY_VALUES))
        self.assertEqual(tuple(lst), self.BOUNDARY_VALUES)
        self.assertEqual(frozenset(s), frozenset(self.BOUNDARY_VALUES))

    def test_ctracer_packed_2digit_values(self):
        # Matches coverage's CTracer `(last_line << 20) | this_line` packing.
        s = set()
        expected = []
        for last in (1024, 2048, 50000, (1 << 29) - 1):
            for cur in (1, 42, 100000, (1 << 20) - 1):
                packed = (last << 20) | cur
                box1 = self._fresh_int(packed)
                box2 = self._fresh_int(packed)
                self.assertTrue(box1 is box2)
                s.add(box1)
                expected.append(packed)
                self.assertIn(box2, s)
        self.assertEqual(len(s), len(expected))

    def test_int_subclass_not_unboxed_at_boundaries(self):
        for v in (-(1 << 50), -(1 << 30), (1 << 30), (1 << 50) - 1, (1 << 50)):
            sub = _IntSubclass(v)
            s = {sub}
            d = {sub: sub}
            lst = [sub]
            self.assertIs(type(next(iter(s))), _IntSubclass)
            self.assertIs(type(d[v]), _IntSubclass)
            self.assertIs(type(lst[0]), _IntSubclass)
            self.assertIs(lst[0], sub)


class PySetAddBorrowTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls._py_set_add = ctypes.pythonapi.PySet_Add
        cls._py_set_add.argtypes = [ctypes.py_object, ctypes.py_object]
        cls._py_set_add.restype = ctypes.c_int

    def test_capi_set_add_boundary_ints_and_floats(self):
        s = set()
        values = (
            -(1 << 50) - 1,
            -(1 << 50),
            -(1 << 30),
            4096,
            (1 << 30),
            (1 << 35) | 12345,
            (1 << 50) - 1,
            (1 << 50),
            1 << 100,
            3.14159,
            -0.0,
            float("nan"),
        )
        for v in values:
            if isinstance(v, int):
                box = int(f"{v}")
                dup = int(f"{v}")
            elif v != v:  # distinct NaN boxes
                box = float("nan")
                dup = float("nan")
            else:
                box = float(f"{v!r}")
                dup = float(f"{v!r}")
            self.assertEqual(self._py_set_add(s, box), 0)
            self.assertEqual(self._py_set_add(s, dup), 0)
        # Distinct NaN boxes do not compare equal, so both remain in the set.
        self.assertEqual(len(s), len(values) + 1)

    def test_capi_set_add_duplicate_does_not_pin(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        borrow_depth = _testinternalcapi.borrow_depth

        # Newly inserted inline scalars are pinned for C-API borrow safety;
        # already-present duplicate inline scalars must NOT grow borrow_depth.
        s = set()
        v1 = (1 << 35) | 777
        v2 = 3.1415926
        s.add(v1)
        s.add(v2)

        # Call PySet_Add repeatedly with fresh mortal boxes of keys already
        # present in s; borrow depth inside the same frame must stay flat.
        before = borrow_depth()
        for _ in range(50):
            box_int = int(f"{v1}")
            box_flt = float(f"{v2}")
            self.assertEqual(self._py_set_add(s, box_int), 0)
            self.assertEqual(self._py_set_add(s, box_flt), 0)
        after = borrow_depth()
        self.assertEqual(after, before)

        # Cross-type equal duplicate (float matching int in set) also hits
        # found_active and must not grow borrow_depth.
        s2 = {4096}
        before2 = borrow_depth()
        for _ in range(20):
            self.assertEqual(self._py_set_add(s2, float("4096.0")), 0)
        self.assertEqual(borrow_depth(), before2)
        self.assertIs(type(next(iter(s2))), int)

    def test_capi_set_add_new_inline_still_pins(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        for kind, expected, expected_delta in (
            ("int51", 4096, 1),
            ("neg_int51", -100, 1),
            ("float", 3.14159, 1),
            ("small_int", 42, 0),
            ("bigint", 1 << 100, 0),
            ("str", "non_inline_value", 0),
        ):
            with self.subTest(kind=kind):
                delta, recovered = _testinternalcapi.setitem_pin_then_churn(
                    "set_add", kind)
                self.assertEqual(delta, expected_delta)
                self.assertEqual(recovered, expected)

    def test_capi_set_add_custom_hash_eq_and_mutation(self):
        target_val = (1 << 35) | 999

        class CollideMutate:
            def __init__(self, equal, mutate_target=None):
                self.equal = equal
                self.mutate_target = mutate_target
                self.eq_calls = 0

            def __hash__(self):
                return hash(target_val)

            def __eq__(self, other):
                self.eq_calls += 1
                if self.mutate_target is not None:
                    # Force table resize during __eq__ to exercise restart.
                    for i in range(64):
                        self.mutate_target.add((1 << 36) + i)
                return self.equal

        # Case 1: Custom key returns True on __eq__ -> duplicate, no insert.
        k_eq = CollideMutate(equal=True)
        s1 = {k_eq}
        self.assertEqual(self._py_set_add(s1, int(f"{target_val}")), 0)
        self.assertEqual(len(s1), 1)
        self.assertGreaterEqual(k_eq.eq_calls, 1)

        # Case 2: Custom key returns False and mutates/resizes set -> restart
        # and insert target_val cleanly.
        s2 = set()
        k_mut = CollideMutate(equal=False, mutate_target=s2)
        s2.add(k_mut)
        self.assertEqual(self._py_set_add(s2, int(f"{target_val}")), 0)
        self.assertIn(target_val, s2)
        self.assertGreaterEqual(k_mut.eq_calls, 1)

        # Case 3: Custom key raises in __eq__ -> PySet_Add returns -1.
        class BadEq:
            def __hash__(self):
                return hash(target_val)

            def __eq__(self, other):
                raise RuntimeError("boom in __eq__")

        s3 = {BadEq()}
        with self.assertRaisesRegex(RuntimeError, "boom in __eq__"):
            rc = self._py_set_add(s3, int(f"{target_val}"))
            self.assertEqual(rc, -1)

        # Case 4: Unhashable key -> TypeError, PySet_Add returns -1.
        with self.assertRaises(TypeError):
            rc = self._py_set_add(set(), [])
            self.assertEqual(rc, -1)

    def test_capi_set_add_frozenset_build(self):
        # PySet_Add on a uniquely referenced frozenset supports new & duplicate
        # 2-digit inline ints. Pass a raw PyObject* pointer with refcount == 1
        # so _PyObject_IsUniquelyReferenced(fs) holds across the ctypes call.
        py_frozenset_new = ctypes.pythonapi.PyFrozenSet_New
        py_frozenset_new.argtypes = [ctypes.c_void_p]
        py_frozenset_new.restype = ctypes.c_void_p

        py_set_add_raw = ctypes.PYFUNCTYPE(
            ctypes.c_int, ctypes.c_void_p, ctypes.py_object
        )(ctypes.cast(ctypes.pythonapi.PySet_Add, ctypes.c_void_p).value)

        py_decref = ctypes.pythonapi.Py_DecRef
        py_decref.argtypes = [ctypes.c_void_p]
        py_decref.restype = None

        # Create a non-empty frozenset (singleton empty frozenset has refcnt > 1).
        seed = (1,)
        fs_ptr = py_frozenset_new(ctypes.c_void_p(id(seed)))
        self.assertTrue(fs_ptr)
        try:
            v = (1 << 35) | 42
            self.assertEqual(py_set_add_raw(fs_ptr, int(f"{v}")), 0)
            self.assertEqual(py_set_add_raw(fs_ptr, int(f"{v}")), 0)
            fs_obj = ctypes.cast(fs_ptr, ctypes.py_object).value
            self.assertIn(v, fs_obj)
            self.assertIn(1, fs_obj)
            self.assertEqual(len(fs_obj), 2)
        finally:
            py_decref(fs_ptr)


if __name__ == "__main__":
    unittest.main()
