"""Regression tests for Iter 107 Track 107B (Round 51 Objects/** fixes).

Covers:
- R51-O01: Objects/typeobject.c (watched_type_list OOM overflow) — drain
  overflowed watched types via an O(N), allocation-free intrusive linked list
  on the unused internal tp_cache slot instead of re-walking tp_subclasses,
  preventing O(2^k) hangs on stacked diamond hierarchies.
- R51-O02 & R51-N01: Objects/typeobject.c — reparenting an intermediate base
  or an individual overflowed subclass inside a watcher callback during OOM
  drain must not drop pending notifications or leak TYPE_WATCH_PENDING_BIT.
- R51-O03 & R51-O05: Objects/typeobject.c (type_setattro_value,
  notify_type_modified_watchers, and all 8 sibling type setters) — never fire
  watchers a second time when a pre-write watcher or str-subclass __eq__
  re-tags the type, invalidate stale caches without running watchers, align
  all type setters with upstream watcher semantics, and preserve any pending
  exception across watcher callbacks.
- R51-N02: Objects/methodobject.c (cfunction_value_vectorcall_checked) &
  Objects/descrobject.c (method_value_vectorcall_descr_checked) — pass NULL
  instead of an empty kwnames tuple () to METH_VALUE | METH_O / METH_NOARGS
  implementations after verifying zero keywords.
"""

