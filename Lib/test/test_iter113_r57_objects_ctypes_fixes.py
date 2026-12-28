"""Regression tests for Iter 113 Track 113B (Round-57 Objects/ and _ctypes/ fixes).

Covers:
1. Objects/descrobject.c property_copy() (Opus Bug 1):
   - Safe save-overwrite-close of new_prop->prop_name so concurrent readers (e.g.
     when prop_name is an mmap.mmap releasing the GIL during munmap()) or
     prop_name.__del__ callbacks never observe a dying refcount-0 object.
2. Objects/abstract.c _PyValue_SequenceGetItem() & value_sequence_ass_item()
   (Opus Bug 3):
   - Reload tp, tp_as_sequence, and paired object/value sq_item / sq_ass_item
     slots AFTER calling sq_length on negative indices so __getitem__ /
     __setitem__ / __delitem__ overrides (or __class__ changes) installed inside
     __len__() take effect immediately.
3. Objects/typeobject.c invalidate_property_owners_dfs() (Opus Bug 5):
   - Under rev_vt OOM, scan-only ancestors are marked ONLY with
     _Py_TPSLOT_SCAN_VISITED (never _Py_TPSLOT_REV_VISITED), and cleanup clears
     both flags along the scan-visited connectivity tree, so subsequent diamond
     property owners never skip re-versioning tagged subclasses.
4. Modules/_ctypes/_ctypes.c KeepRef_lock_held() &
   ctypes_dict_get_exact_str_noreent() (Neon BUG-01):
   - Exact str key and unmodified str-subclass key matches are authoritative
     (never fall back to colliding keys), and custom colliding keys (e.g.
     OtherKey + KeyEq, FalseStrSub) track the exact key written by inner
     KeepRef so post-store inner wins never suffer a false outer_won UAF and
     pre-store outer wins still sync C memory cleanly with zero extra __eq__
     calls.
"""

from collections import deque
import ctypes
import gc
import mmap
import sys
import threading
import unittest

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")

_DICT_WATCH_CB = ctypes.PYFUNCTYPE(
    ctypes.c_int, ctypes.c_int, ctypes.py_object, ctypes.c_void_p, ctypes.c_void_p
)
_PYTYPE_WATCH_CB = ctypes.PYFUNCTYPE(ctypes.c_int, ctypes.py_object)
_API = ctypes.pythonapi
_API.PyDict_AddWatcher.argtypes = [_DICT_WATCH_CB]
_API.PyDict_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyDict_ClearWatcher.argtypes = [ctypes.c_int]
_API.PyType_AddWatcher.argtypes = [_PYTYPE_WATCH_CB]
_API.PyType_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyType_Unwatch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyType_ClearWatcher.argtypes = [ctypes.c_int]


class TestPropertyCopyPropNameSafety(unittest.TestCase):
    def test_property_copy_prop_name_mmap_multithreaded_no_uaf(self):
        # Opus Bug 1: property_copy() must overwrite new_prop->prop_name before
        # closing the previous prop_name so a concurrent thread reading
        # prop.__name__ never grabs a dying mmap.mmap whose tp_dealloc releases
        # the GIL around munmap().
        size = 32 << 20
        ready = threading.Event()
        state = {"latest": None, "armed": False, "done": False}

        class P(property):
            def __init__(self, *args):
                super().__init__(*args)
                if state["armed"]:
                    m = mmap.mmap(-1, size)
                    for off in range(0, size, 4096):
                        m[off] = 1
                    self.__name__ = m
                    del m
                    state["latest"] = self
                    ready.set()

        def reader():
            ready.wait()
            while not state["done"]:
                x = state["latest"].__name__
                if isinstance(x, mmap.mmap):
                    _ = x[0]

        base = P(lambda self: 1)
        base.__name__ = "ok"
        state["armed"] = True
        for _ in range(5):
            ready.clear()
            state["done"] = False
            t = threading.Thread(target=reader)
            t.start()
            try:
                copied = base.getter(lambda self: 2)
                self.assertEqual(copied.__name__, "ok")
            finally:
                state["done"] = True
                t.join()

    def test_property_copy_prop_name_del_observes_new_name(self):
        # Deterministic single-threaded check: when prev prop_name is destroyed
        # by property_copy(), its __del__ must observe the newly stored name,
        # not the dying old object.
        observed = []

        class NameWatcher:
            def __init__(self, prop):
                self.prop = prop

            def __del__(self):
                observed.append(self.prop.__name__)

        armed = [False]

        class P(property):
            def __init__(self, *args):
                super().__init__(*args)
                if armed[0]:
                    self.__name__ = NameWatcher(self)

        base = P(lambda self: 1)
        base.__name__ = "expected_name"
        armed[0] = True

        for op in ("getter", "setter", "deleter"):
            observed.clear()
            copied = getattr(base, op)(lambda self, *a: 2)
            gc.collect()
            self.assertEqual(copied.__name__, "expected_name")
            self.assertEqual(observed, ["expected_name"])


