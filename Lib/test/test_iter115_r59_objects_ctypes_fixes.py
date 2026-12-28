"""Regression tests for Iter 115 Track 115B (Round-59 Objects/ and _ctypes/ fixes).

Covers:
1. Include/internal/pycore_dict.h + Objects/dictobject.c +
   Modules/_ctypes/_ctypes.c (R59 Opus Bug 1a & 1b):
   - _PyDict_SetValueReportStore() accepts an optional PyValue *displaced_out
     parameter and transfers ownership of the actually displaced value across
     combined unicode, combined general, and split tables without closing it
     inside the store.
   - KeepRef_lock_held() passes &displaced directly to
     _PyDict_SetValueReportStore() (deleting the fragile pre-store
     ctypes_dict_get_exact_ascii_key() heuristic), keeping displaced backing
     memory (e.g. mmap) alive across C memory writes even for str subclass keys,
     non-str equal keys, colliding __eq__ callbacks that insert the key right
     before returning False, and pre-store dict watchers.
2. Objects/frameobject.c (R59 Opus Bug 2):
   - frame_lineno_set_impl() takes a strong reference to suspended_gen before
     claiming FRAME_EXECUTING and restores gi_frame_state = FRAME_SUSPENDED
     before Py_XDECREF(suspended_gen) on a single unified cleanup path, so
     dropping the last external reference to the generator during
     warnings.showwarning or slot unwinding cannot free/reuse the generator
     before gi_frame_state is restored.
3. Objects/weakrefobject.c (R59 Opus Bug 4):
   - proxy_index wraps _PyValue_IndexExact (matching upstream PyNumber_Index)
     so weakref.proxy.__index__() converts int subclasses (such as bool) to
     exact int with DeprecationWarning.
"""

import ctypes
import gc
import inspect
import mmap
import operator
import sys
import unittest
import warnings
import weakref


_DICT_WATCH_CB = ctypes.PYFUNCTYPE(
    ctypes.c_int, ctypes.c_int, ctypes.py_object, ctypes.c_void_p, ctypes.c_void_p
)
_API = ctypes.pythonapi
_API.PyDict_AddWatcher.argtypes = [_DICT_WATCH_CB]
_API.PyDict_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyDict_ClearWatcher.argtypes = [ctypes.c_int]


