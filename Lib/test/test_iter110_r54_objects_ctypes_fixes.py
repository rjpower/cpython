"""Regression tests for Iter 110 Track 110B (Round-54 Objects/ and _ctypes/ fixes).

Covers:
1. _ctypes re-entrant KeepRef / pin rollback UAFs and superseded C-memory commit
   gating (Opus Bug 1, Neon BUG-02, plus reverse/inline/None/nested-rollback
   directions).
2. _ctypes internal dict deallocation hook (DICT_DEALLOC_HOOK_BIT) replacing
   public PyDict_AddWatcher() consumption and teardown watcher-bit leak
   (Opus Bug 3, Opus Bug 4 / Neon BUG-01).
3. Objects/typeobject.c watcher parity when a watcher re-arms a subclass
   (Opus Bug 2, Neon BUG-03) while keeping subclass lookup/JIT caches sound via
   _Py_TPSLOT_STALE_SUBCLASS_TAGS.
4. Objects/dictobject.c insertdict_general() empty-dict watcher ordering
   (Neon BUG-05).
5. Objects/descrobject.c & Objects/typeobject.c property.__init__() cache
   invalidation without spurious PyType_Watch notifications (Neon BUG-06).
6. Objects/typeobject.c (update_one_slot tp_finalize) & Objects/weakrefobject.c
   (get_or_create_weakref) best-effort pre-lowering of .pyc-loaded __del__ and
   weakref callbacks for OOM-safe execution (Neon BUG-04 / Opus Bug 5 complement).
"""