class TestSequenceSlotReloadAcrossLen(unittest.TestCase):
    def test_deque_subclass_len_installs_getitem_setitem_delitem(self):
        # Opus Bug 3: negative indexing calls sq_length; installing __getitem__,
        # __setitem__, or __delitem__ inside __len__ must take effect
        # immediately rather than dispatching to stale cached C deque slots.
        armed = [False]
        log = []

        class DGet(deque):
            def __len__(self):
                if armed[0]:
                    DGet.__getitem__ = lambda self, i: ("override_get", i)
                return 3

        class DSet(deque):
            def __len__(self):
                if armed[0]:
                    DSet.__setitem__ = (
                        lambda self, i, v: log.append(("override_set", i, v))
                    )
                return 3

        class DDel(deque):
            def __len__(self):
                if armed[0]:
                    DDel.__delitem__ = (
                        lambda self, i: log.append(("override_del", i))
                    )
                return 3

        dg = DGet([1, 2, 3])
        ds = DSet([1, 2, 3])
        dd = DDel([1, 2, 3])
        armed[0] = True

        self.assertEqual(dg[-1], ("override_get", 2))
        ds[-1] = 99
        del dd[-1]
        self.assertEqual(log, [("override_set", 2, 99), ("override_del", 2)])
        self.assertEqual(list(ds), [1, 2, 3])
        self.assertEqual(list(dd), [1, 2, 3])

    def test_sequence_len_changes_class_or_drops_slot(self):
        # Upstream CPython captures m = Py_TYPE(s)->tp_as_sequence before
        # sq_length() and reads m->sq_item / m->sq_ass_item after sq_length().
        # Therefore:
        # 1. Swapping self.__class__ inside __len__ keeps the pre-call
        #    tp_as_sequence (matching upstream and test_iter74a), even if the
        #    original class loses its last external reference during __len__.
        # 2. Deleting __getitem__ / __setitem__ on the pre-call class inside
        #    __len__ clears m->sq_item / m->sq_ass_item; PyJIT must raise
        #    TypeError cleanly instead of dereferencing NULL.
        class AltSeq(deque):
            def __getitem__(self, i):
                return ("alt_get", i)

            def __setitem__(self, i, v):
                self.alt_set = (i, v)

            def __delitem__(self, i):
                self.alt_del = i

        class MorphSeq(deque):
            def __len__(self):
                self.__class__ = AltSeq
                return 4

        m = MorphSeq([10, 20, 30, 40])
        self.assertEqual(m[-1], 40)

        m2 = MorphSeq([10, 20, 30, 40])
        m2[-2] = 77
        self.assertEqual(list(m2), [10, 20, 77, 40])

        m3 = MorphSeq([10, 20, 30, 40])
        del m3[-1]
        self.assertEqual(list(m3), [10, 20, 30])

        # Also check C-API PySequence_GetItem / SetItem / DelItem directly.
        _py_seq_get = ctypes.pythonapi.PySequence_GetItem
        _py_seq_get.argtypes = [ctypes.py_object, ctypes.c_ssize_t]
        _py_seq_get.restype = ctypes.py_object
        _py_seq_set = ctypes.pythonapi.PySequence_SetItem
        _py_seq_set.argtypes = [ctypes.py_object, ctypes.c_ssize_t, ctypes.py_object]
        _py_seq_set.restype = ctypes.c_int
        _py_seq_del = ctypes.pythonapi.PySequence_DelItem
        _py_seq_del.argtypes = [ctypes.py_object, ctypes.c_ssize_t]
        _py_seq_del.restype = ctypes.c_int

        m4 = MorphSeq([10, 20, 30, 40])
        self.assertEqual(_py_seq_get(m4, -1), 40)
        m5 = MorphSeq([10, 20, 30, 40])
        self.assertEqual(_py_seq_set(m5, -1, 88), 0)
        self.assertEqual(list(m5), [10, 20, 30, 88])
        m6 = MorphSeq([10, 20, 30, 40])
        self.assertEqual(_py_seq_del(m6, -1), 0)
        self.assertEqual(list(m6), [10, 20, 30])

        # Swapping self.__class__ and dropping the original class inside
        # __len__ must keep tp/m alive across sq_length (no UAF).
        holder = []

        def _make_ephemeral():
            def _len(self):
                self.__class__ = AltSeq
                holder.clear()
                gc.collect()
                return 4

            cls = type("EphemeralSeq", (deque,), {"__len__": _len})
            holder.append(cls)
            return cls([10, 20, 30, 40])

        ep = _make_ephemeral()
        self.assertEqual(_py_seq_get(ep, -1), 40)
        ep2 = _make_ephemeral()
        self.assertEqual(_py_seq_set(ep2, -1, 55), 0)
        self.assertEqual(list(ep2), [10, 20, 30, 55])

        # Deleting __getitem__ / __setitem__ on the class inside __len__
        # clears m->sq_item / m->sq_ass_item; must raise TypeError cleanly.
        class DropGet:
            def __getitem__(self, i):
                return i

            def __len__(self):
                del DropGet.__getitem__
                return 2

        class DropSet:
            def __setitem__(self, i, v):
                pass

            def __len__(self):
                del DropSet.__setitem__
                return 2

        with self.assertRaises(TypeError):
            _ = _py_seq_get(DropGet(), -1)
        with self.assertRaises(TypeError):
            _py_seq_set(DropSet(), -1, 1)