import gc
import sys
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestWatchedTypeListOOMDrain(unittest.TestCase):
    def test_oom_overflow_stacked_diamond_is_linear(self):
        # R51-O01: 30 stacked diamonds = 2^30 paths without deduplication.
        class Root:
            x = 0

        types = [Root]
        top = Root
        for i in range(30):
            b = type(f"B{i}", (top,), {})
            c = type(f"C{i}", (top,), {})
            top = type(f"A{i}", (b, c), {})
            types += [b, c, top]

        wid = _testcapi.add_type_watcher(0)
        for ty in types:
            _testcapi.watch_type(wid, ty)
        old_hook = sys.unraisablehook
        sys.unraisablehook = lambda u: None
        try:
            for n in range(4):
                self.assertEqual(top.x, n)
                _testcapi.set_nomemory(n, 2)
                try:
                    Root.x = n + 1
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
                # Clear accumulated events and verify caches see the new value.
                _testcapi.get_type_modified_events()
                self.assertEqual(top.x, n + 1)
                self.assertEqual(top().x, n + 1)
        finally:
            sys.unraisablehook = old_hook
            _testcapi.clear_type_watcher(wid)

    def test_oom_overflow_reparent_intermediate_base_notifies_all(self):
        # R51-O02: reparenting Mid out of Root's subclass tree inside a
        # watcher callback during OOM drain must still notify every subclass
        # under Mid.
        class Root:
            x = 0

        class Other:
            x = 99

        kids_direct = [type(f"D{i}", (Root,), {}) for i in range(18)]

        class Mid(Root):
            pass

        kids_under_mid = [type(f"M{i}", (Mid,), {}) for i in range(10)]
        all_kids = kids_direct + kids_under_mid

        seen = []
        moved = [False]

        def hook(u):
            _testcapi.remove_mem_hooks()
            seen.append(u.err_msg or "")
            if not moved[0]:
                moved[0] = True
                Mid.__bases__ = (Other,)

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for k in all_kids:
                _testcapi.watch_type(wid, k)
                self.assertEqual(k.x, 0)
            _testcapi.set_nomemory(0, 2)
            try:
                Root.x = 1
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        missing = [
            k.__name__ for k in all_kids
            if not any(f"{k.__name__}'" in m for m in seen)
        ]
        self.assertEqual(missing, [])
        for k in kids_direct:
            self.assertEqual(k.x, 1)
        for k in kids_under_mid:
            self.assertEqual(k.x, 99)

    def test_oom_overflow_reparent_single_overflowed_subclass_notifies_all(self):
        # R51-N01: reparenting subs[30] out of Base during OOM drain must still
        # notify subs[30] and clear its pending bit cleanly.
        class Base:
            v = 1

        class OtherBase:
            w = 1

        subs = []
        for i in range(40):
            c = type(f"Sub{i}", (Base,), {})
            self.assertEqual(c.v, 1)
            subs.append(c)
        self.assertEqual(Base.v, 1)
        self.assertEqual(OtherBase.w, 1)

        reparented = [False]
        prev_hook = sys.unraisablehook
        wid1 = _testcapi.add_type_watcher(1)
        wid0 = _testcapi.add_type_watcher(0)

        def hook(u):
            _testcapi.set_nomemory(10**9)
            if not reparented[0]:
                reparented[0] = True
                subs[30].__bases__ = (OtherBase,)

        try:
            for c in subs:
                _testcapi.watch_type(wid1, c)
                _testcapi.watch_type(wid0, c)
            _testcapi.watch_type(wid1, Base)
            _testcapi.watch_type(wid0, Base)
            sys.unraisablehook = hook
            _testcapi.set_nomemory(0, 1)
            Base.v = 2
            ev1 = list(_testcapi.get_type_modified_events())
            # Subsequent mutation on OtherBase must still notify subs[30].
            _ = subs[30].w
            OtherBase.w = 2
            ev2 = list(_testcapi.get_type_modified_events())
        finally:
            _testcapi.set_nomemory(10**9)
            sys.unraisablehook = prev_hook
            _testcapi.clear_type_watcher(wid0)
            _testcapi.clear_type_watcher(wid1)

        self.assertEqual(len(ev1), 41)
        self.assertIn(subs[30], ev1)
        self.assertIn(subs[30], ev2)
        self.assertEqual(subs[30].w, 2)

    def test_nested_oom_overflow_preserves_outer_queue_and_renotifies(self):
        # Nested OOM drain inside a watcher touching both a disjoint >16
        # hierarchy and a still-pending subclass of the outer OOM drain must
        # not corrupt the outer intrusive queue or drop any notification.
        class OuterBase:
            x = 1

        class InnerBase:
            y = 1

        outer_subs = [type(f"OS{i}", (OuterBase,), {}) for i in range(30)]
        inner_subs = [type(f"IS{i}", (InnerBase,), {}) for i in range(24)]
        for c in outer_subs:
            _ = c.x
        for c in inner_subs:
            _ = c.y
        _ = OuterBase.x
        _ = InnerBase.y

        nested_done = [False]
        prev_hook = sys.unraisablehook
        wid1 = _testcapi.add_type_watcher(1)
        wid0 = _testcapi.add_type_watcher(0)

        def hook(u):
            _testcapi.remove_mem_hooks()
            if not nested_done[0]:
                nested_done[0] = True
                # Re-tag an overflowed outer subclass and trigger a nested OOM
                # drain on a disjoint >16 hierarchy + the still-pending outer
                # subclass.
                _ = outer_subs[25].x
                _testcapi.set_nomemory(0, 1)
                try:
                    InnerBase.y = 2
                finally:
                    _testcapi.remove_mem_hooks()
                # Also trigger nested OOM invalidation including outer_subs[25]
                # by giving outer_subs[25] 20 watched children.
                nested_kids = [type(f"NK{j}", (outer_subs[25],), {}) for j in range(20)]
                for nk in nested_kids:
                    _testcapi.watch_type(wid0, nk)
                    _ = nk.x
                _testcapi.set_nomemory(0, 1)
                try:
                    outer_subs[25].x = 99
                finally:
                    _testcapi.remove_mem_hooks()
                # Keep memory available for remaining wid0 event list appends.
                _testcapi.set_nomemory(10**9)

        try:
            for c in outer_subs + [OuterBase] + inner_subs + [InnerBase]:
                _testcapi.watch_type(wid1, c)
                _testcapi.watch_type(wid0, c)
            sys.unraisablehook = hook
            _testcapi.set_nomemory(0, 1)
            OuterBase.x = 2
            events = list(_testcapi.get_type_modified_events())
        finally:
            _testcapi.remove_mem_hooks()
            sys.unraisablehook = prev_hook
            _testcapi.clear_type_watcher(wid0)
            _testcapi.clear_type_watcher(wid1)

        for c in outer_subs + [OuterBase] + inner_subs + [InnerBase]:
            self.assertIn(c, events)
        # Upstream-exact single-phase post-order: outer_subs[25] is notified
        # once by its own nested mutation outer_subs[25].x = 99 (which clears
        # its tp_version_tag to 0), so the outer walk skips it rather than
        # double-notifying (matching upstream CPython).
        self.assertEqual(events.count(outer_subs[25]), 1)
        self.assertEqual(outer_subs[25].x, 99)
        self.assertEqual(outer_subs[0].x, 2)
        self.assertEqual(inner_subs[0].y, 2)
        gc.collect()


