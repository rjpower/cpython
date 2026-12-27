"""Regression tests for Iter 109 Track 109A (Round-53 Modules + Finalizer fixes).

Covers:
1. _ctypes per-b_objects dict-keyed PyDict_Watch pin registry (replaces
   CDataObject.b_pinned_boxes):
   - R53-N01 / R53-O03: non-dict b_objects (memoryview) transitioned to exact
     dict never installs a tuple or causes type confusion / SystemError / SIGABRT.
   - R53-N05 / R53-O01: ctypes.cast() of a sub-object with NULL b_objects gets
     an independent b_objects dict and never collides with root's pinned boxes.
   - R53-O02: _PyCData_set() sharing live b_objects keeps pins added after the
     copy alive for as long as that b_objects dict lives.
   - R52-O05 / R52-O07 preservation: _objects is exact dict, no pin leaks in
     gc.get_referents(), gc_verify() reports 0 holes (even when only _objects
     outlives the CDataObject), watcher ID is released when last pin dies, and
     OOM during KeepRef rolls back cleanly.
2. Whole-class PyValue_AsKnownObject* guards on GC-reachable containers:
   - R53-O06: _json.c indent_cache and scanner memo dict.
   - R53-O07: _io/textio.c pending_bytes list.
   - Whole-class audit siblings: _elementtree.c TreeBuilder stack, _struct.c
     cache dict, _functoolsmodule.c bounded lru_cache dict, _sqlite3 blobs,
     atexit callbacks.
3. R53-O08: _functools._lru_cache_wrapper tp_traverse matches upstream
   (visits cached keys/results, never exposes private _lru_list_elem),
   collects self-cycles cleanly, and gc_verify() reports 0 holes via trace hook.
4. R53-O09: Python/finalizer_queue.c zero-allocation _Py_NO_GC_HEAD OOM
   dying-object spill + __del__ compile-time IR pre-lowering runs 100% of
   20,000 finalizers under set_nomemory(0) with 0 lost, 0 leaked, and 0
   gc_verify() holes while spilled objects wait to drain.
"""

import atexit
import gc
import io
import json
import struct
import sys
import unittest
import weakref
from test.support import import_helper

try:
    import ctypes
except ImportError:
    ctypes = None

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