class TestPropertyInvalidateRevVisitedOOM(unittest.TestCase):
    def test_rev_visited_oom_does_not_skip_diamond_subclass_reversion(self):
        # Opus Bug 5: When rev_vt hits OOM under B(A), scan-only ancestor A
        # must NOT be marked _Py_TPSLOT_REV_VISITED; otherwise subsequent owner
        # P reaching A across the diamond (A(Q, P)) skips re-versioning A!
        prop = property(lambda self: "old")

        class Q:
            pass

        class M:
            pass

        class P:
            x = prop

        class A(Q, P):
            pass

        class B(A):
            x = prop

        cs = [type(f"C{i}", (B, M), {}) for i in range(200)]
        a_inst = A()
        p_inst = P()
        b_inst = B()

        def read_x(obj):
            return obj.x

        for start in range(1, 30):
            tag_val = f"v{start}"
            new_getter = lambda self, v=tag_val: v
            for c in cs:
                _testcapi.type_assign_version(c)
            _testcapi.type_assign_version(P)
            _testcapi.type_assign_version(A)
            # Warm attribute / property caches on A, P, B.
            for _ in range(5):
                read_x(a_inst)
                read_x(p_inst)
                read_x(b_inst)
            p0 = _testcapi.type_get_version(P)
            a0 = _testcapi.type_get_version(A)
            _testcapi.set_nomemory(start, 0)
            try:
                prop.__init__(new_getter)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            p1 = _testcapi.type_get_version(P)
            a1 = _testcapi.type_get_version(A)
            if p1 != p0 and a0 != 0:
                self.assertNotEqual(
                    a1, a0,
                    f"A skipped re-versioning on start={start}: p0={p0}, p1={p1}, a0={a0}, a1={a1}",
                )
            # Both P, A, and B must observe the updated getter (no stale cache).
            self.assertEqual(read_x(p_inst), tag_val)
            self.assertEqual(read_x(a_inst), tag_val)
            self.assertEqual(read_x(b_inst), tag_val)

    def test_rev_visited_oom_clears_flags_and_preserves_watchers(self):
        # Verify visited flags are completely cleared after rev_vt OOM so
        # subsequent invalidations and PyType_Watch notifications work cleanly.
        prop = property(lambda self: 0)

        class Q:
            pass

        class M:
            pass

        class P:
            x = prop

        class A(Q, P):
            pass

        class B(A):
            x = prop

        cs = [type(f"CW{i}", (B, M), {}) for i in range(210)]
        events = []

        @_PYTYPE_WATCH_CB
        def cb(tp):
            events.append(tp.__name__)
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            for tp in (Q, P, A, B):
                self.assertEqual(_API.PyType_Watch(wid, tp), 0)
            for c in cs:
                _testcapi.type_assign_version(c)
            _testcapi.type_assign_version(Q)
            _testcapi.type_assign_version(P)
            _testcapi.type_assign_version(A)
            _testcapi.type_assign_version(B)

            new_fn = lambda self: 1
            _testcapi.set_nomemory(0, 100)
            try:
                prop.__init__(new_fn)
            finally:
                _testcapi.remove_mem_hooks()

            self.assertEqual(A().x, 1)
            self.assertEqual(P().x, 1)
            self.assertEqual(events, [])

            # All watched classes must still fire watchers on normal mutation.
            Q.m = 1
            P.m = 1
            self.assertIn("Q", events)
            self.assertIn("P", events)
            self.assertIn("A", events)
            self.assertIn("B", events)
        finally:
            for tp in (Q, P, A, B):
                _API.PyType_Unwatch(wid, tp)
            _API.PyType_ClearWatcher(wid)