class TestTypeSettersWatcherSemantics(unittest.TestCase):
    def test_setattr_watcher_runs_once_and_clears_retagged_cache(self):
        # R51-O03: watcher reading C.x during C.x = 2 must run ONCE (seeing 1,
        # matching upstream) and must not leave a stale cached value on C or
        # its subclasses.
        class C:
            x = 1

        class Sub(C):
            pass

        self.assertEqual(C.x, 1)
        self.assertEqual(Sub.x, 1)
        seen = []

        def hook(u):
            seen.append((C.x, Sub.x))

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, C)
            C.x = 2
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(seen, [(1, 1)])
        for _ in range(50):
            self.assertEqual(C.x, 2)
            self.assertEqual(Sub.x, 2)
            self.assertEqual(C().x, 2)
            self.assertEqual(Sub().x, 2)

    def test_setattr_old_value_del_sees_new_value_after_watcher_retag(self):
        # Even if a pre-write watcher re-caches the old attribute value,
        # displaced old_value.__del__ must observe the newly stored value.
        observed_in_del = []

        class Tracked:
            def __del__(self):
                observed_in_del.append(C.x)

        class C:
            x = Tracked()

        self.assertIsInstance(C.x, Tracked)
        seen = []

        def hook(u):
            seen.append(type(C.x))

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, C)
            C.x = "fresh"
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(seen, [Tracked])
        self.assertEqual(observed_in_del, ["fresh"])
        self.assertEqual(C.x, "fresh")

    def test_del_missing_attr_does_not_clobber_attribute_error(self):
        # R51-O05: failed `del C.missing` with a watcher reading C.x must raise
        # AttributeError cleanly without clobbering the pending exception.
        class C:
            x = 1

        seen = []

        def hook(u):
            seen.append(C.x)

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, C)
            self.assertEqual(C.x, 1)
            with self.assertRaises(AttributeError):
                del C.missing
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(seen, [1])
        self.assertEqual(C.x, 1)

    def test_all_sibling_type_setters_match_upstream_watcher_semantics(self):
        cases = [
            (
                "set __module__",
                lambda: type("C", (), {"__module__": "m1"}),
                lambda C: setattr(C, "__module__", "m2"),
                lambda C: C.__module__,
                ["m1"],
                "m2",
                None,
            ),
            (
                "set __doc__",
                lambda: type("C", (), {"__doc__": "d1"}),
                lambda C: setattr(C, "__doc__", "d2"),
                lambda C: C.__doc__,
                ["d1"],
                "d2",
                None,
            ),
            (
                "set __abstractmethods__",
                lambda: type("C", (), {"__abstractmethods__": frozenset()}),
                lambda C: setattr(C, "__abstractmethods__", frozenset({"a"})),
                lambda C: C.__abstractmethods__,
                [frozenset({"a"})],
                frozenset({"a"}),
                None,
            ),
            (
                "del __abstractmethods__ missing",
                lambda: type("C", (), {"x": 1}),
                lambda C: delattr(C, "__abstractmethods__"),
                lambda C: C.x,
                [],
                1,
                AttributeError,
            ),
            (
                "get __annotate__ lazy",
                lambda: type("C", (), {"x": 1}),
                lambda C: C.__annotate__,
                lambda C: C.x,
                [],
                1,
                None,
            ),
            (
                "set __annotate__",
                lambda: type("C", (), {"x": 1}),
                lambda C: setattr(C, "__annotate__", None),
                lambda C: C.x,
                [1],
                1,
                None,
            ),
            (
                "get __annotations__ lazy",
                lambda: type("C", (), {"x": 1}),
                lambda C: C.__annotations__,
                lambda C: C.x,
                [1],
                1,
                None,
            ),
            (
                "set __annotations__",
                lambda: type("C", (), {"__annotations__": {"a": 1}}),
                lambda C: setattr(C, "__annotations__", {"b": 2}),
                lambda C: C.__annotations__,
                [{"b": 2}],
                {"b": 2},
                None,
            ),
            (
                "del __annotations__ missing",
                lambda: type("C", (), {"x": 1}),
                lambda C: delattr(C, "__annotations__"),
                lambda C: C.x,
                [],
                1,
                AttributeError,
            ),
            (
                "set __type_params__",
                lambda: type("C", (), {"__type_params__": ()}),
                lambda C: setattr(C, "__type_params__", (1,)),
                lambda C: C.__type_params__,
                [(1,)],
                (1,),
                None,
            ),
        ]

        for label, setup, op, reader, expected_seen, expected_final, expected_err in cases:
            with self.subTest(case=label):
                C = setup()
                reader(C)  # prime version tag
                seen = []

                def hook(u):
                    seen.append(reader(C))

                wid = _testcapi.add_type_watcher(1)
                old, sys.unraisablehook = sys.unraisablehook, hook
                try:
                    _testcapi.watch_type(wid, C)
                    if expected_err is not None:
                        with self.assertRaises(expected_err):
                            op(C)
                    else:
                        op(C)
                finally:
                    sys.unraisablehook = old
                    _testcapi.clear_type_watcher(wid)

                self.assertEqual(seen, expected_seen)
                for _ in range(20):
                    self.assertEqual(reader(C), expected_final)

    def test_get_annotate_preserves_version_for_get_annotations_watcher(self):
        class C:
            x = 1

        _ = C.x
        wid = _testcapi.add_type_watcher(0)
        try:
            _testcapi.watch_type(wid, C)
            self.assertIsNone(C.__annotate__)
            self.assertEqual(_testcapi.get_type_modified_events(), [])
            self.assertEqual(C.__annotations__, {})
            self.assertEqual(_testcapi.get_type_modified_events(), [C])
        finally:
            _testcapi.clear_type_watcher(wid)


