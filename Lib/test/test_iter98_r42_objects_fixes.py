"""Regression tests for Round-42 Objects/ runtime fixes (Iter 98)."""

import functools
import gc
import inspect
import pickle
import subprocess
import sys
import types
import unittest
import weakref


class TestIter98R42ObjectsFixes(unittest.TestCase):
    def test_generic_getattr_del_descr_get_no_crash(self):
        class D:
            def __get__(self, obj, typ):
                return "got"

        class C:
            attr = D()

        class K:
            armed = False

            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                if K.armed:
                    K.armed = False
                    del D.__get__
                return False

        c = C()
        c.__dict__[K()] = 1
        K.armed = True
        r = getattr(c, "attr")
        self.assertIs(type(r), D)

    def test_get_method_del_descr_get_no_crash(self):
        class D:
            def __get__(self, obj, typ):
                return lambda: "got"

            def __call__(self):
                return "called_descr"

        class C:
            attr = D()

        class K:
            armed = False

            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                if K.armed:
                    K.armed = False
                    del D.__get__
                return False

        c = C()
        c.__dict__[K()] = 1
        K.armed = True
        # Exercises LOAD_METHOD / _PyValue_GetMethod path.
        self.assertEqual(c.attr(), "called_descr")

    def test_generic_getattr_mutate_descr_class_no_crash(self):
        class Plain:
            pass

        class D:
            def __get__(self, obj, typ):
                return "got"

        d_inst = D()

        class C:
            attr = d_inst

        class K:
            armed = False

            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                if K.armed:
                    K.armed = False
                    d_inst.__class__ = Plain
                return False

        c = C()
        c.__dict__[K()] = 1
        K.armed = True
        r = getattr(c, "attr")
        self.assertIs(r, d_inst)
        self.assertIs(type(r), Plain)

    def test_dict_tuple_fast_honors_cached_hash(self):
        class A:
            def __hash__(self):
                return 42

            def __eq__(self, other):
                return self is other

        class B:
            pass

        for extra in ((), (1,), (1, "x"), (1, "x", None)):
            o = A()
            t = (o,) + extra
            h = hash(t)
            o.__class__ = B
            u = (o,) + extra
            d_other = {u: "hit"}
            d_same = {t: "self_hit"}
            self.assertEqual(hash(t), h)
            self.assertNotEqual(hash(u), h)

            def look(d, k):
                try:
                    return d[k]
                except KeyError:
                    return "MISS"

            for _ in range(100):
                self.assertEqual(look(d_other, t), "MISS")
                self.assertEqual(look(d_same, t), "self_hit")

    def test_dict_watcher_no_spurious_modified_and_single_eq(self):
        try:
            import _testcapi
        except ImportError:
            self.skipTest("requires _testcapi")

        # Part A: Storing identical value in a combined dict emits no MODIFIED.
        wid = _testcapi.add_dict_watcher(0)
        try:
            v = "same_value"
            v2 = "other_value"
            d = {"a": v}
            _testcapi.watch_dict(wid, d)
            d["a"] = v
            events_same = list(_testcapi.get_dict_watcher_events())
            d["a"] = v2
            events_diff = list(_testcapi.get_dict_watcher_events())
        finally:
            _testcapi.clear_dict_watcher(wid)
        self.assertEqual(events_same, [])
        self.assertEqual(events_diff, ["mod:a:other_value"])

        # Part B: Watched general dict does not call __eq__ twice.
        class K:
            calls = 0

            def __hash__(self):
                return 1

            def __eq__(self, other):
                K.calls += 1
                if K.calls == 2:
                    raise RuntimeError("second comparison")
                return False

        wid = _testcapi.add_dict_watcher(0)
        try:
            a, b = K(), K()
            d2 = {a: 1}
            _testcapi.watch_dict(wid, d2)
            K.calls = 0
            d2[b] = 2
            self.assertEqual(K.calls, 1)
            self.assertEqual(len(d2), 2)
        finally:
            _testcapi.clear_dict_watcher(wid)

        # Lookup error must not notify watcher.
        class BadKey:
            def __hash__(self):
                return 1

            def __eq__(self, other):
                raise RuntimeError("boom")

        wid = _testcapi.add_dict_watcher(0)
        try:
            d3 = {BadKey(): 1}
            _testcapi.watch_dict(wid, d3)
            with self.assertRaisesRegex(RuntimeError, "boom"):
                d3[BadKey()] = 2
            events_err = list(_testcapi.get_dict_watcher_events())
        finally:
            _testcapi.clear_dict_watcher(wid)
        self.assertEqual(events_err, [])

    def test_bytearray_subclass_gc_referents_no_leaked_bytes(self):
        class B(bytearray):
            pass

        b = B(b"hello world, this is a buffer")
        leaked = [x for x in gc.get_referents(b) if type(x) is bytes]
        self.assertEqual(leaked, [])
        self.assertEqual(gc.get_referents(bytearray(b"hello world")), [])

    def test_bytearray_gc_verify_clean(self):
        try:
            import _testinternalcapi
        except ImportError:
            self.skipTest("requires _testinternalcapi")
        if not hasattr(_testinternalcapi, "gc_verify"):
            self.skipTest("requires _testinternalcapi.gc_verify")

        class B(bytearray):
            pass

        b = bytearray(b"hello")
        sub = B(b"hello subclass")
        holes = _testinternalcapi.gc_verify()
        if holes is not None:
            self.assertEqual(holes, [])
        self.assertEqual(b, b"hello")
        self.assertEqual(sub, b"hello subclass")

    def test_bases_rollback_restores_subclass_primary_depth(self):
        fail = False

        class Meta(type):
            def mro(cls):
                if fail:
                    raise RuntimeError("boom")
                return super().mro()

        class A:
            pass

        class B(A):
            pass

        class D(B):
            pass

        class E(D):
            pass

        class G(E):
            pass

        class F(D, metaclass=Meta):
            pass

        fail = True
        with self.assertRaises(RuntimeError):
            D.__bases__ = (A,)
        fail = False

        self.assertEqual(D.__bases__, (B,))

        class X(E):
            pass

        self.assertIn(E, X.__mro__)
        self.assertTrue(issubclass(X, E))
        self.assertTrue(isinstance(X(), E))
        self.assertIsNotNone(super(E, X()))
        self.assertTrue(issubclass(G, B))
        self.assertTrue(issubclass(G, D))
        self.assertTrue(isinstance(G(), D))
        self.assertIsNotNone(super(D, G()))

    def test_slots_and_type_new_non_ascii_type_name_raises_typeerror(self):
        Bad = type("a" + "\u00e9" * 150, (), {})
        with self.assertRaises(TypeError):
            type("C", (), {"__slots__": (Bad(),)})
        with self.assertRaises(TypeError):
            type(Bad(), (), {})

    def test_method_wrapper_non_str_kwargs(self):
        class Sub:
            def __new__(cls, *args, **kwargs):
                return super().__new__(cls)

        s = Sub()
        self.assertIsNone(object.__init__(s, **{1: 2}))
        self.assertIsNone(s.__init__(**{1: 2}))
        self.assertIsNone(super(Sub, s).__init__(**{1: 2}))
        self.assertIsNone(object.__init__.__get__(s)(**{1: 2}))
        self.assertIsNone(functools.partial(s.__init__)(**{1: 2}))

        with self.assertRaisesRegex(
            TypeError, r"wrapper __add__\(\) takes no keyword arguments"
        ):
            (1).__add__(2, **{1: 2})

    def test_module_cleardict_finalizes_before_next_binding(self):
        code = (
            "import sys\n"
            "class D:\n"
            "    def __init__(self, name, getter):\n"
            "        self.name = name\n"
            "        self.getter = getter\n"
            "    def __del__(self):\n"
            "        print(self.name, self.getter())\n"
            "_d = D('_d', lambda: _marker)\n"
            "_marker = 'under_alive'\n"
            "d = D('d', lambda: marker)\n"
            "marker = 'alive'\n"
            "sys.keep = sys.modules['__main__']\n"
        )
        proc = subprocess.run(
            [sys.executable, "-c", code],
            capture_output=True,
            text=True,
            timeout=30,
            check=True,
        )
        lines = proc.stdout.strip().splitlines()
        self.assertEqual(lines, ["_d under_alive", "d alive"])

    def test_remaining_member_descriptors(self):
        for tp, attr in (
            (AttributeError, "name"),
            (AttributeError, "obj"),
            (property, "__doc__"),
            (types.BuiltinFunctionType, "__module__"),
        ):
            desc = tp.__dict__[attr]
            self.assertIs(type(desc), types.MemberDescriptorType)
            self.assertTrue(inspect.ismemberdescriptor(desc))
            self.assertFalse(inspect.isgetsetdescriptor(desc))

        # Lazy AttributeError must keep its original message even if .name/.obj
        # are mutated via member_descriptor before .args is materialized.
        class Sample:
            pass

        inst = Sample()
        try:
            _ = inst.missing_attr
        except AttributeError as exc:
            exc.name = "mutated"
            exc.obj = None
            self.assertEqual(exc.name, "mutated")
            self.assertIsNone(exc.obj)
            self.assertEqual(
                exc.args,
                ("'Sample' object has no attribute 'missing_attr'",),
            )
            self.assertEqual(
                str(exc),
                "'Sample' object has no attribute 'missing_attr'",
            )

        # property.__doc__ get/set/del
        p = property(lambda self: 1, doc="initial")
        self.assertEqual(p.__doc__, "initial")
        p.__doc__ = "updated"
        self.assertEqual(p.__doc__, "updated")
        del p.__doc__
        self.assertIsNone(p.__doc__)

        # builtin_function_or_method.__module__ preserves cycle collection
        m = "abc".upper
        holder = [m]
        m.__module__ = holder
        self.assertTrue(gc.is_tracked(m))
        self.assertIs(m.__module__, holder)
        wr = weakref.ref(m)
        del holder, m
        gc.collect()
        self.assertIsNone(wr())

    def test_buffer_release_in_dealloc_oom_fifo_order(self):
        try:
            import _testcapi
        except ImportError:
            self.skipTest("requires _testcapi")

        def run_release(oom):
            order = []

            class TrackedByteArray(bytearray):
                def __init__(self, data, tag):
                    super().__init__(data)
                    self._tag = tag

                def __release_buffer__(self, view):
                    order.append(self._tag)

            exporters = [TrackedByteArray(b"x" * 32, i) for i in (1, 2, 3)]
            pbs = tuple(pickle.PickleBuffer(e) for e in exporters)
            if oom:
                # Fail exactly the 3 mbuf_alloc() calls during tuple_dealloc so
                # all 3 releases enter the per-interpreter OOM FIFO, then let
                # the deferred __release_buffer__ callbacks run once hooks clear.
                _testcapi.set_nomemory(0, 3)
            try:
                del pbs
            finally:
                if oom:
                    _testcapi.remove_mem_hooks()
            gc.collect()
            for e in exporters:
                e.append(1)
            return order

        normal_order = run_release(oom=False)
        oom_order = run_release(oom=True)
        self.assertEqual(len(normal_order), 3)
        self.assertEqual(oom_order, normal_order)


if __name__ == "__main__":
    unittest.main()
