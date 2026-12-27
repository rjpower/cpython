"""Regression tests for Iter 108 Track 108A (Round-52 Modules + ROP fixes).

Covers:
1. R52-O01: io.StringIO tp_traverse must not expose private mutable
   _PyUnicodeWriter.buffer via gc.get_referents(), while gc_verify() still
   marks it via internal trace-traverse hook (0 holes, including subclasses).
2. R52-O02 & R52-O06: ctypes CData._objects is an exact dict (supporting
   type(objs) is dict, marshal.dumps(), and .fromkeys()), while private
   b_pinned_boxes is never exposed via gc.get_referents(), survives struct
   copy and ctypes.cast(), avoids cycles, and reports 0 holes in gc_verify().
3. R52-O03: _pickle.Pickler tp_traverse must not expose private mutable
   output_buffer bytes via gc.get_referents(), while gc_verify() still marks
   it during dump() (0 holes, including subclasses).
4. R52-O07: Python/register_ops/calls.rop runs EndPoll before publishing dst
   and retiring old dst across Call, CallKw, CallEx, Observed, and weak bound
   method paths, so a post-call poll exception leaves dst untouched and closes
   the call's return value without leaking.
"""

from collections import OrderedDict
import gc
import io
import marshal
import pickle
import sys
import threading
import unittest
import weakref

try:
    import ctypes
except ImportError:
    ctypes = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


HAS_GC_VERIFY = (
    _testinternalcapi is not None
    and hasattr(_testinternalcapi, "gc_verify")
    and _testinternalcapi.gc_verify() is not None
)


class StringIOTraverseTests(unittest.TestCase):
    def test_no_writer_buffer_leak_in_get_referents(self):
        class SubStringIO(io.StringIO):
            pass

        for cls in (io.StringIO, SubStringIO):
            with self.subTest(cls=cls.__name__):
                s = cls()
                s.write("a" * 10)
                s.write("b" * 10)
                s.write("c" * 10)
                leaked = [
                    r for r in gc.get_referents(s)
                    if type(r) is str and len(r) > 5
                ]
                self.assertEqual(leaked, [])
                s.write("ZZZZZ")
                self.assertEqual(s.getvalue(), "a" * 10 + "b" * 10 + "c" * 10 + "ZZZZZ")

    @unittest.skipUnless(HAS_GC_VERIFY, "requires _testinternalcapi.gc_verify")
    def test_gc_verify_no_holes_with_live_stringio(self):
        class SubStringIO(io.StringIO):
            pass

        s1 = io.StringIO()
        s1.write("alpha" * 20)
        s1.write("beta" * 20)
        s2 = SubStringIO()
        s2.write("gamma" * 20)
        s2.write("delta" * 20)

        holes = _testinternalcapi.gc_verify()
        self.assertEqual(holes, [])
        self.assertEqual(len(s1.getvalue()), 180)
        self.assertEqual(len(s2.getvalue()), 200)


