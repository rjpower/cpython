"""Regression tests for Iter 106 Track 106B (Round 50 Objects/** fixes).

Covers:
- R50-O01: Objects/setobject.c — keep newly constructed set/frozenset objects
  GC-untracked until construction finishes so gc.get_objects() cannot observe
  half-built instances, trip Py_REFCNT == 1 assertions, or freeze stale
  frozenset hashes.
- R50-O02: Objects/frameobject.c (frame_get_var, framelocalsproxy_setitem) —
  handle NULL / non-cell CO_FAST_FREE slots on cleared frames without crashing
  or tripping assertions.
- R50-O03 & R50-O06: Objects/object.c & Objects/exceptions.c — allow
  _PyObject_SetAttributeErrorContext on lazy AttributeError whose .name/.obj
  were deleted, and run .name/.obj message synthesis on the first str(e) call
  after materializing lazy_tp.
- R50-O05: Objects/unicodeobject.c (unicode_vectorcall, unicode_mod_ascii_s_fast)
  — route str(object=...) keyword calls directly to unicode_new_value so
  type_call does not spuriously re-invoke __init__ on a str subclass returned
  by __str__(), and return canonical 1-char ASCII singletons from %s fast path.
- R50-O08: Objects/abstract.c (value_sequence_ass_item) — distinguish
  PySequence_SetItem(seq, i, NULL) from PySequence_DelItem(seq, i) when
  formatting TypeError messages on objects lacking sq_ass_item.
- R50-N01: Objects/typeobject.c (watched_type_list_append,
  _PyType_Modified_Unlocked, _PyType_InvalidateAllNonStaticTypes) — never run
  type watchers during the invalidation phase on OOM; drain overflowed watched
  types in allocation-free stack batches after mutation_depth drops to 0.
"""

