"""Regression tests for Iter 108 Track 108B (Round 52 Objects/** fixes).

Covers:
- R52-N03 (CRITICAL pure-Python CHA soundness): Objects/typeobject.c
  (type_set_bases_unlocked, PyType_Modified, type_ready) — invalidate ancestor
  BaseSlot CHA guards BEFORE updating tp_mro/tp_primary_supers or invoking
  Python Meta.mro()/type watchers so GetAttr.BaseSlot/StoreAttr.BaseSlot can
  never bypass shadowing attributes or @property.setter.
- R52-N04: Objects/typeobject.c (type_mark_anc_slot_shadow_unlocked) —
  re-version an ancestor type for BaseSlot CHA shadow invalidation without
  firing spurious PyType_Watch callbacks on the ancestor or unrelated sibling
  subclasses, while keeping tp_version_tag non-zero.
- R52-O04 & R52-N05: Objects/typeobject.c (type_invalidate_caches_only,
  type_set_bases_unlocked) — re-version caches instead of silently zeroing
  tp_version_tag so re-armed subclasses and str-subclass __eq__ re-tagged
  types keep receiving PyType_Watch notifications without stale caches, and
  type_set_bases_unlocked fires watchers once (not twice).
- R52-O05, R52-N01, R52-N02: Objects/typeobject.c (watched_type_list,
  type_traverse, _PyType_TraverseStatic) — hide intrusive tp_cache OOM queue
  links from type_traverse() so gc.get_referents()/gc.get_referrers() never
  leak phantom sibling edges, and deliver nested OOM notifications
  synchronously without 1-bit collapse or cross-frame stealing.
- R52-O08: Objects/dictobject.c (dict_popitem_impl) — shrink dk_nentries only
  to the popped entry index (not past earlier deleted holes) so live dict
  iterators still raise RuntimeError on subsequent inserts.
"""

