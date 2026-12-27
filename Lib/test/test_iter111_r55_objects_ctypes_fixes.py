"""Regression tests for Iter 111 Track 111B (Round-55 Objects/ and _ctypes/ fixes).

Covers:
1. _ctypes re-entrant KeepRef ownership consistency & UAF elimination:
   - Pre-store dict watcher assigning fresh mortal heap objects (Opus Bug 1,
     Opus Bug 1b Pointer.contents, Neon BUG-02): outer wins BOTH b_objects[key]
     and C memory (re-installing inline pins or popping stale inner pins), with
     zero UAF, zero crash, and zero leak.
   - Post-store tp_dealloc re-entrancy (inner overwrites b_objects[key] AFTER
     outer's store): inner wins BOTH b_objects[key] and C memory (including
     Pointer.contents skipping trailing KeepRef(self, 0, keep)).
   - Colliding key __eq__ is invoked only once per KeepRef (no redundant
     pre-set PyDict_GetValue), and raising __eq__ rollback preserves inner pin.
   - OOM on inline pin re-install clears C slot rather than leaving freed inner.
2. property.__init__() targeted owner invalidation via
   _PyType_InvalidatePropertyOwners() (Opus Bug 4, Neon BUG-03):
   - Repeated property.__init__() (unattached or attached to mutable classes)
     never exhausts the global immutable type version-tag pool.
   - Attached property re-init still invalidates lookup/JIT caches on owning
     classes, subclasses, subclasses of immutable types (e.g. _io.BytesIO),
     diamonds, and under OOM, without firing user PyType_Watch callbacks.
3. O(V + E) visited deduplication in type_reversion_caches_only_tree_unlocked()
   (Opus Bug 5 / bug6): 23- and 35-level diamonds of untagged STALE nodes finish
   in milliseconds instead of O(2^n).
4. Type-watcher parity (Opus Bug 6 / bug5 & Neon BUG-04):
   - Unwatched ancestors (and unwatched diamond branches) are cleared in
     post-order after subclass watcher drains, emitting [] on subsequent base
     mutations.
   - Active watcher notification suppresses base re-arming during
     assign_version_tag(type), matching upstream for both type.__bases__
     updates and direct subclass mutations while preserving STALE cache
     soundness.
"""