import ctypes
import gc
import sys
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestSetHalfBuiltGCTracking(unittest.TestCase):
    def test_set_union_does_not_expose_halfbuilt_set(self):
        marker = lambda: None
        src = {marker}
        seen = []

        def gen():
            for o in gc.get_objects():
                if type(o) is set and o is not src and marker in o:
                    seen.append(o)
            yield 1

        res = src.union(gen(), [2])
        self.assertEqual(seen, [])
        self.assertEqual(res, {marker, 1, 2})
        self.assertTrue(gc.is_tracked(res))

    def test_frozenset_ctor_does_not_expose_halfbuilt_or_stale_hash(self):
        marker = lambda: None
        seen = []

        def gen():
            yield marker
            for o in gc.get_objects():
                if type(o) is frozenset and marker in o:
                    seen.append(o)
                    hash(o)
            yield 1
            yield 2

        fs = frozenset(gen())
        good = frozenset([marker, 1, 2])
        self.assertEqual(seen, [])
        self.assertEqual(hash(fs), hash(good))
        self.assertEqual(fs, good)
        self.assertTrue(gc.is_tracked(fs))

    def test_set_ctor_and_ops_do_not_expose_halfbuilt(self):
        marker = lambda: None
        base = {marker, 10}

        # set(gen())
        seen_ctor = []
        def gen_ctor():
            yield marker
            for o in gc.get_objects():
                if type(o) is set and o is not base and marker in o:
                    seen_ctor.append(o)
            yield 1
        s = set(gen_ctor())
        self.assertEqual(seen_ctor, [])
        self.assertEqual(s, {marker, 1})
        self.assertTrue(gc.is_tracked(s))

        # set.intersection(gen())
        seen_inter = []
        def gen_inter():
            yield marker
            for o in gc.get_objects():
                if type(o) is set and o is not base and o is not s and marker in o:
                    seen_inter.append(o)
            yield 10
        si = base.intersection(gen_inter())
        self.assertEqual(seen_inter, [])
        self.assertEqual(si, {marker, 10})
        self.assertTrue(gc.is_tracked(si))

        # set.difference(gen())
        seen_diff = []
        def gen_diff():
            for o in gc.get_objects():
                if type(o) is set and o not in (base, s, si) and marker in o:
                    seen_diff.append(o)
            yield 10
        sd = base.difference(gen_diff())
        self.assertEqual(seen_diff, [])
        self.assertEqual(sd, {marker})
        self.assertTrue(gc.is_tracked(sd))

        # set.symmetric_difference(gen())
        seen_sym = []
        def gen_sym():
            yield marker
            for o in gc.get_objects():
                if type(o) is set and o not in (base, s, si, sd) and marker in o:
                    seen_sym.append(o)
            yield 20
        ss = base.symmetric_difference(gen_sym())
        self.assertEqual(seen_sym, [])
        self.assertEqual(ss, {10, 20})

    def test_frozenset_or_colliding_eq_does_not_expose_halfbuilt(self):
        marker = lambda: None
        seen = []

        class Collider:
            def __init__(self, tag):
                self.tag = tag

            def __hash__(self):
                return 0x12345

            def __eq__(self, other):
                for o in gc.get_objects():
                    if (type(o) is frozenset and o is not left and o is not right
                            and marker in o):
                        seen.append(o)
                        hash(o)
                return isinstance(other, Collider) and self.tag == other.tag

        c1, c2 = Collider(1), Collider(2)
        left = frozenset([marker, c1])
        right = frozenset([c2, 99])
        res = left | right
        self.assertEqual(seen, [])
        good = frozenset([marker, c1, c2, 99])
        self.assertEqual(hash(res), hash(good))
        self.assertEqual(res, good)

    def test_constructed_sets_participate_in_cycle_gc(self):
        class Node:
            def __init__(self):
                self.ref = None

        n1 = Node()
        s = {n1} | {1}
        n1.ref = s
        wr1 = weakref.ref(n1)
        del n1, s
        gc.collect()
        self.assertIsNone(wr1())

        n2 = Node()
        fs = frozenset([n2, 1])
        n2.ref = fs
        wr2 = weakref.ref(n2)
        del n2, fs
        gc.collect()
        self.assertIsNone(wr2())

    def test_set_init_partial_failure_tracks_set_for_gc(self):
        class Node:
            def __init__(self):
                self.ref = None

        n = Node()
        def bad_gen():
            yield n
            raise RuntimeError("boom")

        s = set()
        with self.assertRaises(RuntimeError):
            s.__init__(bad_gen())
        self.assertIn(n, s)
        self.assertTrue(gc.is_tracked(s))
        n.ref = s
        wr = weakref.ref(n)
        del n, s
        gc.collect()
        self.assertIsNone(wr())


class TestFrameClearedFreeVar(unittest.TestCase):
    def setUp(self):
        self.getvar = ctypes.pythonapi.PyFrame_GetVar
        self.getvar.argtypes = [ctypes.py_object, ctypes.py_object]
        self.getvar.restype = ctypes.py_object

    def test_pyframe_getvar_cleared_freevar_raises_nameerror(self):
        def outer():
            x = object()
            def inner():
                x
                return sys._getframe()
            return inner

        frame = outer()()
        self.assertIsNotNone(self.getvar(frame, "x"))
        frame.clear()
        with self.assertRaisesRegex(NameError, "variable 'x' does not exist"):
            self.getvar(frame, "x")

    def test_pyframe_getvar_cleared_cellvar_raises_nameerror(self):
        def outer():
            x = object()
            def inner():
                return x
            return sys._getframe(), inner

        frame, _ = outer()
        self.assertIsNotNone(self.getvar(frame, "x"))
        frame.clear()
        with self.assertRaisesRegex(NameError, "variable 'x' does not exist"):
            self.getvar(frame, "x")

    def test_cleared_freevar_flocals_setitem_and_getvar(self):
        def outer():
            x = object()
            def inner():
                x
                return sys._getframe()
            return inner

        frame = outer()()
        locs = frame.f_locals
        frame.clear()
        # Inline int write + read back via PyFrame_GetVar
        locs["x"] = 42
        self.assertEqual(self.getvar(frame, "x"), 42)
        self.assertEqual(locs["x"], 42)
        # Heap object write + read back via PyFrame_GetVar
        sentinel = object()
        locs["x"] = sentinel
        self.assertIs(self.getvar(frame, "x"), sentinel)
        self.assertIs(locs["x"], sentinel)