import gc
import sys
import unittest

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestBaseSlotCHASoundness(unittest.TestCase):
    def test_set_bases_meta_mro_invalidates_baseslot_before_python(self):
        # R52-N03 exact pure-Python repro: GetAttr.BaseSlot & StoreAttr.BaseSlot
        # must never bypass Child's shadowing class attr or @property.setter
        # during Child.__bases__ = (Base,) inside Meta.mro().
        class Base:
            __slots__ = ("a", "b")

            def __init__(self, a, b):
                self.a = a
                self.b = b

        subs = [type(f"S{i}", (Base,), {"__slots__": ()}) for i in range(5)]

        def read_a(o):
            return o.a

        def write_b(o, v):
            o.b = v

        warm = [subs[i](i + 1, i + 10) for i in range(5)]
        for i in range(5000):
            read_a(warm[i % 5])
            write_b(warm[i % 5], i)

        class Other:
            __slots__ = ("a", "b")

        setter_calls = []

        class Child(Other):
            __slots__ = ()
            a = 999

            @property
            def b(self):
                return 888

            @b.setter
            def b(self, v):
                setter_calls.append(v)

        observed = []

        class Meta(type):
            def mro(cls):
                m = super().mro()
                if cls.__name__ == "GrandChild" and Base in Child.__bases__:
                    c = Child.__new__(Child)
                    Base.a.__set__(c, 123)
                    Base.b.__set__(c, 456)
                    observed.append(("READ_A", read_a(c)))
                    write_b(c, 777)
                    observed.append(("SLOT_B", Base.b.__get__(c)))
                    observed.append(("SETTER", list(setter_calls)))
                return m

        class GrandChild(Child, metaclass=Meta):
            __slots__ = ()

        Child.__bases__ = (Base,)
        self.assertEqual(
            observed,
            [("READ_A", 999), ("SLOT_B", 456), ("SETTER", [777])],
        )
        # Also verify after __bases__ assignment completes.
        c2 = Child.__new__(Child)
        Base.a.__set__(c2, 11)
        Base.b.__set__(c2, 22)
        self.assertEqual(read_a(c2), 999)
        write_b(c2, 333)
        self.assertEqual(Base.b.__get__(c2), 22)
        self.assertEqual(setter_calls, [777, 333])

    def test_set_bases_grandchild_shadow_invalidates_baseslot_before_meta_mro(self):
        # Child itself has no shadowing attr, but its existing subclass
        # GrandChild shadows Base.a; reparenting Child onto Base must mark Base
        # shadowed before GrandChild's Meta.mro() executes.
        class Base:
            __slots__ = ("a",)

            def __init__(self, a):
                self.a = a

        subs = [type(f"SB{i}", (Base,), {"__slots__": ()}) for i in range(5)]

        def read_a(o):
            return o.a

        warm = [subs[i](i + 1) for i in range(5)]
        for i in range(5000):
            read_a(warm[i % 5])

        class Other:
            __slots__ = ("a",)

        class Child(Other):
            __slots__ = ()

        observed = []

        class Meta(type):
            def mro(cls):
                m = super().mro()
                if cls.__name__ == "GreatGrand" and Base in Child.__bases__:
                    g = GrandChild.__new__(GrandChild)
                    Base.a.__set__(g, 42)
                    observed.append(read_a(g))
                return m

        class GrandChild(Child):
            __slots__ = ()
            a = "shadowed"

        class GreatGrand(GrandChild, metaclass=Meta):
            __slots__ = ()

        Child.__bases__ = (Base,)
        self.assertEqual(observed, ["shadowed"])

    def test_baseslot_shadow_does_not_fire_spurious_ancestor_watchers(self):
        # R52-N04 exact repro + verify Base watcher remains armed afterwards
        # and BaseSlot guard is genuinely invalidated.
        class Base:
            __slots__ = ("a",)

            def __init__(self, v):
                self.a = v

        subs = [type(f"S{i}", (Base,), {"__slots__": ()}) for i in range(5)]

        def read_one(o):
            return o.a

        warm = [subs[i](i + 1) for i in range(5)]
        for i in range(5000):
            read_one(warm[i % 5])

        wid = _testcapi.add_type_watcher(0)
        try:
            _testcapi.watch_type(wid, Base)
            _testcapi.watch_type(wid, subs[0])
            _ = Base.a
            _ = subs[0].a
            _testcapi.get_type_modified_events()

            # Defining a shadowing subclass must NOT notify Base or S0.
            class Shadow(Base):
                __slots__ = ()
                a = 999

            ev_new = [t.__name__ for t in _testcapi.get_type_modified_events()]
            self.assertEqual(ev_new, [])

            # BaseSlot fast path must have been invalidated for Shadow.
            sh = Shadow.__new__(Shadow)
            Base.a.__set__(sh, 123)
            self.assertEqual(read_one(sh), 999)

            # Mutating an existing subclass to shadow 'a' must also NOT fire
            # Base or S0 watchers.
            subs[1].a = 777
            ev_mut = [t.__name__ for t in _testcapi.get_type_modified_events()]
            self.assertEqual(ev_mut, [])
            self.assertEqual(read_one(warm[1]), 777)

            # Base must STILL have a valid non-zero version tag so real
            # modifications on Base still fire Base's watcher.
            Base.extra = 1
            ev_base = [t.__name__ for t in _testcapi.get_type_modified_events()]
            self.assertIn("Base", ev_base)
            self.assertIn("S0", ev_base)
        finally:
            _testcapi.clear_type_watcher(wid)


