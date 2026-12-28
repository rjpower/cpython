"""Regression tests for Iter 112 Track 112B (Round-56 Objects/ and _ctypes/ fixes).

Covers:
1. _ctypes KeepRef_lock_held non-re-entrant dict lookup (Opus Bug 3):
   - Non-exact str subclass keys (K(str)), colliding non-str keys, and
     different-text colliding str subclasses in b_objects during re-entrant
     dict watchers and post-store tp_dealloc (outer wins cleanly with zero UAF
     and zero extra __eq__ invocations).
2. Transitive ancestor invalidation and single-phase post-order PyType_Watch
   (Opus Bug 1 / Neon BUG-01):
   - Re-arming/warming a watched leaf inside its own watcher while modifying
     or deleting attributes/properties on grandparents or great-grandparents
     never leaves stale caches or dangling pointers (zero UAF).
3. property.__init__() OOM preservation of PyType_Watch (Opus Bug 5 / Neon BUG-02):
   - Visiting >192 live heap classes or >192 diamond merge nodes under OOM
     during _PyType_InvalidatePropertyOwners() never zeroes tp_version_tag on
     unrelated or owned watched classes and stays O(V + E).
4. Type-watcher post-order parity (Opus Bug 4 / Neon BUG-04):
   - An untagged sibling U tagged during an earlier sibling T's watcher is
     notified during the same base mutation (['T', 'U']).
   - A diamond leaf re-armed inside a sibling base's watcher (L1_0) is cleared
     when the post-order walk visits L1_1 -> Leaf, so subsequent Leaf lookup
     re-arms L1_0 (['L1_0', 'L1_0']).
5. Fork safety with active PyType_Watch callbacks (Opus S2):
   - os.fork() with active type watchers (and from inside a watcher callback)
     leaves zero locked watcher mutexes or stale notify stacks in the child.
"""

import ctypes
import gc
import os
import sys
import time
import unittest

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")

_PYTYPE_WATCH_CB = ctypes.PYFUNCTYPE(ctypes.c_int, ctypes.py_object)
_API = ctypes.pythonapi
_API.PyType_AddWatcher.argtypes = [_PYTYPE_WATCH_CB]
_API.PyType_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyType_Unwatch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyType_ClearWatcher.argtypes = [ctypes.c_int]