import array
import asyncio
import collections
import csv
import ctypes
import datetime
import decimal
import gc
import hashlib
import io
import _io
import json
import lzma
import pickle
import re
import sqlite3
import ssl
import struct
import sys
import time
import unicodedata
import unittest
import xml.etree.ElementTree as ET
import zlib

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestCtypesReentrantOwnershipConsistency(unittest.TestCase):
    def test_prestore_watcher_fresh_heap_list_outer_wins_no_uaf(self):
        # Opus Bug 1: pre-store watcher writes fresh mortal heap list; outer's
        # PyDict_SetValue resumes, overwrites b_objects['0'] with 'outer_str',
        # and frees the list. Outer must commit 'outer_str' to C memory so
        # arr[0] and arr._objects['0'] stay consistent with zero UAF.
        arr = (ctypes.py_object * 2)()
        arr[0] = "init"
        d = arr._objects
        stage = [0]

        def hook(u):
            if stage[0] == 1:
                stage[0] = 2
                arr[0] = ["fresh_heap_list"]

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            stage[0] = 1
            arr[0] = "outer_str"
            junk = [bytearray(40) for _ in range(2000)]
            gc.collect()
            self.assertEqual(arr._objects["0"], "outer_str")
            self.assertEqual(arr[0], "outer_str")
            del junk
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

    def test_prestore_watcher_inline_outer_fresh_mortal_inner_no_uaf(self):
        # Neon BUG-02: outer assigns mortal inline int while pre-store watcher
        # assigns fresh mortal heap object X(). Outer wins b_objects['0'] (which
        # frees X()), re-installs its inline pin, and commits outer to arr[0].
        freed = [False]

        class X:
            def __init__(self):
                self.tag = "alive"

            def __del__(self):
                freed[0] = True

        arr = (ctypes.py_object * 2)()
        arr[1] = "init"
        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                arr[0] = X()

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, arr._objects)
            arr[0] = int("20000000055") + 1 - 1
            junk = [bytearray(40) for _ in range(2000)]
            gc.collect()
            self.assertTrue(freed[0])
            self.assertEqual(arr._objects["0"], 20000000055)
            self.assertEqual(arr[0], 20000000055)
            del junk
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, arr._objects)
            _testcapi.clear_dict_watcher(wid)

    def test_prestore_watcher_pointer_contents_no_uaf(self):
        # Opus Bug 1b: Pointer_set_contents_lock_held with pre-store watcher
        # assigning a fresh array T(222). Outer wins p._objects['1'] (freeing
        # T(222)) and must commit a's buffer pointer to p.contents (no 0xdddddddd).
        T = ctypes.c_int * 4096
        CB = ctypes.PYFUNCTYPE(
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
        )
        api = ctypes.pythonapi
        api.PyDict_AddWatcher.argtypes = [CB]
        api.PyDict_Watch.argtypes = [ctypes.c_int, ctypes.py_object]

        p = ctypes.pointer(T(0))
        armed = [False]

        @CB
        def watcher(event, d, key, value):
            if armed[0]:
                armed[0] = False
                p.contents = T(222)
            return 0

        wid = api.PyDict_AddWatcher(watcher)
        self.assertGreaterEqual(wid, 0)
        self.assertEqual(api.PyDict_Watch(wid, p._objects), 0)
        try:
            a = T(111)
            armed[0] = True
            p.contents = a
            self.assertIs(p._objects["1"], a)
            self.assertEqual(p.contents[0], 111)
        finally:
            api.PyDict_ClearWatcher(wid)

    def test_poststore_dealloc_reentrancy_inner_wins_consistently(self):
        # Post-store re-entrancy: pre-store watcher installs a mortal DeadObj
        # into arr[0]; outer's PyDict_SetValue then stores outer into
        # b_objects['0'] and DECREFs DeadObj, running DeadObj.__del__ AFTER
        # outer's store. DeadObj.__del__ sets arr[0] = final_obj (both inline
        # and non-inline cases). Because inner now owns b_objects['0'], outer
        # must leave both pin_registry and C memory to inner.
        for make_final, expected in [
            (lambda: ["from_del_list"], ["from_del_list"]),
            (lambda: int("30000000077") + 1 - 1, 30000000077),
        ]:
            for make_outer in [
                lambda: "outer_str",
                lambda: int("20000000011") + 1 - 1,
            ]:
                with self.subTest(expected=expected, outer=make_outer()):
                    arr = (ctypes.py_object * 2)()
                    arr[0] = "init"
                    stage = [0]

                    class DeadObj:
                        def __del__(self):
                            if stage[0] == 2:
                                stage[0] = 3
                                arr[0] = make_final()

                    def hook(u):
                        if stage[0] == 1:
                            stage[0] = 2
                            arr[0] = DeadObj()

                    wid = _testcapi.add_dict_watcher(1)
                    old = sys.unraisablehook
                    sys.unraisablehook = hook
                    try:
                        _testcapi.watch_dict(wid, arr._objects)
                        stage[0] = 1
                        arr[0] = make_outer()
                        junk = [bytearray(40) for _ in range(1000)]
                        gc.collect()
                        self.assertEqual(stage[0], 3)
                        self.assertEqual(arr._objects["0"], expected)
                        self.assertEqual(arr[0], expected)
                        del junk
                    finally:
                        sys.unraisablehook = old
                        _testcapi.unwatch_dict(wid, arr._objects)
                        _testcapi.clear_dict_watcher(wid)

    def test_poststore_dealloc_pointer_contents_skips_trailing_keepref(self):
        # When post-store __del__ supersedes Pointer.contents after outer's
        # KeepRef_defer(self, 1, a), outer must skip BOTH *self->b_ptr AND the
        # trailing KeepRef(self, 0, keep), leaving p._objects['1'],
        # p._objects['0'], and p.contents pointing at winner b.
        T = ctypes.c_int * 64
        p = ctypes.pointer(T(0))
        b = T(333)
        stage = [0]

        class TrackedArr(T):
            def __del__(self):
                if stage[0] == 2:
                    stage[0] = 3
                    p.contents = b

        def hook(u):
            if stage[0] == 1:
                stage[0] = 2
                p.contents = TrackedArr(222)

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, p._objects)
            a = T(111)
            stage[0] = 1
            p.contents = a
            self.assertEqual(stage[0], 3)
            self.assertIs(p._objects["1"], b)
            self.assertEqual(p.contents[0], 333)
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, p._objects)
            _testcapi.clear_dict_watcher(wid)

    def test_colliding_key_eq_called_once_per_keepref(self):
        # Removing the redundant pre-set PyDict_GetValue ensures colliding key
        # __eq__ is invoked only for the single PyDict_SetValue (never doubled
        # by a pre-set PyDict_GetValue). Compare against an identical plain
        # dict under the same PYTHONHASHSEED, because open-addressing perturb
        # probing on a size-8 table can revisit a slot >1 time within a single
        # dict insertion (~12.5% of hash seeds on both upstream and PyJIT).
        h0 = hash("0")

        def make_spy(counter):
            class SpyKey:
                def __hash__(self):
                    return h0

                def __eq__(self, other):
                    if other == "0":
                        counter[0] += 1
                    return False

            return SpyKey()

        ref_calls = [0]
        ref = {"0": "init"}
        del ref["0"]
        ref[make_spy(ref_calls)] = "trap"
        ref["0"] = int("10000000099") + 1 - 1

        arr = (ctypes.py_object * 2)()
        arr[0] = "init"
        calls = [0]
        del arr._objects["0"]
        arr._objects[make_spy(calls)] = "trap"
        arr[0] = int("10000000099") + 1 - 1

        self.assertGreaterEqual(ref_calls[0], 1)
        self.assertEqual(calls[0], ref_calls[0])
        self.assertEqual(arr[0], 10000000099)

    def test_prestore_watcher_oom_on_pin_reinstall_no_dangling_ptr(self):
        # Even if a pre-store watcher installs a fresh mortal object AND arms
        # set_nomemory(0) so outer's inline pin re-install fails with OOM after
        # outer's PyDict_SetValue freed inner, C memory must be cleared to NULL
        # rather than left dangling at freed inner.
        class X:
            pass

        arr = (ctypes.py_object * 2)()
        arr[1] = "init"
        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                arr[0] = X()
                _testcapi.set_nomemory(0)

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, arr._objects)
            try:
                arr[0] = int("20000000088") + 1 - 1
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            # Either succeeded with 20000000088 or cleanly cleared to NULL.
            try:
                v = arr[0]
            except ValueError as exc:
                self.assertIn("NULL", str(exc))
            else:
                self.assertEqual(v, 20000000088)
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, arr._objects)
            _testcapi.clear_dict_watcher(wid)