class TestTypeInvalidateCachesOnlyAndSetBasesWatchers(unittest.TestCase):
    def test_rearmed_subclass_keeps_receiving_watcher_notifications(self):
        # R52-O04 Case A: C's watcher re-arms watched subclass D; post-write
        # cache invalidation must not zero D's version tag or drop D.y = 2
        # notifications, and must still invalidate stale D.x caches.
        class C:
            x = 0

        class D(C):
            pass

        events_sub = []

        def hook_sub(u):
            msg = u.err_msg or ""
            if repr(D) in msg:
                events_sub.append("D")
            elif repr(C) in msg:
                events_sub.append("C")
                _ = D.x  # re-arms D (and C)

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook_sub
        try:
            _testcapi.watch_type(wid, C)
            _testcapi.watch_type(wid, D)
            self.assertEqual(D.x, 0)
            C.x = 1
            # Caches must be fresh (no stale 0!) and D must remain armed.
            self.assertEqual(D.x, 1)
            self.assertEqual(D().x, 1)
            D.y = 2
            self.assertEqual(D.y, 2)
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(events_sub, ["D", "C", "D"])

    def test_str_subclass_eq_rearm_keeps_receiving_watcher_notifications(self):
        # R52-O04 Case B: colliding str-subclass __eq__ re-arms T during
        # type_set_doc / type_set_module; post-write cache invalidation must
        # keep T armed so subsequent writes continue notifying watchers.
        for attr in ("__doc__", "__module__"):
            with self.subTest(attr=attr):
                armed = False
                events_eq = []

                class K(str):
                    def __hash__(self):
                        return hash(attr)

                    def __eq__(self, other):
                        if armed:
                            getattr(T, "zzz", None)
                        return str.__eq__(self, other)

                T = type("T", (), {K("k"): 1})

                def hook_eq(u):
                    if repr(T) in (u.err_msg or ""):
                        events_eq.append("T")

                wid = _testcapi.add_type_watcher(1)
                old, sys.unraisablehook = sys.unraisablehook, hook_eq
                try:
                    _testcapi.watch_type(wid, T)
                    getattr(T, "zzz", None)
                    armed = True
                    for i in range(3):
                        setattr(T, attr, f"val_{i}")
                        self.assertEqual(getattr(T, attr), f"val_{i}")
                finally:
                    armed = False
                    sys.unraisablehook = old
                    _testcapi.clear_type_watcher(wid)

                self.assertEqual(events_eq, ["T", "T", "T"])

    def test_set_bases_watcher_rearm_fires_once(self):
        # R52-N05 exact repro: Child.__bases__ = (Base,) must fire Child's
        # watcher once (not twice) even when the watcher reads Child.a.
        class Base:
            a = 1
            from_base = "base_val"

        class Other:
            a = 2
            from_base = "other_val"

        class Child(Other):
            a = 999

        wid1 = _testcapi.add_type_watcher(1)
        wid0 = _testcapi.add_type_watcher(0)
        old = sys.unraisablehook

        def hook(u):
            _ = Child.a

        try:
            _testcapi.watch_type(wid1, Child)
            _testcapi.watch_type(wid0, Child)
            self.assertEqual(Child.a, 999)
            self.assertEqual(Child.from_base, "other_val")
            _testcapi.get_type_modified_events()
            sys.unraisablehook = hook
            Child.__bases__ = (Base,)
            evs = [t.__name__ for t in _testcapi.get_type_modified_events()]
            self.assertEqual(Child.from_base, "base_val")
            self.assertEqual(Child().from_base, "base_val")
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid1)
            _testcapi.clear_type_watcher(wid0)

        self.assertEqual(evs, ["Child"])

    def test_reversion_caches_only_stacked_diamond_is_linear(self):
        # Re-arming the top of a 30-level stacked diamond (2^30 paths) inside
        # Root's watcher must re-version in O(N) without hanging or dropping
        # subsequent notifications.
        class Root:
            x = 0

        top = Root
        for i in range(30):
            b = type(f"DB{i}", (top,), {})
            c = type(f"DC{i}", (top,), {})
            top = type(f"DA{i}", (b, c), {})

        rearmed = [False]
        events = []

        def hook(u):
            msg = u.err_msg or ""
            if repr(Root) in msg:
                events.append("Root")
                if not rearmed[0]:
                    rearmed[0] = True
                    _ = top.x
            elif repr(top) in msg:
                events.append("top")

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, Root)
            _testcapi.watch_type(wid, top)
            self.assertEqual(top.x, 0)
            Root.x = 1
            self.assertEqual(top.x, 1)
            self.assertEqual(top().x, 1)
            top.y = 2
            self.assertEqual(top.y, 2)
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(events, ["top", "Root", "top"])