import ctypes
import gc
import importlib
import marshal
import sys
import types
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestCtypesReentrantPinSafety(unittest.TestCase):
    def test_reentrant_eq_rollback_preserves_inner_pin(self):
        # Opus Bug 1: colliding key __eq__ inside PyDict_SetValue re-entrantly
        # writes a fresh mortal inline int to arr[0] and then raises.
        # Outer ctypes_pin_rollback must not clobber/free the live inner pin.
        arr = (ctypes.py_object * 2)()
        arr[0] = int("10000000001")

        h0 = hash("0")
        calls = [0]

        class EvilKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    calls[0] += 1
                    if calls[0] == 1:
                        arr[0] = int("10000000003") + 1 - 1
                        raise ValueError("trigger rollback!")
                return False

        del arr._objects["0"]
        arr._objects[EvilKey()] = "trap"

        with self.assertRaisesRegex(ValueError, "trigger rollback"):
            arr[0] = int("10000000002") + 1 - 1

        junk = [bytearray(40) for _ in range(5000)]
        gc.collect()
        self.assertEqual(arr[0], 10000000003)
        del junk

    def test_reentrant_eq_rollback_preserves_inner_float_pin(self):
        arr = (ctypes.py_object * 2)()
        arr[0] = float("12345.25")
        h0 = hash("0")
        calls = [0]

        class EvilKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    calls[0] += 1
                    if calls[0] == 1:
                        arr[0] = float("98765.5") + 0.0
                        raise ValueError("rollback float!")
                return False

        del arr._objects["0"]
        arr._objects[EvilKey()] = "trap"

        with self.assertRaisesRegex(ValueError, "rollback float"):
            arr[0] = float("54321.75") + 0.0

        junk = [bytearray(40) for _ in range(5000)]
        gc.collect()
        self.assertEqual(arr[0], 98765.5)
        del junk

    def test_reentrant_nested_failure_restores_original_pin(self):
        # If both outer and inner KeepRef fail, rollback restores the original
        # live pin cleanly without freeing it.
        arr = (ctypes.py_object * 2)()
        arr[0] = int("10000000011") + 1 - 1
        h0 = hash("0")
        depth = [0]

        class EvilKey:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    depth[0] += 1
                    if depth[0] == 1:
                        try:
                            arr[0] = int("10000000033") + 1 - 1
                        except ValueError:
                            pass
                        raise ValueError("outer fail")
                    if depth[0] == 2:
                        raise ValueError("inner fail")
                return False

        del arr._objects["0"]
        arr._objects[EvilKey()] = "trap"

        with self.assertRaisesRegex(ValueError, "outer fail"):
            arr[0] = int("10000000022") + 1 - 1

        junk = [bytearray(40) for _ in range(5000)]
        gc.collect()
        # With write-before-KeepRef ordering (Iter 118), failed KeepRef after
        # arbitrary Python callbacks safely zeroes the slot to NULL so a
        # potentially-freed previous value can never be UAF'd.
        with self.assertRaisesRegex(ValueError, "PyObject is NULL"):
            _ = arr[0]
        del junk

    def test_reentrant_watcher_staged_inline_outer_noninline_inner(self):
        # Neon BUG-02 / R55 ownership consistency: dict watcher fires BEFORE
        # PyDict_SetValue writes outer's value, so outer wins b_objects["0"]
        # (and frees inner). Outer must re-install its pin and commit its live
        # pointer into C memory so C memory matches b_objects["0"] with zero
        # UAF and zero leak.
        arr = (ctypes.py_object * 2)()
        arr[0] = "init"
        d = arr._objects
        stage = [0]

        def hook(u):
            if stage[0] == 1:
                stage[0] = 2
                arr[0] = "inner_str"

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            stage[0] = 1
            arr[0] = int("9999999") + 1
            junk = [int("8888888") + i for i in range(500)]
            gc.collect()
            # With write-before-KeepRef ordering (Iter 118), inner's C write
            # runs chronologically after outer's write and outer aborts
            # b_objects["0"], so inner wins both b_objects["0"] and arr[0].
            self.assertEqual(arr._objects["0"], "inner_str")
            self.assertEqual(arr[0], "inner_str")
            del junk
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

    def test_reentrant_watcher_noninline_outer_inline_inner(self):
        # Reverse direction: outer writes a non-inline object while pre-store
        # watcher writes a mortal inline int. Outer wins b_objects["0"], pops
        # inner's stale pin, and commits outer into C memory consistently.
        arr = (ctypes.py_object * 2)()
        arr[0] = "init"
        d = arr._objects
        stage = [0]

        def hook(u):
            if stage[0] == 1:
                stage[0] = 2
                arr[0] = int("7777777") + 1

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            stage[0] = 1
            arr[0] = "outer_str"
            junk = [bytearray(40) for _ in range(5000)]
            gc.collect()
            self.assertEqual(arr._objects["0"], 7777778)
            self.assertEqual(arr[0], 7777778)
            del junk
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

    def test_reentrant_watcher_both_inline(self):
        arr = (ctypes.py_object * 2)()
        arr[0] = int("1111111") + 1
        d = arr._objects
        stage = [0]

        def hook(u):
            if stage[0] == 1:
                stage[0] = 2
                arr[0] = int("3333333") + 1

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            stage[0] = 1
            arr[0] = int("2222222") + 1
            junk = [bytearray(40) for _ in range(5000)]
            gc.collect()
            self.assertEqual(arr._objects["0"], 3333334)
            self.assertEqual(arr[0], 3333334)
            del junk
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

    def test_reentrant_watcher_inner_none_supersedes_outer(self):
        arr = (ctypes.py_object * 2)()
        arr[0] = "init"
        d = arr._objects
        stage = [0]

        def hook(u):
            if stage[0] == 1:
                stage[0] = 2
                arr[0] = None

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            stage[0] = 1
            arr[0] = int("4444444") + 1
            # Inner wrote immortal None and superseded outer, so outer aborts
            # b_objects["0"] (leaving "init") and arr[0] holds None safely.
            self.assertEqual(arr._objects["0"], "init")
            self.assertIsNone(arr[0])
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)