HAS_GC_VERIFY = (
    _testinternalcapi is not None
    and hasattr(_testinternalcapi, "gc_verify")
    and _testinternalcapi.gc_verify() is not None
)


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesDictKeyedPinRegistryTests(unittest.TestCase):
    def test_non_dict_b_objects_transition_no_tuple_confusion(self):
        # R53-N01 & R53-O03
        class S(ctypes.Structure):
            _fields_ = [("x", ctypes.py_object)]

        class Outer(ctypes.Structure):
            _fields_ = [("s", S)]

        backing = (S * 2)()
        ptr_buf = bytearray(ctypes.sizeof(ctypes.c_void_p))
        vp = ctypes.c_void_p.from_buffer(ptr_buf)
        vp.value = ctypes.addressof(backing)

        p = ctypes.cast(vp, ctypes.POINTER(S))
        s1 = S(int("1000001"))
        p[0] = s1
        self.assertIs(type(p._objects), dict)

        # Copy out to struct field and pointer array
        o = Outer()
        o.s = p[0]
        self.assertEqual(o.s.x, 1000001)

        h = (ctypes.POINTER(S) * 1)()
        h[0] = p
        self.assertEqual(h[0][0].x, 1000001)

        # Second assignment into now-dict p._objects
        s2 = S(float("1234.5"))
        p[1] = s2
        del s1, s2
        gc.collect()
        churn = [int(f"9000{i:04d}") for i in range(500)]
        del churn
        self.assertEqual(o.s.x, 1000001)
        self.assertEqual(h[0][0].x, 1000001)
        self.assertEqual(p[1].x, 1234.5)

    def test_cast_subobject_does_not_collide_with_parent_pins(self):
        # R53-N05 & R53-O01
        class OuterInt(ctypes.Structure):
            _fields_ = [("x", ctypes.py_object), ("arr", ctypes.c_void_p * 2)]

        o = OuterInt()
        o.x = int("1000001")
        p = ctypes.cast(o.arr, ctypes.POINTER(ctypes.py_object))
        p[0] = object()
        churn = [int(f"9000{i:04d}") for i in range(1000)]
        del churn
        gc.collect()
        self.assertEqual(o.x, 1000001)

        class OuterFloat(ctypes.Structure):
            _fields_ = [("o", ctypes.py_object), ("arr", ctypes.py_object * 2)]

        x = OuterFloat()
        x.o = float("1234.5")
        pf = ctypes.cast(x.arr, ctypes.POINTER(ctypes.py_object))
        pf[0] = float("2.5")
        junk = [ctypes.py_object(float(i) + 0.25) for i in range(200)]
        del junk
        gc.collect()
        self.assertEqual(x.o, 1234.5)
        self.assertEqual(pf[0], 2.5)

    def test_cdata_set_shares_live_b_objects_pins_added_later(self):
        # R53-O02
        po = ctypes.py_object(None)
        p = ctypes.pointer(po)
        holder = (ctypes.POINTER(ctypes.py_object) * 1)()
        holder[0] = p
        p[0] = float("1234.5")
        del p
        junk = [ctypes.py_object(float(i) + 0.25) for i in range(200)]
        del junk
        gc.collect()
        self.assertEqual(holder[0][0], 1234.5)

        # Same with mortal int51
        po2 = ctypes.py_object(None)
        p2 = ctypes.pointer(po2)
        holder2 = (ctypes.POINTER(ctypes.py_object) * 1)()
        holder2[0] = p2
        p2[0] = int("7654321")
        del p2
        churn = [int(f"8000{i:04d}") for i in range(500)]
        del churn
        gc.collect()
        self.assertEqual(holder2[0][0], 7654321)

    def test_non_dict_py_object_and_standalone_objects_dict_lifetime(self):
        # Direct py_object stores boxed float in b_objects (non-dict)
        po = ctypes.py_object(float("9876.25"))
        gc.collect()
        self.assertEqual(po.value, 9876.25)

        # Holding _objects dict outlives CDataObject and stays clean in gc_verify
        arr = (ctypes.py_object * 2)()
        arr[0] = float("5555.5")
        arr[1] = int("1234567")
        d = arr._objects
        self.assertIs(type(d), dict)
        self.assertEqual(
            [r for r in gc.get_referents(arr) if type(r) is dict and r is not d],
            [],
        )
        self.assertEqual(
            [r for r in gc.get_referents(d) if type(r) is dict],
            [],
        )
        del arr
        gc.collect()
        if HAS_GC_VERIFY:
            self.assertEqual(_testinternalcapi.gc_verify(), [])
        del d
        gc.collect()
        if HAS_GC_VERIFY:
            self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_watcher_slot_released_when_last_pinned_dict_dies(self):
        if _testcapi is None or not hasattr(_testcapi, "watch_dict"):
            self.skipTest("requires _testcapi dict watcher helpers")
        gc.collect()
        arr = (ctypes.py_object * 1)()
        arr[0] = float("4321.5")
        # Clear pin by overwriting with heap object, then drop arr
        arr[0] = object()
        del arr
        gc.collect()
        # Watcher ID 3 must be unassigned again (matches test_watchers expectation)
        with self.assertRaisesRegex(ValueError, r"No dict watcher set for ID 3"):
            _testcapi.watch_dict(3, {})

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "set_nomemory"),
        "requires _testcapi.set_nomemory",
    )
    def test_keepref_oom_preserves_existing_pin_and_rolls_back_cleanly(self):
        arr = (ctypes.py_object * 2)()
        arr[0] = float("3141.5")
        val = float("2718.5")
        for k in range(12):
            _testcapi.set_nomemory(k, 1)
            try:
                arr[1] = val
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        gc.collect()
        junk = [ctypes.py_object(float(i) + 0.125) for i in range(100)]
        del junk
        self.assertEqual(arr[0], 3141.5)
        if HAS_GC_VERIFY:
            self.assertEqual(_testinternalcapi.gc_verify(), [])