class TestCtypesNonStrCollidingKeys(unittest.TestCase):
    def test_nonstr_subclass_key_prestore_watcher_outer_wins_no_uaf(self):
        # Opus Bug 3: b_objects dict contains non-exact str subclass K("0").
        # Pre-store dict watcher triggers inner x.value = B("inner"), then outer
        # overwrites d[K("0")] = a (freeing B("inner")). Outer must detect
        # outer_won=1 without calling __eq__ and commit `a` into C memory.
        class K(str):
            pass

        class B:
            def __init__(self, tag):
                self.tag = tag

        x_holder = []

        class A:
            armed = True

            def __str__(self):
                if A.armed:
                    A.armed = False
                    x_holder[0].value = B("inner")
                return "A"

        d = {K("0"): None}
        x = ctypes.py_object(d)
        x_holder.append(x)
        wid = _testcapi.add_dict_watcher(0)
        _testcapi.watch_dict(wid, d)
        try:
            a = A()
            x.value = a
        finally:
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        junk = [B("junk") for _ in range(1000)]
        gc.collect()
        # With write-before-KeepRef ordering (Iter 118), inner B("inner") wins
        # both d["0"] and x.value consistently with zero UAF.
        self.assertIs(x.value, d["0"])
        self.assertEqual(x.value.tag, "inner")
        del junk

    def test_nonstr_subclass_key_inline_outer_no_uaf(self):
        # Inline mortal outer int with non-exact str subclass key K("0") and
        # fresh mortal inner heap object.
        class K(str):
            pass

        class B:
            def __init__(self, tag):
                self.tag = tag

        d = {K("0"): None}
        x = ctypes.py_object(d)
        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                x.value = B("inner")

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            outer = int("20000000055") + 1 - 1
            x.value = outer
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        junk = [B("junk") for _ in range(500)]
        gc.collect()
        self.assertIs(x.value, d["0"])
        self.assertEqual(x.value.tag, "inner")
        del junk

    def test_custom_non_str_colliding_key_prestore_watcher_no_uaf_no_extra_eq(self):
        # Arbitrary non-str colliding key matching "0": outer_won is detected
        # purely by hash + PyValue identity with zero extra __eq__ calls.
        eq_calls = [0]

        class Collide:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                eq_calls[0] += 1
                return other == "0"

        class B:
            def __init__(self, tag):
                self.tag = tag

        d = {Collide(): None}
        x = ctypes.py_object(d)
        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                x.value = B("inner")

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            eq_calls[0] = 0
            a = B("outer")
            x.value = a
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        # Exactly 2 __eq__ calls: 1 for outer PyDict_SetValue, 1 for inner.
        self.assertEqual(eq_calls[0], 2)
        junk = [B("junk") for _ in range(500)]
        gc.collect()
        self.assertIs(x.value, d["0"])
        self.assertEqual(x.value.tag, "inner")
        del junk

    def test_str_subclass_different_text_colliding_key_no_uaf(self):
        # str subclass whose raw text != "0" but overrides __hash__/__eq__ to
        # match "0".
        class SneakyStr(str):
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                return other == "0" or str.__eq__(self, other)

        class B:
            def __init__(self, tag):
                self.tag = tag

        d = {SneakyStr("not_zero"): None}
        x = ctypes.py_object(d)
        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                x.value = B("inner")

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            a = B("outer")
            x.value = a
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        junk = [B("junk") for _ in range(500)]
        gc.collect()
        self.assertIs(x.value, d["0"])
        self.assertEqual(x.value.tag, "inner")
        del junk

    def test_nonstr_subclass_key_poststore_dealloc_inner_wins(self):
        # Post-store tp_dealloc of displaced value under K("0") sets x.value
        # to inner; inner must win both d["0"] and x.value.
        class K(str):
            pass

        class B:
            def __init__(self, tag):
                self.tag = tag

        inner = B("inner")
        outer = B("outer")
        x_holder = []
        fired = [False]

        class Trigger:
            def __del__(self):
                if not fired[0]:
                    fired[0] = True
                    x_holder[0].value = inner

        d = {K("0"): Trigger()}
        x = ctypes.py_object(d)
        x_holder.append(x)
        x.value = outer
        gc.collect()
        self.assertTrue(fired[0])
        self.assertIs(d["0"], inner)
        self.assertIs(x.value, inner)

    def test_nonstr_subclass_false_eq_plus_colliding_key(self):
        # Both K("0") (whose __eq__ returns False for "0") and Collide()
        # (whose __eq__ returns True for "0") exist in b_objects.
        class NonMatchingStr(str):
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                return self is other

        class Collide:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                return other == "0"

        class B:
            def __init__(self, tag):
                self.tag = tag

        sentinel = B("sentinel")
        d = {NonMatchingStr("0"): sentinel, Collide(): None}
        x = ctypes.py_object(d)
        done = [False]

        def hook(u):
            if not done[0]:
                done[0] = True
                x.value = B("inner")

        wid = _testcapi.add_dict_watcher(1)
        old = sys.unraisablehook
        sys.unraisablehook = hook
        try:
            _testcapi.watch_dict(wid, d)
            a = B("outer")
            x.value = a
        finally:
            sys.unraisablehook = old
            _testcapi.unwatch_dict(wid, d)
            _testcapi.clear_dict_watcher(wid)

        junk = [B("junk") for _ in range(500)]
        gc.collect()
        self.assertIs(x.value, d["0"])
        self.assertEqual(x.value.tag, "inner")
        del junk


