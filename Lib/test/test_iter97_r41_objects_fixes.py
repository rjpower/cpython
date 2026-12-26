"""Regression tests for Round-41 Objects/ runtime fixes (Iter 97)."""

import gc
import inspect
import pickle
import types
import unittest
import weakref


class TestIter97R41ObjectsFixes(unittest.TestCase):
    def test_buffer_release_in_dealloc_shape_strides_no_uaf(self):
        seen = []

        class Exporter:
            def __init__(self, data):
                self._data = data

            def __buffer__(self, flags):
                return memoryview(self._data)

            def __release_buffer__(self, view):
                seen.append((view.shape, view.strides, view.ndim, view.nbytes))

        data = bytearray(b"abcdefgh")
        for _ in range(20):
            pb = pickle.PickleBuffer(Exporter(data))
            del pb
            gc.collect()
        self.assertEqual(len(seen), 20)
        for item in seen:
            self.assertEqual(item, ((8,), (1,), 1, 8))

    def test_buffer_release_in_dealloc_oom_releases_exports(self):
        try:
            import _testcapi
        except ImportError:
            self.skipTest("requires _testcapi")

        class Exporter:
            def __init__(self, buf):
                self._buf = buf

            def __buffer__(self, flags):
                return memoryview(self._buf)

            def __release_buffer__(self, view):
                pass

        stuck = []
        for delay in range(1, 20):
            b = bytearray(b"hello")
            pb = pickle.PickleBuffer(Exporter(b))
            _testcapi.set_nomemory(delay, 1)
            try:
                del pb
                gc.collect()
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            gc.collect()
            try:
                b.append(1)
            except BufferError:
                stuck.append(delay)
        self.assertEqual(stuck, [])

    def test_value_write_repr_does_not_call_str_on_str_subclass(self):
        str_calls = []

        class SubStr(str):
            def __str__(self):
                str_calls.append(self)
                raise RuntimeError("must not call __str__")

        class Obj:
            def __repr__(self):
                return SubStr("ok")

        x = Obj()
        self.assertEqual(repr((x,)), "(ok,)")
        self.assertEqual(repr([x]), "[ok]")
        self.assertEqual(repr({x}), "{ok}")
        self.assertEqual(repr(frozenset([x])), "frozenset({ok})")
        self.assertEqual(str_calls, [])

    def test_gen_dealloc_clears_weakref_before_finally(self):
        log = []
        wr_holder = []

        def gen_fn():
            try:
                yield 1
            finally:
                log.append(("finally", wr_holder[0]()))

        g = gen_fn()
        next(g)
        wr = weakref.ref(g, lambda r: log.append(("wr_cb", r())))
        wr_holder.append(wr)
        del g
        gc.collect()
        self.assertEqual(log, [("wr_cb", None), ("finally", None)])

    def test_call_prepend_non_str_kwargs_for_tp_call(self):
        class D:
            def __new__(cls, *args, **kwargs):
                return object.__new__(cls)
            __call__ = object.__init__

        self.assertIsNone(D()(**{"a": 1}))
        self.assertIsNone(D()(**{1: 2}))

    def test_property_fget_fset_fdel_are_member_descriptors(self):
        for name in ("fget", "fset", "fdel"):
            desc = property.__dict__[name]
            self.assertIs(type(desc), types.MemberDescriptorType)
            self.assertTrue(inspect.ismemberdescriptor(desc))
            self.assertFalse(inspect.isgetsetdescriptor(desc))
        p = property(lambda self: 1)
        self.assertIsNotNone(p.fget)
        self.assertIsNone(p.fset)
        self.assertIsNone(p.fdel)
        with self.assertRaises(AttributeError):
            p.fget = None


if __name__ == "__main__":
    unittest.main()
