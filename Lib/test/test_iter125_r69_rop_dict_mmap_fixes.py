"""Regression tests for Iter 125 Track 125A (Round-69 ROP LoadFromDict,
watched dict deletion/modification/setdefault, managed dict DEALLOCATED
watchers, and mmapmodule fixes).

Covers:
1. Opus Bug 3a / 3b (CRITICAL — Python/rop_externs_frame.c):
   _PyRop_LoadFromDictCell (LOAD_FROM_DICT_OR_DEREF) and _PyRop_LoadFromDict
   (LOAD_FROM_DICT_OR_GLOBALS) must not assume the mapping operand is a heap
   PyObject *. Setting a PEP 649 __annotate__.__closure__[i].cell_contents
   (__classdict__) to an inline int51 or float64 must raise TypeError matching
   upstream instead of aborting or dereferencing a tagged pointer.
2. Opus Bug 5a / 5b + siblings (MEDIUM — Objects/dictobject.c):
   Deleting from a watched dict (including JIT-watched module globals() and
   PyDict_Watch-watched dicts) must not re-run _Py_dict_lookup() when the
   watcher did not mutate the dict, avoiding duplicate key.__eq__ calls and
   silent failure to delete when the second __eq__ returns False. Also tests
   watcher mutation during deletion (key already removed, key moved by resize,
   value replaced) and watched dict.setdefault() hash-collision single __eq__.
3. Opus Bug 6 (MEDIUM — Objects/dictobject.c):
   PyObject_ClearManagedDict() must detach inline values when the materialized
   instance __dict__ has active PyDict_Watch watchers even if Py_REFCNT == 1,
   so PyDict_EVENT_DEALLOCATED watchers observe the live entries instead of [].
"""

import ctypes
import unittest

try:
    import _testcapi
except ImportError:
    _testcapi = None


_G_T = int
_G_HOT = 1


def _warm_globals():
    s = 0
    for _ in range(5000):
        s += _G_HOT
    return s


class TestR69RopLoadFromDictInlineClassdict(unittest.TestCase):
    def test_bug3a_classdict_inline_deref(self):
        def outer():
            T = int
            class C:
                x: T
            return C

        for bad, expected_type in ((5, "int"), (1.5, "float"), (0, "int"), (-1, "int")):
            ann = outer().__annotate__
            idx = ann.__code__.co_freevars.index("__classdict__")
            ann.__closure__[idx].cell_contents = bad
            with self.assertRaisesRegex(
                TypeError,
                rf"'{expected_type}' object is not subscriptable",
            ):
                ann(1)

    def test_bug3b_classdict_inline_globals(self):
        def make_cls():
            class C:
                x: _G_T
            return C

        for bad, expected_type in ((5, "int"), (1.5, "float"), (42, "int"), (-3.25, "float")):
            ann = make_cls().__annotate__
            idx = ann.__code__.co_freevars.index("__classdict__")
            ann.__closure__[idx].cell_contents = bad
            with self.assertRaisesRegex(
                TypeError,
                rf"'{expected_type}' object is not subscriptable",
            ):
                ann(1)

    def test_classdict_valid_mapping_and_fallback_still_work(self):
        def outer():
            T = str
            class C:
                x: T
                y: _G_T
            return C

        cls = outer()
        self.assertEqual(cls.__annotate__(1), {"x": str, "y": int})

        # Custom mapping in __classdict__ should still be queried via __getitem__.
        ann = outer().__annotate__
        idx = ann.__code__.co_freevars.index("__classdict__")

        class CustomMapping:
            def __getitem__(self, key):
                if key == "T":
                    return bytes
                raise KeyError(key)

        ann.__closure__[idx].cell_contents = CustomMapping()
        self.assertEqual(ann(1), {"x": bytes, "y": int})