class PicklerTraverseTests(unittest.TestCase):
    def test_no_output_buffer_leak_in_get_referents(self):
        class SubPickler(pickle.Pickler):
            pass

        for cls in (pickle.Pickler, SubPickler):
            with self.subTest(cls=cls.__name__):
                leaked = []

                class Probe:
                    def __reduce__(self):
                        refs = [r for r in gc.get_referents(p) if type(r) is bytes]
                        leaked.extend(refs)
                        return (int, (42,))

                buf = io.BytesIO()
                p = cls(buf)
                p.dump([Probe(), "mutated_payload"])
                self.assertEqual(leaked, [])
                self.assertEqual(pickle.loads(buf.getvalue()), [42, "mutated_payload"])

    @unittest.skipUnless(HAS_GC_VERIFY, "requires _testinternalcapi.gc_verify")
    def test_gc_verify_no_holes_during_pickler_dump(self):
        class SubPickler(pickle.Pickler):
            pass

        for cls in (pickle.Pickler, SubPickler):
            with self.subTest(cls=cls.__name__):
                observed_holes = []

                class VerifyHook:
                    def __reduce__(self):
                        observed_holes.append(_testinternalcapi.gc_verify())
                        return (int, (99,))

                buf = io.BytesIO()
                p = cls(buf)
                p.dump([VerifyHook(), "payload" * 32])
                self.assertEqual(observed_holes, [[]])
                self.assertEqual(pickle.loads(buf.getvalue()), [99, "payload" * 32])


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesObjectsDictAndPinnedBoxesTests(unittest.TestCase):
    def test_objects_is_exact_dict_and_no_pinned_dict_leak(self):
        arr = (ctypes.c_char_p * 1)(b"a")
        objs = arr._objects
        self.assertIs(type(objs), dict)
        self.assertEqual(marshal.loads(marshal.dumps(objs)), {"0": b"a"})
        self.assertEqual(objs.fromkeys(["k"]), {"k": None})

        parr = (ctypes.py_object * 2)()
        parr[0] = 100000
        parr[1] = 1.25
        self.assertIs(type(parr._objects), dict)
        self.assertEqual(
            [r for r in gc.get_referents(parr._objects) if type(r) is dict],
            [],
        )
        self.assertEqual(
            [
                r for r in gc.get_referents(parr)
                if type(r) is dict and r is not parr._objects
            ],
            [],
        )
        gc.collect()
        junk = [bytes(64) for _ in range(200)]
        del junk
        self.assertEqual(parr[0], 100000)
        self.assertEqual(parr[1], 1.25)

    def test_nested_struct_copy_and_cast_pin_lifetimes(self):
        class Inner(ctypes.Structure):
            _fields_ = [("o", ctypes.py_object)]

        class Outer(ctypes.Structure):
            _fields_ = [("inner", Inner)]

        # Struct copy preserves pinned inline boxes after source is deleted
        arr = (Inner * 2)()
        src = Inner(9876543210987)
        arr[0] = src
        del src
        gc.collect()
        junk = [bytes(64) for _ in range(200)]
        del junk
        self.assertEqual(arr[0].o, 9876543210987)

        # Deeply nested struct copy
        outer_arr = (Outer * 2)()
        outer_src = Outer(Inner(1234567890123))
        outer_arr[0] = outer_src
        del outer_src
        gc.collect()
        self.assertEqual(outer_arr[0].inner.o, 1234567890123)

        # Self-assignment must not crash or create uncollectable cycles
        s = Inner(4444444444444)
        p = ctypes.pointer(s)
        p[0] = p[0]
        self.assertEqual(s.o, 4444444444444)

        # cast() shares pinned boxes in both directions
        a1 = (ctypes.py_object * 2)()
        a1[0] = 5555555555555
        p1 = ctypes.cast(a1, ctypes.POINTER(ctypes.py_object))
        self.assertIs(type(p1._objects), dict)
        del a1
        gc.collect()
        self.assertEqual(p1[0], 5555555555555)

        a2 = (ctypes.py_object * 2)()
        p2 = ctypes.cast(a2, ctypes.POINTER(ctypes.py_object))
        p2[0] = 6666666666666
        del p2
        gc.collect()
        junk = [bytes(64) for _ in range(200)]
        del junk
        self.assertEqual(a2[0], 6666666666666)

        # Overwrite inline -> inline -> heap releases old pinned boxes cleanly
        a2[0] = 7777777777777
        self.assertEqual(a2[0], 7777777777777)
        sentinel = ["heap_value"]
        a2[0] = sentinel
        self.assertIs(a2[0], sentinel)

        # Preserves R49-O06: cast() never mutates OrderedDict
        class P(ctypes.py_object):
            _as_parameter_ = 0

        od = OrderedDict(a=1)
        ctypes.cast(P(ctypes.py_object(od)), ctypes.c_void_p)
        self.assertEqual(len(od), 1)
        self.assertEqual(od.popitem(), ("a", 1))

    @unittest.skipUnless(HAS_GC_VERIFY, "requires _testinternalcapi.gc_verify")
    def test_gc_verify_no_holes_with_live_ctypes_pinned_boxes(self):
        class S(ctypes.Structure):
            _fields_ = [("o", ctypes.py_object)]

        arr = (ctypes.py_object * 2)()
        arr[0] = 100000
        arr[1] = 3.5

        s_arr = (S * 2)()
        tmp = S(9876543210987)
        s_arr[0] = tmp
        del tmp

        arr2 = (ctypes.py_object * 2)()
        cast_p = ctypes.cast(arr2, ctypes.POINTER(ctypes.py_object))
        cast_p[0] = 5555555555555
        del cast_p

        holes = _testinternalcapi.gc_verify()
        self.assertEqual(holes, [])
        self.assertEqual(arr[0], 100000)
        self.assertEqual(arr[1], 3.5)
        self.assertEqual(s_arr[0].o, 9876543210987)
        self.assertEqual(arr2[0], 5555555555555)