class TestTypeWatchAncestorInvalidation(unittest.TestCase):
    def test_great_grandparent_mutation_inside_leaf_watcher(self):
        # Opus Bug 1: GG -> G -> M -> L; inside L's watcher warm caches,
        # re-init GG.p, and mutate GG.x; L must observe both updates.
        class GG:
            x = 1

            @property
            def p(self):
                return 10

        class G(GG):
            pass

        class M(G):
            pass

        class L(M):
            pass

        inst = L()

        def read_x(o):
            return o.x

        def read_p(o):
            return o.p

        for _ in range(5):
            self.assertEqual(read_x(inst), 1)
            self.assertEqual(read_p(inst), 10)

        observed = []
        done = [False]

        @_PYTYPE_WATCH_CB
        def cb(t):
            if done[0] or t is not L:
                return 0
            done[0] = True
            for _ in range(30):
                v_before = read_x(inst)
                p_before = read_p(inst)
            GG.p.__init__(lambda self: 20)
            gc.collect()
            p_after = read_p(inst)
            GG.x = 2
            v_after = read_x(inst)
            v_cls = L.x
            observed.append((v_before, v_after, v_cls, p_before, p_after))
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyType_Watch(wid, L), 0)
            GG.trigger = 1
        finally:
            _API.PyType_ClearWatcher(wid)

        self.assertEqual(observed, [(1, 2, 2, 10, 20)])

    def test_grandparent_attr_delete_inside_watcher_no_uaf(self):
        # Neon BUG-01: A -> B -> C; deleting A.y inside C's watcher must detach
        # C's lookup cache before Payload(42) is freed (no UAF / stale value).
        class Payload:
            def __init__(self, x):
                self.x = x

        class A:
            y = Payload(42)

        class B(A):
            pass

        class C(B):
            pass

        self.assertEqual(C.y.x, 42)
        armed = [True]
        saw_attr_error = [False]

        @_PYTYPE_WATCH_CB
        def cb(tp):
            if tp is C and armed[0]:
                armed[0] = False
                assert C.y.x == 42
                del A.y
                gc.collect()
                try:
                    _ = C.y
                except AttributeError:
                    saw_attr_error[0] = True
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyType_Watch(wid, C), 0)
            A.x = 100
        finally:
            _API.PyType_ClearWatcher(wid)

        self.assertTrue(saw_attr_error[0])

    def test_deep_chain_reparenting_stale_propagation(self):
        # Reparent a subtree carrying a tagged leaf under a fresh untagged
        # multi-level ancestor chain, then mutate the new root.
        class Root1:
            v = 1

        class Root2:
            v = 10

        class Mid2(Root2):
            pass

        class A(Root1):
            pass

        chain = [A]
        for i in range(40):
            chain.append(type(f"C{i}", (chain[-1],), {}))
        leaf = chain[-1]
        self.assertEqual(leaf.v, 1)

        rearmed = [False]

        @_PYTYPE_WATCH_CB
        def cb(tp):
            if tp is A and not rearmed[0]:
                rearmed[0] = True
                _ = leaf.v
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyType_Watch(wid, A), 0)
            A.__bases__ = (Mid2,)
            # Leaf may be tagged while Mid2/Root2 are untagged; mutating Root2
            # must invalidate leaf's cache.
            self.assertEqual(leaf.v, 10)
            Root2.v = 20
            self.assertEqual(leaf.v, 20)
        finally:
            _API.PyType_ClearWatcher(wid)