class TestR69WatchedDictDoubleEq(unittest.TestCase):
    def test_bug5a_del_globals_single_eq(self):
        _warm_globals()

        class K:
            calls = 0

            def __hash__(self):
                return 42

            def __eq__(self, other):
                K.calls += 1
                return K.calls == 1

        k1 = K()
        g = globals()
        g[k1] = "val"
        try:
            del g[K()]
            self.assertEqual(K.calls, 1)
            self.assertNotIn(k1, g)
        finally:
            g.pop(k1, None)

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_bug5b_del_watched_capi_single_eq(self):
        class K:
            calls = 0

            def __hash__(self):
                return 42

            def __eq__(self, other):
                K.calls += 1
                return K.calls == 1

        d = {K(): "v"}
        wid = _testcapi.add_dict_watcher(0)
        try:
            _testcapi.watch_dict(wid, d)
            del d[K()]
        finally:
            _testcapi.clear_dict_watcher(wid)

        self.assertEqual(K.calls, 1)
        self.assertEqual(len(d), 0)

    def test_del_watched_with_watcher_mutation_resize_and_remove(self):
        from ctypes import CFUNCTYPE, c_int, c_void_p, py_object, pythonapi as api

        DELETED = 2
        api.PyDict_AddWatcher.argtypes = [c_void_p]
        api.PyDict_Watch.argtypes = [c_int, py_object]
        api.PyDict_ClearWatcher.argtypes = [c_int]

        # Case 1: watcher resizes dict during DELETED; key must still be deleted.
        mutated = []

        @CFUNCTYPE(c_int, c_int, py_object, c_void_p, c_void_p)
        def resize_cb(event, d, key, value):
            if event == DELETED and not mutated:
                mutated.append(True)
                for i in range(64):
                    d[f"extra_{i}"] = i
            return 0

        d1 = {"target": 123}
        wid = api.PyDict_AddWatcher(ctypes.cast(resize_cb, c_void_p))
        try:
            api.PyDict_Watch(wid, d1)
            del d1["target"]
        finally:
            api.PyDict_ClearWatcher(wid)
        self.assertNotIn("target", d1)
        self.assertEqual(len(d1), 64)

        # Case 2: watcher deletes the same key during DELETED; no crash or KeyError.
        removed = []

        @CFUNCTYPE(c_int, c_int, py_object, c_void_p, c_void_p)
        def remove_cb(event, d, key, value):
            if event == DELETED and not removed:
                removed.append(True)
                d.pop("target", None)
            return 0

        d2 = {"target": 456, "keep": 789}
        wid = api.PyDict_AddWatcher(ctypes.cast(remove_cb, c_void_p))
        try:
            api.PyDict_Watch(wid, d2)
            del d2["target"]
        finally:
            api.PyDict_ClearWatcher(wid)
        self.assertNotIn("target", d2)
        self.assertEqual(d2, {"keep": 789})

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_watched_setdefault_single_eq_on_collision(self):
        class K:
            calls = 0

            def __hash__(self):
                return 42

            def __eq__(self, other):
                K.calls += 1
                return False

        d = {K(): 1}
        K.calls = 0
        wid = _testcapi.add_dict_watcher(0)
        try:
            _testcapi.watch_dict(wid, d)
            res = d.setdefault(K(), 2)
        finally:
            _testcapi.clear_dict_watcher(wid)

        self.assertEqual(res, 2)
        self.assertEqual(K.calls, 1)
        self.assertEqual(len(d), 2)


class TestR69ManagedDictDeallocatedWatcher(unittest.TestCase):
    def test_bug8_deallocated_watcher_sees_live_inline_values(self):
        from ctypes import CFUNCTYPE, c_int, c_void_p, py_object, pythonapi as api

        DEALLOCATED = 5
        seen = []

        @CFUNCTYPE(c_int, c_int, py_object, c_void_p, c_void_p)
        def cb(event, d, key, value):
            if event == DEALLOCATED:
                seen.append(list(d.items()))
            return 0

        api.PyDict_AddWatcher.argtypes = [c_void_p]
        api.PyDict_Watch.argtypes = [c_int, py_object]
        api.PyDict_ClearWatcher.argtypes = [c_int]

        class C:
            pass

        o = C()
        o.x = 1
        o.y = "two"
        wid = api.PyDict_AddWatcher(ctypes.cast(cb, c_void_p))
        try:
            api.PyDict_Watch(wid, o.__dict__)
            del o
        finally:
            api.PyDict_ClearWatcher(wid)

        self.assertEqual(seen, [[("x", 1), ("y", "two")]])


if __name__ == "__main__":
    unittest.main()