class TestPropertyInitGlobalTagPreservation(unittest.TestCase):
    def test_property_reinit_does_not_exhaust_global_immutable_tags(self):
        # Opus Bug 4 & Neon BUG-03: 2500 property.__init__ calls with 150+
        # tagged immutable stdlib types must not exhaust the global immutable
        # version-tag pool or disable PyType_Watch on subclasses of immutable
        # types (array.array, _io.BytesIO).
        class S(array.array):
            x = 0

        class MyBytesIO(_io.BytesIO):
            x = 1

        mods = [
            array, asyncio, collections, csv, ctypes, datetime, decimal,
            hashlib, io, json, lzma, pickle, re, sqlite3, ssl, struct,
            unicodedata, ET, zlib,
        ]
        for m in mods:
            for v in vars(m).values():
                if isinstance(v, type):
                    try:
                        _testcapi.type_assign_version(v)
                    except Exception:
                        pass

        self.assertEqual(_testcapi.type_assign_version(S), 1)
        self.assertEqual(_testcapi.type_assign_version(MyBytesIO), 1)

        api = ctypes.pythonapi
        CB = ctypes.PYFUNCTYPE(ctypes.c_int, ctypes.py_object)
        api.PyType_AddWatcher.argtypes = [CB]
        api.PyType_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
        events = []

        @CB
        def cb(tp):
            events.append(tp.__name__)
            return 0

        wid = api.PyType_AddWatcher(cb)
        api.PyType_Watch(wid, S)
        api.PyType_Watch(wid, MyBytesIO)
        try:
            f, g = (lambda self: 1), (lambda self: 2)
            p = property(f)
            for i in range(2500):
                p.__init__(g if i & 1 else f)
            self.assertEqual(events, [])
            self.assertEqual(_testcapi.type_assign_version(S), 1)
            self.assertEqual(_testcapi.type_assign_version(MyBytesIO), 1)
            S.x = 1
            MyBytesIO.x = 2
            self.assertEqual(events, ["S", "MyBytesIO"])
        finally:
            api.PyType_ClearWatcher(wid)

    def test_attached_property_reinit_invalidates_owners_subclasses_and_diamonds(self):
        # Verify _PyType_InvalidatePropertyOwners invalidates caches on:
        # - mutable owner and its subclass
        # - mutable subclass of immutable type (_io.BytesIO)
        # - diamond subclass D(A1, A2) where A2 is unrelated and A1 owns prop
        # without firing PyType_Watch and without exhausting global tags.
        p = property(lambda self: "v1")

        class OwnerBytesIO(_io.BytesIO):
            prop = p

        class SubBytesIO(OwnerBytesIO):
            pass

        class A2:
            pass

        class A1:
            prop = p

        class Diamond(A2, A1):
            pass

        def read_prop(obj):
            return obj.prop

        o1, s1, d1 = OwnerBytesIO(), SubBytesIO(), Diamond()
        for _ in range(200):
            self.assertEqual(read_prop(o1), "v1")
            self.assertEqual(read_prop(s1), "v1")
            self.assertEqual(read_prop(d1), "v1")

        wid = _testcapi.add_type_watcher(0)
        try:
            for cls in (OwnerBytesIO, SubBytesIO, Diamond):
                _testcapi.watch_type(wid, cls)
            _testcapi.get_type_modified_events()

            for i in range(200):
                p.__init__(lambda self, k=i: f"v{k}")

            self.assertEqual(_testcapi.get_type_modified_events(), [])
            for _ in range(200):
                self.assertEqual(read_prop(o1), "v199")
                self.assertEqual(read_prop(s1), "v199")
                self.assertEqual(read_prop(d1), "v199")

            OwnerBytesIO.extra = 1
            self.assertIn(OwnerBytesIO, _testcapi.get_type_modified_events())
        finally:
            _testcapi.clear_type_watcher(wid)

    def test_attached_property_reinit_under_oom_still_invalidates(self):
        # Even when >300 tagged classes force scan_vt growth and OOM triggers,
        # property.__init__ must still invalidate the owning class's cache.
        pad = [type(f"PadProp{i}", (), {"x": i}) for i in range(320)]
        for c in pad:
            _ = c.x

        p = property(lambda self: 100)

        class Owner:
            val = p

        def read_val(o):
            return o.val

        inst = Owner()
        for _ in range(200):
            self.assertEqual(read_val(inst), 100)

        new_getter = lambda self: 200
        _testcapi.set_nomemory(0)
        try:
            p.__init__(new_getter)
        finally:
            _testcapi.remove_mem_hooks()

        for _ in range(200):
            self.assertEqual(read_val(inst), 200)
        del pad