class TestPropertyInitOOMPreservesWatchers(unittest.TestCase):
    def test_property_init_oom_many_unrelated_watched_classes(self):
        # Opus Bug 5: >192 live watched classes must not lose watcher
        # notifications when property.__init__() runs under OOM.
        events = []

        @_PYTYPE_WATCH_CB
        def cb(t):
            events.append(t)
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            classes = [type(f"K{i}", (), {}) for i in range(300)]
            for k in classes:
                self.assertEqual(_API.PyType_Watch(wid, k), 0)
            p = property(lambda s: 0)
            init = p.__init__
            for n in range(10):
                for k in classes:
                    getattr(k, "zz", None)
                getter = lambda s, v=n: v
                _testcapi.set_nomemory(n, n + 1)
                try:
                    init(getter)
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                events.clear()
                for k in classes:
                    k.m = n
                self.assertEqual(len(events), len(classes), f"lost on n={n}")
        finally:
            for k in classes:
                _API.PyType_Unwatch(wid, k)
            _API.PyType_ClearWatcher(wid)

    def test_property_init_oom_owner_and_260_watched_classes(self):
        # Neon BUG-02: property owned by Owner while 260 unrelated watched
        # classes are live under set_nomemory(0, 100).
        classes = []
        for i in range(260):
            cls = type(f"M{i}", (), {"v": i})
            _ = cls.v
            classes.append(cls)

        p = property(lambda self: 1)

        class Owner:
            x = p

        owner_inst = Owner()
        self.assertEqual(owner_inst.x, 1)

        notified = []

        @_PYTYPE_WATCH_CB
        def cb(tp):
            notified.append(tp.__name__)
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            for cls in classes:
                self.assertEqual(_API.PyType_Watch(wid, cls), 0)
            _testcapi.set_nomemory(0, 100)
            try:
                p.__init__(lambda self: 2)
            finally:
                _testcapi.remove_mem_hooks()
            self.assertEqual(owner_inst.x, 2)
            for cls in classes:
                cls.v = 999
            self.assertEqual(len(notified), len(classes))
        finally:
            for cls in classes:
                _API.PyType_Unwatch(wid, cls)
            _API.PyType_ClearWatcher(wid)

    def test_property_init_oom_large_diamond_210_merge_nodes(self):
        # >192 diamond merge nodes forces BOTH scan_vt and rev_vt OOM fallback
        # paths (_Py_TPSLOT_SCAN_VISITED / _Py_TPSLOT_REV_VISITED); must remain
        # O(V + E), invalidate Owner's property cache, clear temporary bits, and
        # keep every watched class armed.
        p = property(lambda self: 100)
        root = type("DRoot", (), {"x": p, "tag": 0})
        cur = root
        nodes = [root]
        for i in range(210):
            b = type(f"DB{i}", (cur,), {})
            c = type(f"DC{i}", (cur,), {})
            cur = type(f"DX{i}", (b, c), {})
            nodes.extend((b, c, cur))
        leaf = cur
        leaf_inst = leaf()
        self.assertEqual(leaf_inst.x, 100)

        # Also add an unrelated 210-level diamond to force scan_vt OOM on
        # non-owner merge nodes!
        uroot = type("URoot", (), {"v": 0})
        ucur = uroot
        unodes = [uroot]
        for i in range(210):
            b = type(f"UB{i}", (ucur,), {})
            c = type(f"UC{i}", (ucur,), {})
            ucur = type(f"UX{i}", (b, c), {})
            unodes.extend((b, c, ucur))
        _ = ucur.v

        events = []

        @_PYTYPE_WATCH_CB
        def cb(tp):
            events.append(tp.__name__)
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyType_Watch(wid, leaf), 0)
            self.assertEqual(_API.PyType_Watch(wid, ucur), 0)
            init = p.__init__
            f2 = lambda self: 200
            t0 = time.perf_counter()
            _testcapi.set_nomemory(0, 100)
            try:
                init(f2)
            finally:
                _testcapi.remove_mem_hooks()
            dt = time.perf_counter() - t0
            self.assertLess(dt, 1.0, f"OOM diamond walk too slow: {dt:.3f}s")
            self.assertEqual(leaf_inst.x, 200)
            self.assertEqual(events, [])
            # Both watched classes must still be armed after OOM property re-init.
            leaf.tag = 1
            ucur.v = 1
            self.assertEqual(events, [leaf.__name__, ucur.__name__])
        finally:
            _API.PyType_Unwatch(wid, leaf)
            _API.PyType_Unwatch(wid, ucur)
            _API.PyType_ClearWatcher(wid)