class TestCtypesInternalDeallocHook(unittest.TestCase):
    def test_ctypes_pin_does_not_consume_public_dict_watcher_slots(self):
        # Opus Bug 4 / Neon BUG-01: all 5 public dict watcher slots remain
        # available regardless of active ctypes pins.
        wids = []
        try:
            while True:
                wids.append(_testcapi.add_dict_watcher(0))
        except RuntimeError:
            pass
        try:
            self.assertEqual(len(wids), 5)
            arr = (ctypes.py_object * 2)()
            v1 = int("1000000") + 1
            v2 = float("12345.5") + 0.0
            arr[0] = v1
            arr[1] = v2
            del v1, v2
            gc.collect()
            self.assertEqual(arr[0], 1000001)
            self.assertEqual(arr[1], 12345.5)
        finally:
            for w in wids:
                _testcapi.clear_dict_watcher(w)

        arr2 = (ctypes.py_object * 2)()
        arr2[0] = int("2000000") + 1
        arr2[1] = float("67890.25") + 0.0
        wids2 = []
        try:
            while True:
                wids2.append(_testcapi.add_dict_watcher(0))
        except RuntimeError:
            pass
        try:
            self.assertEqual(len(wids2), len(wids))
        finally:
            for w in wids2:
                _testcapi.clear_dict_watcher(w)

    def test_ctypes_teardown_clears_hook_no_spurious_watcher_events(self):
        # Opus Bug 3: tearing down a reloaded _ctypes module must not leave
        # stale public watcher bits on surviving b_objects dicts.
        saved = sys.modules.pop("_ctypes", None)
        try:
            M = importlib.import_module("_ctypes")

            class O(M._SimpleCData):
                _type_ = "O"

            arr = (O * 1)()
            arr[0] = float("12345.5")
            d = arr._objects
            del arr, O, M
            sys.modules.pop("_ctypes", None)
            gc.collect()
        finally:
            if saved is not None:
                sys.modules["_ctypes"] = saved

        wid = _testcapi.add_dict_watcher(0)
        try:
            _testcapi.get_dict_watcher_events()
            d["x"] = 1
            self.assertEqual(_testcapi.get_dict_watcher_events(), [])
        finally:
            _testcapi.clear_dict_watcher(wid)
        del d
        gc.collect()


class TestTypeWatcherRearmSubclassParity(unittest.TestCase):
    def test_type_bases_rearm_subclass_single_notification(self):
        # Opus Bug 2: T.__bases__ = (B,) must notify T's watcher once even when
        # the watcher reads an attribute on subclass S (re-arming S).
        class A:
            tag = "A"

        class B:
            tag = "B"

        class T(A):
            pass

        class S(T):
            pass

        t, s = T(), S()
        _ = t.__doc__
        _ = s.__doc__

        events = []

        def hook(u):
            events.append(1)
            _ = s.__doc__

        wid = _testcapi.add_type_watcher(1)
        _testcapi.watch_type(wid, T)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            T.__bases__ = (B,)
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(len(events), 1)
        self.assertEqual(s.tag, "B")
        self.assertEqual(S.tag, "B")

    def test_type_watcher_rearm_subclass_parity_all_cases(self):
        # Neon BUG-03: match upstream CPython watcher sequence for Base->Sub,
        # Base->Grand, and Sub->Grand re-arming while keeping subclass attribute
        # caches sound across subsequent mutations.
        def run_case(rearm_on, rearm_target):
            class Base:
                x = 1

            class Sub(Base):
                pass

            class Grand(Sub):
                pass

            targets = {"Base": Base, "Sub": Sub, "Grand": Grand}
            events = []
            did = [False]

            def hook(u):
                msg = u.err_msg or ""
                for name in ("Grand", "Sub", "Base"):
                    if f".{name}'" in msg or f"'{name}'" in msg:
                        events.append(name)
                        if name == rearm_on and not did[0]:
                            did[0] = True
                            getattr(targets[rearm_target], "x", None)
                        break

            wid = _testcapi.add_type_watcher(1)
            old, sys.unraisablehook = sys.unraisablehook, hook
            try:
                for c in (Base, Sub, Grand):
                    _testcapi.watch_type(wid, c)
                getattr(Grand, "x", None)
                Base.x = 2
                events.append("|")
                Base.x = 3
                events.append("|")
                Sub.x = 4
            finally:
                sys.unraisablehook = old
                _testcapi.clear_type_watcher(wid)
            return events

        self.assertEqual(
            run_case("Base", "Sub"),
            ["Grand", "Sub", "Base", "|", "|", "Sub"],
        )
        self.assertEqual(
            run_case("Base", "Grand"),
            ["Grand", "Sub", "Base", "|", "|", "Grand", "Sub"],
        )
        self.assertEqual(
            run_case("Sub", "Grand"),
            ["Grand", "Sub", "Base", "|", "|"],
        )

    def test_rearmed_subclass_jit_cache_soundness(self):
        # Verify JIT / type-cache reads on a re-armed subclass observe updates
        # on an untagged ancestor carrying _Py_TPSLOT_STALE_SUBCLASS_TAGS.
        class Base:
            x = 1

        class Sub(Base):
            pass

        class Grand(Sub):
            pass

        def read_sub(o):
            return o.x

        def read_grand(o):
            return o.x

        s, g = Sub(), Grand()
        for _ in range(200):
            self.assertEqual(read_sub(s), 1)
            self.assertEqual(read_grand(g), 1)

        did = [False]

        def hook(u):
            if "Base" in (u.err_msg or "") and not did[0]:
                did[0] = True
                _ = read_sub(s)
                _ = read_grand(g)

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, Base)
            _testcapi.watch_type(wid, Sub)
            _testcapi.watch_type(wid, Grand)
            Base.x = 2
            for _ in range(200):
                self.assertEqual(read_sub(s), 2)
                self.assertEqual(read_grand(g), 2)
            Base.x = 3
            for _ in range(200):
                self.assertEqual(read_sub(s), 3)
                self.assertEqual(read_grand(g), 3)
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)