class TestEmptyKwnamesVectorcall(unittest.TestCase):
    def test_property_bound_and_unbound_meth_value_o_empty_kwnames(self):
        # R51-N02 exact repro: bound and unbound METH_VALUE | METH_O methods
        # called via PyObject_Vectorcall with empty kwnames=().
        p = property(lambda self: 1)
        f = lambda self: None

        g = _testcapi.pyobject_vectorcall(p.getter, (f,), ())
        s = _testcapi.pyobject_vectorcall(p.setter, (f,), ())
        d = _testcapi.pyobject_vectorcall(p.deleter, (f,), ())
        ug = _testcapi.pyobject_vectorcall(property.getter, (p, f), ())
        us = _testcapi.pyobject_vectorcall(property.setter, (p, f), ())
        ud = _testcapi.pyobject_vectorcall(property.deleter, (p, f), ())

        for obj in (g, s, d, ug, us, ud):
            self.assertIsInstance(obj, property)
        self.assertIs(g.fget, f)
        self.assertIs(s.fset, f)
        self.assertIs(d.fdel, f)
        self.assertIs(ug.fget, f)
        self.assertIs(us.fset, f)
        self.assertIs(ud.fdel, f)

    def test_other_meth_value_and_builtin_vectorcalls_empty_kwnames(self):
        # Bound and unbound METH_VALUE | METH_O, METH_NOARGS, METH_VALUE, and
        # METH_VALUE | METH_KEYWORDS methods with empty kwnames=().
        lst = [3, 1, 2]
        _testcapi.pyobject_vectorcall(lst.append, (4,), ())
        _testcapi.pyobject_vectorcall(list.append, (lst, 5), ())
        self.assertEqual(lst, [3, 1, 2, 4, 5])
        self.assertEqual(_testcapi.pyobject_vectorcall(lst.count, (4,), ()), 1)
        self.assertEqual(_testcapi.pyobject_vectorcall(list.count, (lst, 4), ()), 1)

        cp1 = _testcapi.pyobject_vectorcall(lst.copy, (), ())
        cp2 = _testcapi.pyobject_vectorcall(list.copy, (lst,), ())
        self.assertEqual(cp1, lst)
        self.assertEqual(cp2, lst)
        _testcapi.pyobject_vectorcall(cp1.reverse, (), ())
        _testcapi.pyobject_vectorcall(list.reverse, (cp2,), ())
        self.assertEqual(cp1, list(reversed(lst)))
        self.assertEqual(cp2, list(reversed(lst)))
        _testcapi.pyobject_vectorcall(cp1.sort, (), ())
        _testcapi.pyobject_vectorcall(list.sort, (cp2,), ())
        self.assertEqual(cp1, [1, 2, 3, 4, 5])
        self.assertEqual(cp2, [1, 2, 3, 4, 5])
        self.assertEqual(_testcapi.pyobject_vectorcall(cp1.pop, (), ()), 5)
        self.assertEqual(_testcapi.pyobject_vectorcall(list.pop, (cp2,), ()), 5)

        dct = {"a": 10}
        self.assertEqual(_testcapi.pyobject_vectorcall(dct.__getitem__, ("a",), ()), 10)
        self.assertEqual(_testcapi.pyobject_vectorcall(dict.__getitem__, (dct, "a"), ()), 10)

        # Builtin type vectorcalls with empty kwnames=().
        self.assertEqual(_testcapi.pyobject_vectorcall(dict, ({"a": 1},), ()), {"a": 1})
        fd = frozendict({"a": 1})
        self.assertEqual(_testcapi.pyobject_vectorcall(frozendict, (fd,), ()), fd)
        self.assertEqual(_testcapi.pyobject_vectorcall(str, (123,), ()), "123")
        self.assertEqual(_testcapi.pyobject_vectorcall(int, ("42",), ()), 42)
        self.assertEqual(_testcapi.pyobject_vectorcall(list, ((1, 2),), ()), [1, 2])
        self.assertEqual(_testcapi.pyobject_vectorcall(set, ([1, 2],), ()), {1, 2})
        self.assertEqual(_testcapi.pyobject_vectorcall(frozenset, ([1, 2],), ()), frozenset({1, 2}))
        self.assertIs(_testcapi.pyobject_vectorcall(bool, (1,), ()), True)
        self.assertEqual(list(_testcapi.pyobject_vectorcall(range, (3,), ())), [0, 1, 2])
        self.assertIs(_testcapi.pyobject_vectorcall(type, (1,), ()), int)
        si = _testcapi.pyobject_vectorcall(StopIteration, (99,), ())
        self.assertEqual(si.value, 99)
        ae = _testcapi.pyobject_vectorcall(AttributeError, ("msg",), ())
        self.assertEqual(ae.args, ("msg",))
        class Dummy:
            pass
        d = Dummy()
        wr = weakref.ref(d)
        self.assertIs(_testcapi.pyobject_vectorcall(wr, (), ()), d)
        self.assertIsInstance(_testcapi.pyobject_vectorcall(super, (Dummy, d), ()), super)


if __name__ == "__main__":
    unittest.main()