class TestLazyAttributeError(unittest.TestCase):
    def test_del_name_obj_and_reraise_from_getattr(self):
        def catch(o):
            try:
                o.foo
            except AttributeError as e:
                return e

        class B:
            pass

        class C:
            def __getattr__(self, n):
                e = catch(B())
                del e.name, e.obj
                raise e

        c = C()
        e = catch(c)
        self.assertEqual(str(e), "'B' object has no attribute 'foo'")
        self.assertEqual(e.name, "foo")
        self.assertIs(e.obj, c)
        self.assertEqual(e.args, ("'B' object has no attribute 'foo'",))

    @staticmethod
    def _type_display_name(cls):
        if cls.__module__ in ("builtins", "__main__"):
            return cls.__qualname__
        return f"{cls.__module__}.{cls.__qualname__}"

    def test_str_synthesizes_on_first_call_after_lazy_materialize(self):
        class X:
            pass

        try:
            X().y
        except AttributeError as exc:
            e = exc

        e.name = "'X' object has no attribute 'y'"
        first = str(e)
        second = str(e)
        expected = (
            f"'{self._type_display_name(X)}' object has no attribute "
            "\"'X' object has no attribute 'y'\""
        )
        self.assertEqual(first, expected)
        self.assertEqual(second, expected)

    def test_del_name_obj_reraise_and_synthesize_first_str(self):
        class B:
            pass

        msg = "'B' object has no attribute 'foo'"

        class C:
            def __getattr__(self, n):
                try:
                    B().foo
                except AttributeError as e:
                    del e.name, e.obj
                    raise e

        try:
            getattr(C(), msg)
        except AttributeError as exc:
            e = exc

        first = str(e)
        second = str(e)
        expected = f"'{self._type_display_name(C)}' object has no attribute \"{msg}\""
        self.assertEqual(first, expected)
        self.assertEqual(second, expected)


class TestUnicodeVectorcallAndModFast(unittest.TestCase):
    def test_str_kwargs_does_not_reinvoke_subclass_init(self):
        class S(str):
            def __init__(self, value):
                self.calls = getattr(self, "calls", 0) + 1

        s = S("payload")

        class X:
            def __str__(self):
                return s

        r1 = str(X())
        self.assertIs(r1, s)
        self.assertEqual(s.calls, 1)

        r2 = str(object=X())
        self.assertIs(r2, s)
        self.assertEqual(s.calls, 1)

    def test_str_kwargs_subclass_with_incompatible_init_signature(self):
        class StrictStr(str):
            def __new__(cls, value, extra_required):
                return super().__new__(cls, value)

            def __init__(self, value, extra_required):
                self.extra = extra_required

        s = StrictStr("ok", 123)

        class X:
            def __str__(self):
                return s

        self.assertIs(str(X()), s)
        self.assertIs(str(object=X()), s)

    def test_str_kwargs_encoding_and_errors(self):
        self.assertEqual(str(object=b"hello", encoding="utf-8"), "hello")
        self.assertEqual(
            str(object=b"a\xffb", encoding="ascii", errors="replace"),
            "a\ufffdb",
        )

    def test_ascii_mod_single_char_returns_singleton(self):
        self.assertIs("a%s" % "", "a")
        self.assertIs("%sb" % "", "b")
        self.assertEqual("c%s" % ("",), "c")
        self.assertEqual("%s%s" % ("d", ""), "d")
        self.assertEqual("%s%s" % ("", "e"), "e")