class TestCtypesKeepRefDisplacedValueNoUAF(unittest.TestCase):
    def _make_mmap_backed_struct(self, field_type):
        class P(ctypes.Structure):
            _fields_ = [("p", field_type)]

        m = mmap.mmap(-1, mmap.PAGESIZE)
        c = ctypes.c_char.from_buffer(m)
        addr = ctypes.addressof(c)
        del c
        s = P.from_address(addr)
        return s, m

    def test_r59_bug1a_str_subclass_key_displaced_mmap_char_p(self):
        class S(str):
            pass

        s, m = self._make_mmap_backed_struct(ctypes.c_char_p)
        s.p = b"first"
        d = s._objects
        d.clear()
        d[S("0")] = m
        del m

        # Must keep displaced mmap alive across C pointer write to s.p.
        s.p = b"second"
        self.assertEqual(d["0"], b"second")

    def test_r59_bug1a_custom_equal_key_displaced_mmap_wchar_p(self):
        class EqualZero:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                return other == "0"

        s, m = self._make_mmap_backed_struct(ctypes.c_wchar_p)
        s.p = "first"
        d = s._objects
        d.clear()
        d[EqualZero()] = m
        del m

        s.p = "second"
        self.assertIn("0", d)
        self.assertEqual(type(d["0"]).__name__, "PyCapsule")

    def test_r59_bug1a_str_subclass_key_displaced_mmap_inline_mortal_int(self):
        # Exercises the need_inline_pin branch of KeepRef_lock_held().
        class S(str):
            pass

        s, m = self._make_mmap_backed_struct(ctypes.py_object)
        s.p = object()
        d = s._objects
        d.clear()
        d[S("0")] = m
        del m

        mortal_int = int("123456789") + 1
        s.p = mortal_int
        self.assertEqual(d["0"], mortal_int)

    def test_r59_bug1b_colliding_eq_inserts_mmap_before_returning_false(self):
        s, m = self._make_mmap_backed_struct(ctypes.c_char_p)
        s.p = b"first"
        d = s._objects
        d.clear()

        box = [m]
        del m
        armed = [True]

        class Collider:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                if armed[0] and other == "0":
                    armed[0] = False
                    d["0"] = box[0]
                    box[0] = None
                return False

        d[Collider()] = 123
        s.p = b"second"
        self.assertFalse(armed[0])
        self.assertEqual(d["0"], b"second")

    def test_r59_bug1b_colliding_eq_inserts_mmap_with_inline_pin(self):
        # Exercises colliding __eq__ inserting mmap on the need_inline_pin path.
        s, m = self._make_mmap_backed_struct(ctypes.py_object)
        s.p = object()
        d = s._objects
        d.clear()

        box = [m]
        del m
        armed = [True]

        class Collider:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                if armed[0] and other == "0":
                    armed[0] = False
                    d["0"] = box[0]
                    box[0] = None
                return False

        d[Collider()] = 123
        mortal_float = float("12345.625") + 0.125
        s.p = mortal_float
        self.assertFalse(armed[0])
        self.assertEqual(d["0"], mortal_float)

    def test_dict_watcher_inserts_mmap_before_store(self):
        s, m = self._make_mmap_backed_struct(ctypes.c_char_p)
        s.p = b"first"
        d = s._objects
        d.clear()

        box = [m]
        del m
        fired = [False]

        def cb(event, watched, key, val):
            if event == 0 and not fired[0] and watched is d:
                fired[0] = True
                d["0"] = box[0]
                box[0] = None
            return 0

        c_cb = _DICT_WATCH_CB(cb)
        wid = _API.PyDict_AddWatcher(c_cb)
        self.assertGreaterEqual(wid, 0)
        try:
            self.assertEqual(_API.PyDict_Watch(wid, d), 0)
            s.p = b"second"
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(fired[0])
        self.assertEqual(d["0"], b"second")

    def test_pointer_contents_str_subclass_key_displaced_mmap(self):
        class S(str):
            pass

        m = mmap.mmap(-1, mmap.PAGESIZE)
        c = ctypes.c_char.from_buffer(m)
        addr = ctypes.addressof(c)
        del c

        ptr_type = ctypes.POINTER(ctypes.c_int)
        p = ptr_type.from_address(addr)
        x = ctypes.c_int(42)
        p.contents = x
        d = p._objects
        self.assertIsInstance(d, dict)
        d.clear()
        d[S("1")] = m
        del m

        y = ctypes.c_int(99)
        p.contents = y
        self.assertEqual(d["1"], y)

    def test_struct_nested_field_str_subclass_key_displaced_mmap(self):
        class S(str):
            pass

        class Inner(ctypes.Structure):
            _fields_ = [("x", ctypes.c_int)]

        class Outer(ctypes.Structure):
            _fields_ = [("inner", Inner)]

        m = mmap.mmap(-1, mmap.PAGESIZE)
        c = ctypes.c_char.from_buffer(m)
        addr = ctypes.addressof(c)
        del c

        o = Outer.from_address(addr)
        i1 = Inner(1)
        o.inner = i1
        d = o._objects
        self.assertIsInstance(d, dict)
        d.clear()
        d[S("0")] = m
        del m

        i2 = Inner(2)
        o.inner = i2
        # Backing mmap `m` was kept alive across the memmove in o.inner = i2
        # and then released after the write; verify b_objects updated cleanly.
        self.assertIs(d["0"], i2._objects)