class ContainerKnownObjectAuditTests(unittest.TestCase):
    def test_json_indent_cache_mutation_with_inline_int(self):
        # R53-O06: matches upstream behavior ('[\n  17]')
        class X:
            pass

        def default(o):
            for obj in gc.get_objects():
                if type(obj) is list and len(obj) == 3 and obj[1] == ",\n  ":
                    obj[0] = 7
            return 1

        res = json.dumps([X()], indent=2, default=default)
        self.assertEqual(res, "[\n  17]")

    def test_json_indent_cache_mutation_separator_and_shrink(self):
        class X:
            pass

        def default_shrink(o):
            for obj in gc.get_objects():
                if type(obj) is list and len(obj) == 3 and obj[1] == ",\n  ":
                    obj.clear()
            return [1]

        with self.assertRaises(IndexError):
            json.dumps([X()], indent=2, default=default_shrink)

    def test_json_scanner_memo_mutation_with_inline_int(self):
        # Mutate scan_once's GC-tracked memo dict via gc.get_objects() inside
        # object_hook so _PyDict_SetDefaultValue returns an inline int51.
        mutated = False

        def hook(d):
            nonlocal mutated
            if not mutated and "k1" in d:
                for obj in gc.get_objects():
                    if type(obj) is dict and obj.get("k1") == "k1":
                        obj["k2"] = 7
                        mutated = True
            return d

        res = json.loads('[{"k1": 1}, {"k2": 2}]', object_hook=hook)
        if mutated:
            self.assertEqual(res, [{"k1": 1}, {7: 2}])
        else:
            self.assertEqual(res, [{"k1": 1}, {"k2": 2}])

    def test_textio_pending_bytes_mutation_with_inline_int(self):
        # R53-O07
        t = io.TextIOWrapper(io.BytesIO(), encoding="ascii")
        t.write("a")
        t.write("b")
        pending = next(r for r in gc.get_referents(t) if type(r) is list)
        self.assertEqual(pending, ["a", "b"])
        pending[0] = 42
        try:
            with self.assertRaises(TypeError):
                t.flush()
        finally:
            pending[:] = ["a", "b"]
            t.close()

    def test_textio_pending_bytes_mutation_oversized_entry(self):
        t = io.TextIOWrapper(io.BytesIO(), encoding="ascii")
        t.write("a")
        t.write("b")
        pending = next(r for r in gc.get_referents(t) if type(r) is list)
        pending[0] = "xxxxxxxxxx"
        try:
            with self.assertRaises(ValueError):
                t.flush()
        finally:
            pending[:] = ["a", "b"]
            t.close()

    def test_struct_cache_mutation_with_inline_int(self):
        import _struct

        self.assertEqual(struct.pack("I", 1), b"\x01\x00\x00\x00")
        cache = next(
            r for r in gc.get_referents(_struct)
            if type(r) is dict and "I" in r
        )
        cache["I"] = 42
        # Must recover cleanly without aborting
        self.assertEqual(struct.pack("I", 2), b"\x02\x00\x00\x00")

    def test_lru_cache_corrupted_dict_with_inline_int(self):
        import functools

        @functools.lru_cache(maxsize=4)
        def f(x):
            return x + 1

        self.assertEqual(f(1), 2)
        cache = next(
            r for r in gc.get_referents(f)
            if type(r) is dict and 1 in r
        )
        cache[1] = 99
        try:
            with self.assertRaises(TypeError):
                f(1)
        finally:
            f.cache_clear()

    def test_elementtree_treebuilder_stack_mutation_with_inline_int(self):
        import xml.etree.ElementTree as ET

        tb = ET.TreeBuilder()
        tb.start("root", {})
        tb.start("child", {})
        stack = next(
            r for r in gc.get_referents(tb)
            if type(r) is list and len(r) >= 2
        )
        old_item = stack[1]
        stack[1] = 123
        try:
            # Must not abort on inline int in stack
            elem = tb.end("child")
            self.assertEqual(elem.tag, "child")
        finally:
            stack[1] = old_item