class TestEmptyDictWatcherOrder(unittest.TestCase):
    def test_empty_dict_added_watcher_clear_no_spurious_cleared(self):
        # Neon BUG-05: d.clear() inside PyDict_EVENT_ADDED on an empty dict
        # sees ma_keys == Py_EMPTY_KEYS and emits no spurious CLEARED event.
        d = {}
        events = []
        stage = [0]

        def hook(u):
            s = stage[0]
            stage[0] += 1
            events.append(("hook", s, len(d), list(d.keys())))
            if s == 0:
                d.clear()

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        _testcapi.watch_dict(wid, d)
        try:
            d["c"] = 0
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        self.assertEqual(len(events), 1)
        self.assertEqual(events[0], ("hook", 0, 0, []))
        self.assertEqual(d, {"c": 0})

    def test_empty_dict_added_watcher_mutates_dict(self):
        # If the ADDED watcher populates the empty dict, both keys survive and
        # only the expected watcher events fire.
        d = {}
        events = []
        stage = [0]

        def hook(u):
            s = stage[0]
            stage[0] += 1
            events.append((s, len(d)))
            if s == 0:
                d["other"] = 99

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        _testcapi.watch_dict(wid, d)
        try:
            d["c"] = 0
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        self.assertEqual(events, [(0, 0), (1, 0)])
        self.assertEqual(d, {"other": 99, "c": 0})

    def test_empty_dict_added_oom_no_spurious_event(self):
        # Drain the dictkeys freelist before enabling set_nomemory(0) so
        # new_keys_object_inline() must allocate from the heap and fail with
        # MemoryError without emitting PyDict_EVENT_ADDED.
        drain = [{f"k{i}": i} for i in range(512)]
        d = {}
        wid = _testcapi.add_dict_watcher(0)
        _testcapi.watch_dict(wid, d)
        try:
            _testcapi.get_dict_watcher_events()
            raised = False
            _testcapi.set_nomemory(0)
            try:
                d["c"] = 0
            except MemoryError:
                raised = True
            finally:
                _testcapi.remove_mem_hooks()
            self.assertTrue(raised)
            self.assertEqual(_testcapi.get_dict_watcher_events(), [])
            self.assertEqual(d, {})
        finally:
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)
            del drain