class TestCtypesCollidingKeyOuterWonSafety(unittest.TestCase):
    def test_colliding_other_key_poststore_dealloc_inner_wins_no_uaf(self):
        # Neon BUG-01: d has OtherKey -> outer_obj and KeyEq -> old_dict.
        # Post-store PyDict_EVENT_DEALLOCATED on old_dict sets x.value = Box("inner").
        # Outer must NOT falsely match OtherKey's value as outer_won=1.
        h0 = hash("0")

        class OtherKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return isinstance(other, OtherKey)

        class KeyEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or isinstance(other, KeyEq)

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        old_dict = {}
        ok = OtherKey()
        d = {ok: outer_obj, KeyEq(): old_dict}
        x = ctypes.py_object(d)

        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:  # PyDict_EVENT_DEALLOCATED
                done[0] = True
                x.value = Box("inner")
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        del d[ok]
        del outer_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(1000)]
        d0 = d["0"]
        got = x.value
        self.assertIs(got, d0)
        self.assertEqual(got.tag, "inner")
        del spray

    def test_false_str_subclass_with_exact_str_poststore_inner_wins_no_uaf(self):
        # FalseStrSub("0") overrides __eq__ -> False and holds outer_obj while
        # exact str "0" holds old_dict. Exact str "0" is authoritative.
        class FalseStrSub(str):
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                return self is other

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        old_dict = {}
        fk = FalseStrSub("0")
        d = {fk: outer_obj, "0": old_dict}
        x = ctypes.py_object(d)

        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:
                done[0] = True
                x.value = Box("inner")
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        del d[fk]
        del outer_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(1000)]
        d0 = d["0"]
        got = x.value
        self.assertIs(got, d0)
        self.assertEqual(got.tag, "inner")
        del spray

    def test_false_str_subclass_with_keyeq_poststore_inner_wins_no_uaf(self):
        # FalseStrSub("0") holds outer_obj and KeyEq() holds old_dict (no exact
        # str "0" in d). FalseStrSub must NOT be treated as an unmodified str
        # subclass; KeyEq() is resolved authoritatively.
        h0 = hash("0")

        class FalseStrSub(str):
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return self is other

        class KeyEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or isinstance(other, KeyEq)

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        old_dict = {}
        fk = FalseStrSub("0")
        d = {fk: outer_obj, KeyEq(): old_dict}
        x = ctypes.py_object(d)

        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:
                done[0] = True
                x.value = Box("inner")
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        del d[fk]
        del outer_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(1000)]
        d0 = d["0"]
        got = x.value
        self.assertIs(got, d0)
        self.assertEqual(got.tag, "inner")
        del spray

    def test_colliding_other_key_plus_keyeq_prestore_watcher_outer_wins_no_uaf(self):
        # Mirror case (pre-store dict watcher): d has OtherKey -> outer_obj and
        # KeyEq -> None. Pre-store watcher runs x.value = Box("inner"), then
        # outer overwrites d[KeyEq()] = outer_obj (freeing Box("inner")).
        # Outer must detect outer_won=1 and commit outer_obj into C memory.
        h0 = hash("0")

        class OtherKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return self is other

        class KeyEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or isinstance(other, KeyEq)

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        d = {OtherKey(): outer_obj, KeyEq(): None}
        x = ctypes.py_object(d)

        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                x.value = Box("inner")

        wid = _testcapi.add_dict_watcher(1)
        old_hook = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            x.value = outer_obj
        finally:
            sys.unraisablehook = old_hook
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        self.assertTrue(done[0])
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(1000)]
        # With write-before-KeepRef ordering (Iter 118), inner Box("inner") wins
        # both d["0"] and x.value consistently with zero UAF.
        self.assertIs(x.value, d["0"])
        self.assertEqual(x.value.tag, "inner")
        del spray

    def test_many_colliding_keys_holding_inner_and_outer_no_uaf(self):
        # Stress the O(1) XOR custom-key resolver when dozens of colliding
        # OtherKey entries already hold BOTH outer_obj and inner_obj.
        h0 = hash("0")

        class OtherKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return self is other

        class KeyEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or isinstance(other, KeyEq)

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        inner_obj = Box("inner")
        old_dict = {}
        outer_keys = [OtherKey() for _ in range(20)]
        inner_keys = [OtherKey() for _ in range(20)]
        d = {}
        for k in outer_keys:
            d[k] = outer_obj
        for k in inner_keys:
            d[k] = inner_obj
        d[KeyEq()] = old_dict
        x = ctypes.py_object(d)

        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:
                done[0] = True
                x.value = inner_obj
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        for k in outer_keys:
            del d[k]
        del outer_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(500)]
        self.assertIs(d["0"], inner_obj)
        self.assertIs(x.value, inner_obj)
        del spray

    def test_colliding_other_key_poststore_inline_mortal_outer_no_uaf(self):
        # Same Neon BUG-01 scenario exercising the inline-pin branch of
        # KeepRef_lock_held (mortal inline int as outer_obj).
        h0 = hash("0")

        class OtherKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return isinstance(other, OtherKey)

        class KeyEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or isinstance(other, KeyEq)

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_int = int("20000000123") + 1 - 1
        old_dict = {}
        ok = OtherKey()
        d = {ok: outer_int, KeyEq(): old_dict}
        x = ctypes.py_object(d)

        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:
                done[0] = True
                x.value = Box("inner")
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_int
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        del d[ok]
        del outer_int
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(500)]
        d0 = d["0"]
        got = x.value
        self.assertIs(got, d0)
        self.assertEqual(got.tag, "inner")
        del spray


if __name__ == "__main__":
    unittest.main()