class TestWatchedTypeListOOMGCAndNestedNotify(unittest.TestCase):
    def test_oom_overflow_no_gc_referents_or_referrers_leak(self):
        # R52-O05(a) & R52-N01: intrusive tp_cache overflow links must never
        # appear in gc.get_referents() or gc.get_referrers().
        class Root:
            x = 0

        kids = [type(f"K{i}", (Root,), {}) for i in range(25)]
        kid_set = set(kids)
        leaked_referents = []
        leaked_referrers = []
        checked = [False]

        def hook(u):
            _testcapi.remove_mem_hooks()
            if not checked[0]:
                checked[0] = True
                for k in kids:
                    refs = [
                        r for r in gc.get_referents(k)
                        if isinstance(r, type) and r in kid_set and r is not k
                    ]
                    if refs:
                        leaked_referents.append((k.__name__, [r.__name__ for r in refs]))
                    rfrs = [
                        r for r in gc.get_referrers(k)
                        if isinstance(r, type) and r in kid_set and r is not k
                    ]
                    if rfrs:
                        leaked_referrers.append((k.__name__, [r.__name__ for r in rfrs]))
                gc.collect()

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for k in kids:
                _testcapi.watch_type(wid, k)
                self.assertEqual(k.x, 0)
            _ = Root.x
            _testcapi.set_nomemory(0, 1)
            try:
                Root.x = 1
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(leaked_referents, [])
        self.assertEqual(leaked_referrers, [])
        for k in kids:
            self.assertEqual(k.x, 1)

    def test_nested_oom_delivers_synchronously_before_inner_returns(self):
        # R52-O05(b): nested OOM modification on Mid must synchronously notify
        # ALL mid_kids before Mid.y = 1 returns, even for mid_kids already
        # queued on the outer Root2 OOM overflow list.
        class Root2:
            x = 0

        class Mid(Root2):
            y = 0

        outer_kids = [type(f"O{i}", (Root2,), {}) for i in range(20)]
        mid_kids = [type(f"M{i}", (Mid,), {}) for i in range(20)]
        all_kids = outer_kids + mid_kids
        names = {k: k.__name__ for k in all_kids}
        counts = {names[k]: 0 for k in all_kids}
        nested_done = [False]
        after_inner_zero = []

        def hook(u):
            _testcapi.remove_mem_hooks()
            msg = u.err_msg or ""
            for k in all_kids:
                nm = names[k]
                if f".{nm}'" in msg or f"'{nm}'" in msg:
                    counts[nm] += 1
                    break
            if not nested_done[0]:
                nested_done[0] = True
                for k in mid_kids:
                    _ = k.y
                _testcapi.set_nomemory(0, 2)
                try:
                    Mid.y = 1
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                after_inner_zero.extend(
                    sorted(names[k] for k in mid_kids if counts[names[k]] == 0)
                )

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for k in all_kids:
                _testcapi.watch_type(wid, k)
                _ = k.x
            for k in mid_kids:
                _ = k.y
            _testcapi.set_nomemory(0, 2)
            try:
                Root2.x = 1
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(after_inner_zero, [])
        for k in outer_kids:
            self.assertEqual(counts[k.__name__], 1)
        # Upstream-exact single-phase post-order: Root2 visits Mid -> M0 first,
        # whose watcher triggers Mid.y = 1 (notifying M0 a second time and
        # M1..M19 once, clearing Mid and M0..M19 tags to 0 so outer Mid skips
        # M1..M19).
        self.assertEqual(counts[mid_kids[0].__name__], 2)
        for k in mid_kids[1:]:
            self.assertEqual(counts[k.__name__], 1)

    def test_nested_oom_multi_depth_no_lost_notifications(self):
        # R52-N02: nested OOM notifications at depth 3 and depth 6 must deliver
        # every Root notification synchronously without 1-bit collapse.
        for max_depth in (3, 6):
            with self.subTest(max_depth=max_depth):
                class Root:
                    x = 0

                subs = [type(f"D{i}", (Root,), {}) for i in range(20)]
                depth = [0]
                root_seen = [0]
                sync_violations = []

                def hook(u):
                    _testcapi.remove_mem_hooks()
                    msg = u.err_msg or ""
                    if ".Root'>" in msg:
                        root_seen[0] += 1
                    if depth[0] < max_depth:
                        depth[0] += 1
                        before = root_seen[0]
                        for s in subs:
                            _ = s.x
                        _ = Root.x
                        _testcapi.set_nomemory(0, 1)
                        try:
                            Root.x = depth[0] + 10
                        except MemoryError:
                            pass
                        finally:
                            _testcapi.remove_mem_hooks()
                        if root_seen[0] <= before:
                            sync_violations.append((depth[0], before, root_seen[0]))

                wid = _testcapi.add_type_watcher(1)
                old, sys.unraisablehook = sys.unraisablehook, hook
                try:
                    for ty in subs + [Root]:
                        _testcapi.watch_type(wid, ty)
                        _ = ty.x
                    _testcapi.set_nomemory(0, 1)
                    try:
                        Root.x = 1
                    except MemoryError:
                        pass
                    finally:
                        _testcapi.remove_mem_hooks()
                finally:
                    sys.unraisablehook = old
                    _testcapi.clear_type_watcher(wid)

                self.assertEqual(depth[0], max_depth)
                self.assertEqual(root_seen[0], max_depth + 1)
                self.assertEqual(sync_violations, [])

    def test_nested_oom_disjoint_inner_does_not_steal_outer_shared_bit(self):
        # Frame 0 queues both A_kids and B_kids onto Frame 0's overflow list.
        # Frame 1 (nested in Frame 0) modifies A (overlapping A_kids).
        # Frame 2 (nested in Frame 1) modifies B (overlapping ONLY B_kids).
        # Frame 2 must NOT steal Frame 1's notifications on A_kids!
        class Root:
            x = 0

        class BranchA(Root):
            a = 0

        class BranchB(Root):
            b = 0

        pad_kids = [type(f"P{i}", (Root,), {}) for i in range(18)]
        a_kids = [type(f"AK{i}", (BranchA,), {}) for i in range(20)]
        b_kids = [type(f"BK{i}", (BranchB,), {}) for i in range(20)]
        all_kids = pad_kids + a_kids + b_kids
        names = {k: k.__name__ for k in all_kids}

        counts = {names[k]: 0 for k in all_kids}
        stage = [0]
        a_seen_during_f2 = []
        a_zero_after_f1 = []
        b_zero_after_f2 = []

        def hook(u):
            _testcapi.remove_mem_hooks()
            msg = u.err_msg or ""
            for k in all_kids:
                nm = names[k]
                if f".{nm}'" in msg or f"'{nm}'" in msg:
                    counts[nm] += 1
                    break
            if stage[0] == 0:
                stage[0] = 1
                for k in a_kids:
                    _ = k.a
                _testcapi.set_nomemory(0, 1)
                try:
                    BranchA.a = 1
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                a_zero_after_f1.extend(
                    names[k] for k in a_kids if counts[names[k]] == 0
                )
            elif stage[0] == 1:
                stage[0] = 2
                a_before = {names[k]: counts[names[k]] for k in a_kids}
                for k in b_kids:
                    _ = k.b
                _testcapi.set_nomemory(0, 1)
                try:
                    BranchB.b = 1
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                for k in a_kids:
                    nm = names[k]
                    if counts[nm] != a_before[nm]:
                        a_seen_during_f2.append(nm)
                b_zero_after_f2.extend(
                    names[k] for k in b_kids if counts[names[k]] == 0
                )

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for k in all_kids:
                _testcapi.watch_type(wid, k)
                _ = k.x
            _testcapi.set_nomemory(0, 1)
            try:
                Root.x = 1
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(a_seen_during_f2, [])
        self.assertEqual(b_zero_after_f2, [])
        self.assertEqual(a_zero_after_f1, [])
        for k in pad_kids:
            self.assertEqual(counts[k.__name__], 1)
        # Upstream-exact single-phase post-order: Root visits BranchA -> AK0
        # first, whose watcher runs BranchA.a = 1 (re-notifying AK0 and
        # triggering BranchB.b = 1); inner mutations clear BranchA/BranchB tags
        # so AK1..AK19 and BK0..BK19 are notified once synchronously.
        self.assertEqual(counts[a_kids[0].__name__], 2)
        for k in a_kids[1:]:
            self.assertEqual(counts[k.__name__], 1)
        for k in b_kids:
            self.assertEqual(counts[k.__name__], 1)