class TestSuspendedGenFLinenoStrongRef(unittest.TestCase):
    def test_r59_bug2_drop_gen_in_showwarning_no_uaf_or_corruption(self):
        def gen():
            yield 1
            x = 2
            yield 3

        g = gen()
        self.assertEqual(next(g), 1)
        f = g.gi_frame
        base = gen.__code__.co_firstlineno
        reused = []
        armed = [True]

        def hook(*args, **kwargs):
            nonlocal g
            g = None
            for _ in range(50):
                h = gen()
                self.assertEqual(list(h), [1, 3])
                reused.append(h)

        old_showwarning = warnings.showwarning
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("always")
                warnings.showwarning = hook

                def tracer(frame, event, arg):
                    if event == "line" and armed[0]:
                        armed[0] = False
                        f.f_trace = tracer
                        f.f_lineno = base + 3
                    return tracer

                def target():
                    pass

                sys.settrace(tracer)
                try:
                    target()
                finally:
                    sys.settrace(None)
        finally:
            warnings.showwarning = old_showwarning

        self.assertFalse(armed[0])
        self.assertEqual(len(reused), 50)
        for h in reused:
            self.assertEqual(inspect.getgeneratorstate(h), "GEN_CLOSED")
            with self.assertRaises(StopIteration):
                next(h)

    def test_drop_gen_with_finally_in_showwarning_runs_cleanly(self):
        finally_ran = []

        def gen():
            try:
                yield 1
                x = 2
                yield 3
            finally:
                finally_ran.append(True)

        g = gen()
        self.assertEqual(next(g), 1)
        f = g.gi_frame
        base = gen.__code__.co_firstlineno
        armed = [True]

        def hook(*args, **kwargs):
            nonlocal g
            g = None

        old_showwarning = warnings.showwarning
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("always")
                warnings.showwarning = hook

                def tracer(frame, event, arg):
                    if event == "line" and armed[0]:
                        armed[0] = False
                        f.f_trace = tracer
                        f.f_lineno = base + 4
                    return tracer

                def target():
                    pass

                sys.settrace(tracer)
                try:
                    target()
                finally:
                    sys.settrace(None)
        finally:
            warnings.showwarning = old_showwarning

        gc.collect()
        self.assertFalse(armed[0])
        self.assertEqual(finally_ran, [True])

    def test_warning_as_error_restores_suspended_gen_state(self):
        def gen():
            yield 1
            x = 2
            yield 3

        g = gen()
        self.assertEqual(next(g), 1)
        f = g.gi_frame
        base = gen.__code__.co_firstlineno
        caught = []
        armed = [True]

        with warnings.catch_warnings():
            warnings.simplefilter("error", RuntimeWarning)

            def tracer(frame, event, arg):
                if event == "line" and armed[0]:
                    armed[0] = False
                    f.f_trace = tracer
                    try:
                        f.f_lineno = base + 3
                    except RuntimeWarning as exc:
                        caught.append(exc)
                return tracer

            def target():
                pass

            sys.settrace(tracer)
            try:
                target()
            finally:
                sys.settrace(None)

        self.assertEqual(len(caught), 1)
        self.assertEqual(inspect.getgeneratorstate(g), "GEN_SUSPENDED")
        self.assertEqual(next(g), 3)
        with self.assertRaises(StopIteration):
            next(g)

    def test_drop_gen_during_slot_unwind_del_no_uaf(self):
        reused = []
        gen_holder = [None]

        class IterDropGenOnDel:
            def __iter__(self):
                return self

            def __next__(self):
                return 1

            def __del__(self):
                gen_holder[0] = None
                for _ in range(50):
                    h = simple_gen()
                    list(h)
                    reused.append(h)

        def simple_gen():
            yield 1

        def gen():
            for x in IterDropGenOnDel():
                yield x
            yield 2

        g = gen()
        gen_holder[0] = g
        self.assertEqual(next(g), 1)
        f = g.gi_frame
        base = gen.__code__.co_firstlineno
        del g
        armed = [True]

        def tracer(frame, event, arg):
            if event == "line" and armed[0]:
                armed[0] = False
                f.f_trace = tracer
                f.f_lineno = base + 3
            return tracer

        def target():
            pass

        sys.settrace(tracer)
        try:
            target()
        finally:
            sys.settrace(None)

        self.assertFalse(armed[0])
        self.assertEqual(len(reused), 50)
        for h in reused:
            self.assertEqual(inspect.getgeneratorstate(h), "GEN_CLOSED")
            with self.assertRaises(StopIteration):
                next(h)


class TestWeakrefProxyIndexExactInt(unittest.TestCase):
    def test_r59_bug4_proxy_index_bool_returns_exact_int_with_warning(self):
        class C:
            def __index__(self):
                return True

        c = C()
        p = weakref.proxy(c)

        with warnings.catch_warnings(record=True) as w:
            warnings.simplefilter("always")
            r = type(p).__index__(p)
        self.assertIs(type(r), int)
        self.assertEqual(r, 1)
        self.assertEqual(len(w), 1)
        self.assertIs(w[0].category, DeprecationWarning)

        with warnings.catch_warnings(record=True) as w2:
            warnings.simplefilter("always")
            r2 = operator.index(p)
        self.assertIs(type(r2), int)
        self.assertEqual(r2, 1)
        self.assertEqual(len(w2), 1)
        self.assertIs(w2[0].category, DeprecationWarning)

    def test_proxy_index_int_subclass_and_callable_proxy(self):
        class SubInt(int):
            pass

        class C:
            def __init__(self, val):
                self.val = val

            def __index__(self):
                return self.val

            def __call__(self):
                return 0

        for raw, expected_warn in [
            (False, True),
            (SubInt(7), True),
            (SubInt(-(1 << 80)), True),
            (0, False),
            (-42, False),
            (1 << 90, False),
        ]:
            c = C(raw)
            p = weakref.proxy(c)
            with warnings.catch_warnings(record=True) as w:
                warnings.simplefilter("always")
                r = type(p).__index__(p)
            self.assertIs(type(r), int)
            self.assertEqual(r, int(raw))
            if expected_warn:
                self.assertEqual(len(w), 1)
                self.assertIs(w[0].category, DeprecationWarning)
            else:
                self.assertEqual(len(w), 0)

    def test_proxy_index_non_int_and_dead_ref_errors(self):
        class Bad:
            def __index__(self):
                return "not an int"

        b = Bad()
        pb = weakref.proxy(b)
        with self.assertRaises(TypeError):
            type(pb).__index__(pb)
        with self.assertRaises(TypeError):
            operator.index(pb)

        class Good:
            def __index__(self):
                return 5

        g = Good()
        pg = weakref.proxy(g)
        del g
        gc.collect()
        with self.assertRaises(ReferenceError):
            type(pg).__index__(pg)
        with self.assertRaises(ReferenceError):
            operator.index(pg)


if __name__ == "__main__":
    unittest.main()