class TestTypeReversionDiamondLinear(unittest.TestCase):
    def test_35_level_diamond_reversion_is_linear(self):
        # Opus Bug 5 / bug6: 35-level diamond (2^35 paths) of untagged STALE
        # nodes must complete in O(V + E) (< 0.25s, typically < 1ms).
        api = ctypes.pythonapi
        CB = ctypes.PYFUNCTYPE(ctypes.c_int, ctypes.py_object)
        api.PyType_AddWatcher.argtypes = [CB]
        api.PyType_Watch.argtypes = [ctypes.c_int, ctypes.py_object]

        leaf = [None]

        @CB
        def cb(tp):
            if leaf[0] is not None:
                _ = leaf[0].x
            return 0

        wid = api.PyType_AddWatcher(cb)
        try:
            root = cur = type("R", (), {"x": 0})
            types_list = [root]
            for _ in range(35):
                b = type("B", (cur,), {})
                c = type("C", (cur,), {})
                cur = type("X", (b, c), {})
                types_list += [b, c, cur]
            leaf[0] = cur
            _ = leaf[0].x
            for tp in types_list:
                api.PyType_Watch(wid, tp)
            t0 = time.perf_counter()
            root.x = 1
            dt = time.perf_counter() - t0
            self.assertLess(dt, 0.25, f"exponential walk on 35 diamonds: {dt:.3f}s")
            self.assertEqual(leaf[0].x, 1)
            root.x = 2
            self.assertEqual(leaf[0].x, 2)
        finally:
            api.PyType_ClearWatcher(wid)