@unittest.skipIf(ctypes is None, "requires ctypes")
class CallEndPollOrderingTests(unittest.TestCase):
    def _make_set_exc(self):
        set_exc = ctypes.pythonapi.PyThreadState_SetAsyncExc
        tid = ctypes.c_ulong(threading.get_ident())
        return set_exc, tid

    def test_call_poll_exc_preserves_dst_across_jit_tiers(self):
        class E(Exception):
            pass

        set_exc, tid = self._make_set_exc()
        exc = ctypes.py_object(E)

        def g():
            x = "old"
            try:
                x = set_exc(tid, exc)
            except E:
                return x
            return "not raised"

        seen = set()
        for _ in range(500):
            seen.add(g())
        self.assertEqual(seen, {"old"})

    def test_callex_poll_exc_preserves_dst(self):
        class E(Exception):
            pass

        set_exc, tid = self._make_set_exc()
        exc = ctypes.py_object(E)
        args = (tid, exc)
        kw = {}

        def g_ex():
            x = "old"
            try:
                x = set_exc(*args)
            except E:
                return x
            return "not raised"

        def g_ex_kw():
            x = "old"
            try:
                x = set_exc(*args, **kw)
            except E:
                return x
            return "not raised"

        for fn in (g_ex, g_ex_kw):
            with self.subTest(fn=fn.__name__):
                seen = {fn() for _ in range(300)}
                self.assertEqual(seen, {"old"})

    def test_callkw_and_temporary_operands_poll_exc_preserves_dst(self):
        class E(Exception):
            pass

        set_exc, tid = self._make_set_exc()
        exc = ctypes.py_object(E)

        class Trigger:
            def __str__(self):
                set_exc(tid, exc)
                return "fresh_return_value"

        # Call.Str1 / Call.BuiltinFastKeywords / CallKw.NonPy paths
        def g_str():
            x = "old"
            try:
                x = str(Trigger())
            except E:
                return x
            return "not raised"

        def g_kw():
            x = "old"
            try:
                x = str(object=Trigger())
            except E:
                return x
            return "not raised"

        # Temporary callable + temporary arg
        def make_callable():
            return set_exc

        def g_temp():
            x = "old"
            try:
                x = make_callable()(ctypes.c_ulong(threading.get_ident()), ctypes.py_object(E))
            except E:
                return x
            return "not raised"

        for fn in (g_str, g_kw, g_temp):
            with self.subTest(fn=fn.__name__):
                seen = {fn() for _ in range(300)}
                self.assertEqual(seen, {"old"})

    def test_observed_call_poll_exc_preserves_dst(self):
        class E(Exception):
            pass

        set_exc, tid = self._make_set_exc()
        exc = ctypes.py_object(E)
        args = (tid, exc)

        def g_pos():
            x = "old"
            try:
                x = set_exc(tid, exc)
            except E:
                return x
            return "not raised"

        def g_ex():
            x = "old"
            try:
                x = set_exc(*args)
            except E:
                return x
            return "not raised"

        def tracer(frame, event, arg):
            return tracer

        sys.settrace(tracer)
        try:
            for _ in range(20):
                self.assertEqual(g_pos(), "old")
                self.assertEqual(g_ex(), "old")
        finally:
            sys.settrace(None)

    def test_poll_exc_closes_returned_object_without_leak(self):
        class E(Exception):
            pass

        set_exc, tid = self._make_set_exc()
        exc = ctypes.py_object(E)

        class ReturnedObj:
            pass

        refs = []

        class TriggerCallable:
            def __call__(self):
                obj = ReturnedObj()
                refs.append(weakref.ref(obj))
                set_exc(tid, exc)
                return obj

        cb = TriggerCallable()

        def g():
            x = "old"
            try:
                x = cb()
            except E:
                return x
            return "not raised"

        for _ in range(50):
            self.assertEqual(g(), "old")
        gc.collect()
        self.assertTrue(all(r() is None for r in refs))


if __name__ == "__main__":
    unittest.main()