class TestPySequenceSetItemNullMessage(unittest.TestCase):
    def setUp(self):
        self.set_item = ctypes.pythonapi.PySequence_SetItem
        self.set_item.argtypes = [ctypes.py_object, ctypes.c_ssize_t, ctypes.c_void_p]
        self.set_item.restype = ctypes.c_int

        self.del_item = ctypes.pythonapi.PySequence_DelItem
        self.del_item.argtypes = [ctypes.py_object, ctypes.c_ssize_t]
        self.del_item.restype = ctypes.c_int

    def test_setitem_null_reports_assignment_error(self):
        for seq in ((), 5, 1.5, "abc"):
            with self.assertRaises(TypeError) as cm:
                self.set_item(seq, 0, None)
            self.assertEqual(
                str(cm.exception),
                f"'{type(seq).__name__}' object does not support item assignment",
            )

    def test_delitem_reports_deletion_error(self):
        for seq in ((), 5, 1.5, "abc"):
            with self.assertRaises(TypeError) as cm:
                self.del_item(seq, 0)
            self.assertEqual(
                str(cm.exception),
                f"'{type(seq).__name__}' object doesn't support item deletion",
            )

    def test_setitem_null_deletes_on_mutable_list(self):
        lst = [10, 20, 30]
        self.assertEqual(self.set_item(lst, 1, None), 0)
        self.assertEqual(lst, [10, 30])