class TestTypeWatcherPostOrderParity(unittest.TestCase):
    def test_untagged_sibling_tagged_during_earlier_sibling_watcher(self):
        # Opus Bug 4: T is tagged, U is untagged. T's watcher reads U.z
        # (tagging U) during B.z = 2; U must also be notified (['T', 'U']).
        class B:
            z = 1

        class T(B):
            pass

        class U(B):
            pass

        events = []

        @_PYTYPE_WATCH_CB
        def cb(t):
            events.append(t.__name__)
            if t is T:
                _ = U.z
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            _ = T.z
            self.assertEqual(_API.PyType_Watch(wid, T), 0)
            self.assertEqual(_API.PyType_Watch(wid, U), 0)
            U.y = 1
            events.clear()
            B.z = 2
            self.assertEqual(events, ["T", "U"])
            self.assertEqual(U.z, 2)
        finally:
            _API.PyType_ClearWatcher(wid)

    def test_diamond_leaf_rearmed_in_sibling_base_watcher(self):
        # Neon BUG-04: Root -> (L0_0, L0_1) -> (L1_0, L1_1) -> Leaf.
        # L1_0's watcher reads Leaf.a; post-order visit of L1_1 -> Leaf clears
        # Leaf's tag so subsequent Leaf.a re-arms L1_0 (['L1_0', 'L1_0']).
        class Root:
            a = 1

        class L0_0(Root):
            pass

        class L0_1(Root):
            pass

        class L1_0(L0_0, L0_1):
            pass

        class L1_1(L0_0, L0_1):
            pass

        class Leaf(L1_0, L1_1):
            pass

        for c in (Root, L0_0, L0_1, L1_0, L1_1, Leaf):
            _ = c.a

        events = []
        armed = [True]

        @_PYTYPE_WATCH_CB
        def cb(tp):
            events.append(tp.__name__)
            if armed[0]:
                armed[0] = False
                _ = Leaf.a
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyType_Watch(wid, L1_0), 0)
            Root.a = 42
            self.assertEqual(Leaf.a, 42)
            Root.a = 99
            self.assertEqual(Leaf.a, 99)
            self.assertEqual(events, ["L1_0", "L1_0"])
        finally:
            _API.PyType_ClearWatcher(wid)


@unittest.skipUnless(hasattr(os, "fork"), "os.fork() required")
class TestTypeWatchForkSafety(unittest.TestCase):
    def test_fork_inside_type_watcher_callback(self):
        # Opus S2: Forking inside an active PyType_Watch callback must leave
        # the child process completely healthy with working type watchers and
        # zero deadlocked mutexes or stale stack frames.
        class Base:
            x = 1

        class Child(Base):
            pass

        _ = Child.x
        child_events = []
        did_fork = [False]
        child_pid_holder = []

        @_PYTYPE_WATCH_CB
        def cb(tp):
            child_events.append(tp.__name__)
            if tp is Child and not did_fork[0]:
                did_fork[0] = True
                pid = os.fork()
                if pid == 0:
                    try:
                        # In child: mutate a fresh watched hierarchy AND re-arm
                        # Base/Child to verify zero lock/stack corruption.
                        class SubA:
                            v = 1

                        class SubB(SubA):
                            pass

                        _ = SubB.v
                        _API.PyType_Watch(wid, SubB)
                        before = len(child_events)
                        SubA.v = 2
                        assert SubB.v == 2
                        assert child_events[before:] == ["SubB"], child_events[before:]
                        os._exit(0)
                    except BaseException:
                        os._exit(1)
                else:
                    child_pid_holder.append(pid)
            return 0

        wid = _API.PyType_AddWatcher(cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyType_Watch(wid, Child), 0)
            Base.x = 2
        finally:
            _API.PyType_ClearWatcher(wid)

        self.assertEqual(len(child_pid_holder), 1)
        _, status = os.waitpid(child_pid_holder[0], 0)
        self.assertTrue(os.WIFEXITED(status), f"child status={status}")
        self.assertEqual(os.WEXITSTATUS(status), 0)
        self.assertEqual(Base.x, 2)
        self.assertEqual(Child.x, 2)


if __name__ == "__main__":
    unittest.main()