class TestPropertyReinitNoSpuriousTypeWatchers(unittest.TestCase):
    def test_property_reinit_no_spurious_type_watchers_and_keeps_armed(self):
        # Neon BUG-06: property.__init__() must invalidate internal lookup/JIT
        # caches without firing user PyType_Watch callbacks on unrelated OR
        # owning classes, while keeping both classes' version tags armed.
        class Unrelated:
            x = 1

        p = property(lambda self: 10)

        class Owner:
            val = p

        inst = Owner()
        for _ in range(200):
            self.assertEqual(inst.val, 10)

        events = []

        def hook(u):
            msg = u.err_msg or ""
            if "Unrelated" in msg:
                events.append("Unrelated")
            elif "Owner" in msg:
                events.append("Owner")

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, Unrelated)
            _testcapi.watch_type(wid, Owner)
            _ = Unrelated.x
            _ = Owner.val
            p.__init__(lambda self: 20)
            self.assertEqual(events, [])
            for _ in range(200):
                self.assertEqual(inst.val, 20)
            # Subsequent real mutations still fire watchers on both classes.
            Unrelated.x = 2
            Owner.y = 3
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(events, ["Unrelated", "Owner"])


class TestPycLoadedFinalizerAndWeakrefPrelowering(unittest.TestCase):
    def _load_unlowered_function(self, src, func_name, ns):
        # Compile -> marshal.dumps -> marshal.loads simulates loading a fresh
        # .pyc code object whose IR has not been lowered yet.
        mod_code = marshal.loads(marshal.dumps(compile(src, "<pyc_test>", "exec")))
        fn_code = None
        for c in mod_code.co_consts:
            if isinstance(c, types.CodeType) and c.co_name == func_name:
                fn_code = c
                break
        self.assertIsNotNone(fn_code)
        return types.FunctionType(fn_code, ns, func_name)

    def test_pyc_aliased_del_and_bound_method_del_under_oom(self):
        hits = []
        fn_plain = self._load_unlowered_function(
            "def my_fin(self):\n    hits.append(1)\n",
            "my_fin",
            {"hits": hits},
        )
        fn_bound = self._load_unlowered_function(
            "def bound_fin(holder):\n    hits.append(2)\n",
            "bound_fin",
            {"hits": hits},
        )

        class A:
            pass

        A.__del__ = fn_plain

        class Holder:
            pass

        holder = Holder()

        class B:
            pass

        B.__del__ = types.MethodType(fn_bound, holder)

        a = A()
        b = B()
        # Pre-allocate list storage so hits.append() needs no heap allocation.
        hits[:] = [0, 0]
        hits.clear()

        _testcapi.set_nomemory(0)
        try:
            del a
            del b
        finally:
            _testcapi.remove_mem_hooks()

        self.assertEqual(hits, [1, 2])

    def test_pyc_weakref_callback_and_bound_method_under_oom(self):
        hits = []
        cb_plain = self._load_unlowered_function(
            "def wr_cb(ref):\n    hits.append(1)\n",
            "wr_cb",
            {"hits": hits},
        )
        cb_bound = self._load_unlowered_function(
            "def wr_bound_cb(holder, ref):\n    hits.append(2)\n",
            "wr_bound_cb",
            {"hits": hits},
        )
        cb_proxy = self._load_unlowered_function(
            "def wr_proxy_cb(p):\n    hits.append(3)\n",
            "wr_proxy_cb",
            {"hits": hits},
        )

        class Target:
            pass

        class Holder:
            pass

        holder = Holder()
        t1, t2, t3 = Target(), Target(), Target()
        r1 = weakref.ref(t1, cb_plain)
        r2 = weakref.ref(t2, types.MethodType(cb_bound, holder))
        p3 = weakref.proxy(t3, cb_proxy)

        hits[:] = [0, 0, 0]
        hits.clear()

        _testcapi.set_nomemory(0)
        try:
            del t1
            del t2
            del t3
        finally:
            _testcapi.remove_mem_hooks()

        self.assertEqual(hits, [1, 2, 3])
        self.assertIsNone(r1())
        self.assertIsNone(r2())
        del p3


if __name__ == "__main__":
    unittest.main()