class TestTypeWatcherParityR55(unittest.TestCase):
    def test_unwatched_ancestor_cleared_after_sibling_rearm(self):
        # Opus Bug 6 / bug5: unwatched base A must be cleared after D's watcher
        # re-arms sibling C so A.x = 2 emits [] matching upstream, while C's
        # cache still observes A.x = 2.
        api = ctypes.pythonapi
        CB = ctypes.PYFUNCTYPE(ctypes.c_int, ctypes.py_object)
        api.PyType_AddWatcher.argtypes = [CB]
        api.PyType_Watch.argtypes = [ctypes.c_int, ctypes.py_object]

        class A:
            x = 0

        class C(A):
            pass

        class D(A):
            pass

        events = []

        @CB
        def cb(tp):
            events.append(tp.__name__)
            if tp is D:
                _ = C.x
            return 0

        wid = api.PyType_AddWatcher(cb)
        try:
            for tp in (C, D):
                _ = tp.x
                api.PyType_Watch(wid, tp)
            A.x = 1
            events.clear()
            A.x = 2
            self.assertEqual(events, [])
            self.assertEqual(C.x, 2)
            self.assertEqual(C().x, 2)
        finally:
            api.PyType_ClearWatcher(wid)

    def test_unwatched_diamond_branches_cleared_after_leaf_watcher_rearm(self):
        # Unwatched diamond A -> (B, C) -> D (watched): D's watcher reading D.x
        # must leave A, B, C, D all untagged after A.x = 1, matching upstream.
        api = ctypes.pythonapi
        CB = ctypes.PYFUNCTYPE(ctypes.c_int, ctypes.py_object)
        api.PyType_AddWatcher.argtypes = [CB]
        api.PyType_Watch.argtypes = [ctypes.c_int, ctypes.py_object]

        class A:
            x = 0

        class B(A):
            pass

        class C(A):
            pass

        class D(B, C):
            pass

        events = []

        @CB
        def cb(tp):
            events.append(tp.__name__)
            _ = D.x
            return 0

        wid = api.PyType_AddWatcher(cb)
        try:
            _ = D.x
            api.PyType_Watch(wid, D)
            A.x = 1
            events.clear()
            B.x = 2
            C.x = 3
            A.x = 4
            self.assertEqual(events, [])
            self.assertEqual(D.x, 2)
        finally:
            api.PyType_ClearWatcher(wid)

    def test_type_bases_leaf_watcher_rearm_no_double_notify(self):
        # Neon BUG-04: Mid.__bases__ = (B2,) with Leaf watcher reading Leaf.v
        # must not spuriously re-arm Mid, matching upstream ['Leaf', 'Mid', 'Leaf', '|'].
        class B1:
            v = 1

        class B2:
            v = 2

        class Mid(B1):
            pass

        class Leaf(Mid):
            pass

        events = []

        def hook(u):
            msg = u.err_msg or ""
            for n in ("Mid", "Leaf"):
                if f".{n}'" in msg or f"'{n}'" in msg:
                    events.append(n)
                    _ = Leaf.v
                    break

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for c in (Mid, Leaf):
                _testcapi.watch_type(wid, c)
                _ = c.v
            Mid.__bases__ = (B2,)
            events.append("|")
            Mid.__bases__ = (B1,)
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(events, ["Leaf", "Mid", "Leaf", "|"])
        self.assertEqual(Leaf.v, 1)

    def test_direct_leaf_mutation_watcher_rearm_does_not_rearm_untagged_base(self):
        # General case of Neon BUG-04: when Mid is untagged (STALE) and Leaf is
        # tagged, mutating Leaf while Leaf's watcher reads Leaf.v must not
        # re-arm Mid, while still maintaining STALE cache soundness if Leaf's
        # watcher mutates Mid directly.
        class Mid:
            v = 1

        class Leaf(Mid):
            pass

        events = []
        stage = [0]

        def hook(u):
            msg = u.err_msg or ""
            for n in ("Mid", "Leaf"):
                if f".{n}'" in msg or f"'{n}'" in msg:
                    events.append(n)
                    if stage[0] == 1 and n == "Mid":
                        _ = Leaf.v
                    elif stage[0] == 2 and n == "Leaf":
                        _ = Leaf.v
                    break

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for c in (Mid, Leaf):
                _testcapi.watch_type(wid, c)
                _ = c.v
            stage[0] = 1
            Mid.v = 2
            events.append("|")
            stage[0] = 2
            Leaf.y = 1
            events.append("|")
            stage[0] = 3
            Mid.v = 3
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(events, ["Leaf", "Mid", "|", "Leaf", "|"])
        self.assertEqual(Leaf.v, 3)

    def test_leaf_watcher_mutating_untagged_base_keeps_cache_sound(self):
        # If Leaf's watcher reads Leaf.v (tagging Leaf without re-arming Mid)
        # and then mutates Mid.v = 99, Leaf must immediately see 99 (no stale 2).
        class Mid:
            v = 1

        class Leaf(Mid):
            pass

        stage = [0]
        seen_in_watcher = []

        def hook(u):
            msg = u.err_msg or ""
            if "Mid" in msg and stage[0] == 1:
                _ = Leaf.v
            elif "Leaf" in msg and stage[0] == 2:
                seen_in_watcher.append(Leaf.v)
                Mid.v = 99
                seen_in_watcher.append(Leaf.v)

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for c in (Mid, Leaf):
                _testcapi.watch_type(wid, c)
                _ = c.v
            stage[0] = 1
            Mid.v = 2
            stage[0] = 2
            Leaf.y = 1
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(seen_in_watcher, [2, 99])
        self.assertEqual(Leaf.v, 99)


if __name__ == "__main__":
    unittest.main()