class TestDictPopitemIteratorSafety(unittest.TestCase):
    def test_popitem_does_not_trim_past_deleted_holes_unicode_dict(self):
        # R52-O08 exact repro on unicode-keyed dict + keys/values/items views.
        for view_fn in (iter, lambda d: iter(d.keys()), lambda d: iter(d.values()),
                        lambda d: iter(d.items())):
            with self.subTest(view=view_fn):
                d = {"a": 1, "b": 2, "c": 3}
                it = view_fn(d)
                first = next(it)
                second = next(it)
                self.assertIsNotNone(first)
                self.assertIsNotNone(second)
                del d["b"]
                self.assertEqual(d.popitem(), ("c", 3))
                d["d"] = 4
                d["e"] = 5
                with self.assertRaisesRegex(
                    RuntimeError, "dictionary keys changed during iteration"
                ):
                    list(it)

    def test_popitem_does_not_trim_past_deleted_holes_general_dict(self):
        # Same for DICT_KEYS_GENERAL (non-unicode keys).
        d = {1: "a", 2: "b", 3: "c"}
        it = iter(d)
        self.assertEqual([next(it), next(it)], [1, 2])
        del d[2]
        self.assertEqual(d.popitem(), (3, "c"))
        d[4] = "d"
        d[5] = "e"
        with self.assertRaisesRegex(
            RuntimeError, "dictionary keys changed during iteration"
        ):
            list(it)

    def test_popitem_lifo_order_with_multiple_holes(self):
        d = {"a": 1, "b": 2, "c": 3, "d": 4, "e": 5}
        del d["b"]
        del d["d"]
        self.assertEqual(d.popitem(), ("e", 5))
        self.assertEqual(d.popitem(), ("c", 3))
        self.assertEqual(d.popitem(), ("a", 1))
        with self.assertRaises(KeyError):
            d.popitem()


if __name__ == "__main__":
    unittest.main()