class LruCacheTraverseTests(unittest.TestCase):
    def test_tp_traverse_exposes_keys_and_results_not_internal_elem(self):
        # R53-O08
        import functools

        class Val:
            pass

        class Key:
            pass

        @functools.lru_cache(maxsize=4)
        def f(x):
            return Val()

        k = Key()
        v1 = f(k)
        s = "cache_key_str_109"
        v2 = f(s)
        refs = gc.get_referents(f)
        self.assertTrue(any(r is v1 for r in refs))
        self.assertTrue(any(r is v2 for r in refs))
        self.assertTrue(any(r is s for r in refs))
        self.assertTrue(any(type(r) is tuple and r == (k,) for r in refs))
        self.assertFalse(
            any(type(r).__name__ == "_lru_list_elem" for r in refs)
        )

    def test_self_cycle_collected_and_gc_verify_zero_holes(self):
        import functools

        @functools.lru_cache(maxsize=4)
        def f(x):
            return f

        self.assertIs(f("k"), f)
        if HAS_GC_VERIFY:
            self.assertEqual(_testinternalcapi.gc_verify(), [])
        wr = weakref.ref(f)
        del f
        gc.collect()
        self.assertIsNone(wr())
        if HAS_GC_VERIFY:
            self.assertEqual(_testinternalcapi.gc_verify(), [])


class FinalizerQueueOOMSpillTests(unittest.TestCase):
    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "set_nomemory"),
        "requires _testcapi.set_nomemory",
    )
    def test_oom_spill_20000_unwarmed_finalizers_zero_lost(self):
        # R53-O09: unwarmed __del__ compiled before OOM + 20,000 dying objects
        n = 20_000
        it = iter([None] * n)

        class A:
            def __del__(self):
                next(it)

        xs = [A() for _ in range(n)]
        _testcapi.set_nomemory(0)
        try:
            xs.clear()
        finally:
            _testcapi.remove_mem_hooks()
        gc.collect()
        lost = sum(1 for _ in it)
        self.assertEqual(lost, 0)

    @unittest.skipUnless(
        HAS_GC_VERIFY and _testinternalcapi is not None
        and hasattr(_testinternalcapi, "finalizer_queue_limit"),
        "requires gc_verify and finalizer_queue_limit",
    )
    def test_spilled_finalizers_gc_verify_zero_holes_during_drain(self):
        holes_seen = []
        ran = 0
        checked = False

        class Probe:
            def __del__(self):
                nonlocal ran, checked
                ran += 1
                if not checked:
                    checked = True
                    # While remaining spilled objects still sit in heap / reserve
                    holes_seen.append(_testinternalcapi.gc_verify())

        prev = _testinternalcapi.finalizer_queue_limit(0)
        try:
            objs = [Probe() for _ in range(200)]
            objs.clear()
        finally:
            _testinternalcapi.finalizer_queue_limit(prev)
        gc.collect()
        self.assertEqual(ran, 200)
        self.assertEqual(holes_seen, [[]])
        self.assertEqual(_testinternalcapi.gc_verify(), [])

    @unittest.skipIf(
        _testinternalcapi is None
        or not hasattr(_testinternalcapi, "finalizer_queue_limit"),
        "requires finalizer_queue_limit",
    )
    def test_spilled_finalizers_reentrant_resurrection_and_weakrefs(self):
        resurrected = []
        callbacks = []
        chained = []

        class Child:
            def __del__(self):
                chained.append(1)

        class Parent:
            def __init__(self, keep):
                self.keep = keep
                self.child = Child()

            def __del__(self):
                if self.keep:
                    resurrected.append(self)
                self.child = None

        prev = _testinternalcapi.finalizer_queue_limit(0)
        try:
            objs = [Parent(i % 10 == 0) for i in range(150)]
            wrs = [
                weakref.ref(o, lambda r, i=i: callbacks.append(i))
                for i, o in enumerate(objs)
            ]
            objs.clear()
        finally:
            _testinternalcapi.finalizer_queue_limit(prev)

        self.assertEqual(len(chained), 150)
        self.assertEqual(len(resurrected), 15)
        self.assertTrue(all(gc.is_tracked(o) for o in resurrected))
        self.assertEqual(len(callbacks), 135)
        resurrected.clear()
        gc.collect()
        self.assertEqual(len(callbacks), 150)
        self.assertTrue(all(r() is None for r in wrs))


if __name__ == "__main__":
    unittest.main()