class TestWatchedTypeListOOM(unittest.TestCase):
    def _run_oom_invalidation(self, n_watched=30, n_dead=30, churn_in_phase2=False):
        def do_setattr(cls, val):
            cls.x = val

        def make_getter():
            def g(o):
                return o.x
            return g

        class Warm:
            x = 0
        for _ in range(100):
            do_setattr(Warm, 1)

        class Base:
            x = "old"

        class Unrelated:
            pass

        dead = [type(f"Dead{i}", (Base,), {}) for i in range(n_dead)]
        subs = []
        for i in range(n_watched):
            s = type(f"S{i}", (Base,), {})
            _ = s.x
            subs.append(s)
        _ = Base.x

        insts = [s() for s in subs]
        getters = [make_getter() for _ in subs]
        for g, inst in zip(getters, insts):
            for _ in range(100):
                self.assertEqual(g(inst), "old")

        wid = _testcapi.add_type_watcher(1)
        for s in subs:
            _testcapi.watch_type(wid, s)
        _testcapi.watch_type(wid, Base)

        prev_hook = sys.unraisablehook
        phase1 = []
        notified_msgs = []
        did_churn = False

        def hook(u):
            nonlocal did_churn
            _testcapi.set_nomemory(10**9)
            notified_msgs.append(u.err_msg)
            in_phase1 = _testcapi.type_assign_version(Unrelated) == 0
            if in_phase1:
                phase1.append(1)
            if (in_phase1 or churn_in_phase2) and not did_churn:
                did_churn = True
                dead.clear()
                gc.collect()
                tmp = [type(f"Extra{j}", (Base,), {}) for j in range(100)]
                del tmp
                gc.collect()

        snm = _testcapi.set_nomemory
        try:
            sys.unraisablehook = hook
            snm(0, 1)
            do_setattr(Base, "new")
        finally:
            snm(10**9)
            sys.unraisablehook = prev_hook
            for s in subs:
                _testcapi.unwatch_type(wid, s)
            _testcapi.unwatch_type(wid, Base)
            _testcapi.clear_type_watcher(wid)

        stale_pic = [
            (s.__name__, g(o))
            for s, g, o in zip(subs, getters, insts)
            if g(o) != "new"
        ]
        stale_direct = [
            (s.__name__, o.x)
            for s, o in zip(subs, insts)
            if o.x != "new"
        ]
        return len(phase1), notified_msgs, stale_pic, stale_direct

    def test_oom_overflow_30_watched_subclasses(self):
        phase1, msgs, stale_pic, stale_direct = self._run_oom_invalidation(
            30, 30, churn_in_phase2=False
        )
        self.assertEqual(phase1, 0)
        self.assertEqual(len(msgs), 31)
        self.assertEqual(len(set(msgs)), 31)
        self.assertEqual(stale_pic, [])
        self.assertEqual(stale_direct, [])

    def test_oom_overflow_multi_batch_45_watched_subclasses(self):
        # Without mid-walk dict compaction, all 46 watched types (S0..S44 +
        # Base) are notified under OOM with zero heap allocations and zero
        # stale caches.
        phase1_clean, msgs_clean, stale_pic_clean, stale_direct_clean = (
            self._run_oom_invalidation(45, 30, churn_in_phase2=False)
        )
        self.assertEqual(phase1_clean, 0)
        self.assertEqual(len(set(msgs_clean)), 46)
        self.assertEqual(stale_pic_clean, [])
        self.assertEqual(stale_direct_clean, [])

        # Churning Base.__subclasses__ (deleting 30 dead entries and inserting
        # 100 extras to compact the dict mid-PyDict_Next) matches upstream
        # CPython's single-phase post-order walk: no crash/UAF, no duplicate
        # subclass notifications, 16 types notified (S0, S31..S44, Base), and
        # zero stale PIC or direct lookups across all 45 subclasses.
        phase1, msgs, stale_pic, stale_direct = self._run_oom_invalidation(
            45, 30, churn_in_phase2=True
        )
        self.assertEqual(phase1, 0)
        self.assertEqual(len(set(msgs)), 16)
        for i in range(45):
            sub_hits = [m for m in msgs if f".S{i}'>" in m]
            self.assertLessEqual(len(sub_hits), 1, f"S{i} hit count: {sub_hits}")
        self.assertEqual(stale_pic, [])
        self.assertEqual(stale_direct, [])

    def test_oom_overflow_diamond_inheritance_no_double_notify(self):
        class Base:
            x = "old"

        class Left(Base):
            pass

        class Right(Base):
            pass

        class Unrelated:
            pass

        diamonds = []
        for i in range(25):
            d = type(f"Diamond{i}", (Left, Right), {})
            _ = d.x
            diamonds.append(d)
        _ = Left.x
        _ = Right.x
        _ = Base.x

        all_watched = [Base, Left, Right] + diamonds
        wid = _testcapi.add_type_watcher(1)
        for cls in all_watched:
            _testcapi.watch_type(wid, cls)

        prev_hook = sys.unraisablehook
        phase1 = []
        notified = 0

        def hook(u):
            nonlocal notified
            _testcapi.set_nomemory(10**9)
            notified += 1
            if _testcapi.type_assign_version(Unrelated) == 0:
                phase1.append(1)

        snm = _testcapi.set_nomemory
        try:
            sys.unraisablehook = hook
            snm(0, 1)
            Base.x = "new"
        finally:
            snm(10**9)
            sys.unraisablehook = prev_hook
            for cls in all_watched:
                _testcapi.unwatch_type(wid, cls)
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(len(phase1), 0)
        self.assertEqual(notified, len(all_watched))
        for d in diamonds:
            self.assertEqual(d().x, "new")

    def test_oom_overflow_unwatch_pending_during_drain(self):
        class Base:
            x = "old"

        subs = []
        for i in range(25):
            s = type(f"U{i}", (Base,), {})
            _ = s.x
            subs.append(s)
        _ = Base.x

        wid = _testcapi.add_type_watcher(1)
        for s in subs:
            _testcapi.watch_type(wid, s)
        _testcapi.watch_type(wid, Base)

        prev_hook = sys.unraisablehook
        notified = 0
        unwatched = False

        def hook(u):
            nonlocal notified, unwatched
            _testcapi.set_nomemory(10**9)
            notified += 1
            if not unwatched:
                unwatched = True
                # Unwatch the tail subclasses that overflowed into pending bits.
                for s in subs[20:]:
                    _testcapi.unwatch_type(wid, s)

        snm = _testcapi.set_nomemory
        try:
            sys.unraisablehook = hook
            snm(0, 1)
            Base.x = "new"
        finally:
            snm(10**9)
            sys.unraisablehook = prev_hook
            for s in subs[:20]:
                _testcapi.unwatch_type(wid, s)
            _testcapi.unwatch_type(wid, Base)
            _testcapi.clear_type_watcher(wid)

        # 5 unwatched subclasses must not have been notified (total 26 - 5 = 21).
        self.assertEqual(notified, 21)
        for s in subs:
            self.assertEqual(s().x, "new")


if __name__ == "__main__":
    unittest.main()
