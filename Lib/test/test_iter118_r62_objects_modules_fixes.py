"""Regression tests for Iter 118 Track 118B (Round-62 Objects/ and Modules/ fixes).

Covers:
1. Modules/_ctypes/_ctypes.c + Objects/dictobject.c (R62 Opus Bug 2 = Neon Bug 1):
   - Architectural write-before-KeepRef ordering eliminates the CDataPtrAnchor
     pin-table heuristic class of heap-UAF bugs:
     * Variant A: nested b_objects dict with >4 entries (size 6 and size 100)
       cleared in colliding key __eq__ during KeepRef_defer.
     * Variant B: natural multi-level Structure -> POINTER(Inner) hierarchy
       (depth 2 and depth 4, every dict size <= 2) cleared during KeepRef_defer.
     * Opus Bug 2: nested pointer arr[3] (>8 entries in arr._objects, owner key
       "1:3") with indexed write p[2] = value and dict watcher retargeting
       p.contents = replacement.
     * Error rollback safety: external buffer freed by callback that also raises
       does NOT UAF-write; pure OOM rolls back cleanly to previous value.
     * Pre-store / post-store re-entrancy, ABA (A -> B -> A), and inner None
       superseding mortal inline int outer keep C memory and b_objects consistent.
     * PyTuple_Check pre-write pinning handles arbitrary depth, indexed base
       owners, owned-buffer resize, and cyclic b_objects dicts safely.
2. Objects/typeobject.c (R62 Opus Bug 3):
   - type_set_bases_unlocked clears tp_primary_supers / tp_primary_depth /
     tp_mro_in_primary across the affected subclass subtree before calling any
     custom Meta.mro() and rebuilds only after tp_base and all MROs finalize
     (both success and rollback/re-entrancy paths).
3. Modules/_tracemalloc.c (R62 Opus Bug 4):
   - _tracemalloc._get_object_traceback returns None directly for inline
     PyValue scalars (int51, float64, None, bool) without boxing a temporary
     heap object at the query site.
4. Objects/typeobject.c + Include/internal/pycore_freelist.h (R62 Opus Bug 5 +
   whole-class PyJIT freelist audit):
   - inline_instances and all other PyJIT-only freelists (ascii_48/64,
     functions, sets/settables, exceptions, generators) bypass freelist
     pop/push when tracemalloc is active, matching upstream tracebacks for
     both fresh and reused allocations.
5. Objects/descrobject.c (R62 Opus Bug 7):
   - property.__isabstractmethod__ reads and pins prop_get, prop_set, prop_del
     individually per iteration so re-initializing the property inside an
     earlier __isabstractmethod__ check is observed immediately.
"""

import ctypes as C
import gc
import inspect
import tracemalloc
import _tracemalloc
import unittest
import weakref

try:
    import _testcapi
except ImportError:
    _testcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")

_DICT_WATCH_CB = C.PYFUNCTYPE(
    C.c_int, C.c_int, C.c_void_p, C.c_void_p, C.c_void_p
)
_API = C.pythonapi
_API.PyDict_AddWatcher.argtypes = [_DICT_WATCH_CB]
_API.PyDict_AddWatcher.restype = C.c_int
_API.PyDict_Watch.argtypes = [C.c_int, C.py_object]
_API.PyDict_Watch.restype = C.c_int
_API.PyDict_Unwatch.argtypes = [C.c_int, C.py_object]
_API.PyDict_Unwatch.restype = C.c_int
_API.PyDict_ClearWatcher.argtypes = [C.c_int]
_API.PyDict_ClearWatcher.restype = C.c_int


def _fresh_str(ch):
    return "".join([ch] * 50)


class TestCtypesWriteBeforeKeepRefArchitecture(unittest.TestCase):
    def test_r62_neon_bug1_variant_a_nested_dict_over_4_entries(self):
        class Inner(C.Structure):
            _fields_ = [("x", C.c_char_p), ("pad", C.c_char * 120)]

        class Outer(C.Structure):
            _fields_ = [("p", C.POINTER(Inner))]

        for extra_keys in (5, 100):
            with self.subTest(extra_keys=extra_keys):
                spray = []

                class Collider:
                    def __init__(self, target_key, container):
                        self.h = hash(target_key)
                        self.container = container
                        self.fired = False

                    def __hash__(self):
                        return self.h

                    def __eq__(self, other):
                        if not self.fired and other == "0:0:0":
                            self.fired = True
                            self.container["0"].clear()
                            gc.collect()
                            for _ in range(256):
                                spray.append(C.create_string_buffer(128))
                        return False

                o = Outer()
                inn = Inner()
                p1 = C.pointer(inn)
                for i in range(extra_keys):
                    p1._objects[f"d{i}"] = i
                o.p = p1
                sub = o.p.contents
                del p1, inn
                gc.collect()

                col = Collider("0:0:0", o._objects)
                o._objects[col] = 1
                sub.x = b"UAF_WRITE_PAYLOAD"

                self.assertTrue(col.fired)
                corrupted = sum(1 for buf in spray if any(buf.raw))
                self.assertEqual(corrupted, 0)

    def test_r62_neon_bug1_variant_b_natural_depth2_and_depth4(self):
        class Inner(C.Structure):
            _fields_ = [("x", C.c_char_p), ("pad", C.c_char * 120)]

        class Mid(C.Structure):
            _fields_ = [("p", C.POINTER(Inner))]

        class Outer(C.Structure):
            _fields_ = [("m", Mid)]

        class Top(C.Structure):
            _fields_ = [("o", Outer)]

        class Root(C.Structure):
            _fields_ = [("t", Top)]

        # Depth 2: Outer -> Mid -> POINTER(Inner)
        spray = []

        class Collider2:
            def __init__(self, container):
                self.h = hash("0:0:0:0")
                self.container = container
                self.fired = False

            def __hash__(self):
                return self.h

            def __eq__(self, other):
                if not self.fired and other == "0:0:0:0":
                    self.fired = True
                    self.container["0"]["0"].clear()
                    gc.collect()
                    for _ in range(256):
                        spray.append(C.create_string_buffer(128))
                return False

        o = Outer()
        m = Mid()
        inn = Inner()
        m.p = C.pointer(inn)
        o.m = m
        sub = o.m.p.contents
        del m, inn
        gc.collect()

        col2 = Collider2(o._objects)
        o._objects[col2] = 1
        sub.x = b"UAF_DEPTH2_PAYLOAD"
        self.assertTrue(col2.fired)
        self.assertEqual(sum(1 for buf in spray if any(buf.raw)), 0)

        # Depth 4: Root -> Top -> Outer -> Mid -> POINTER(Inner)
        spray4 = []

        class Collider4:
            def __init__(self, container):
                self.h = hash("0:0:0:0:0:0")
                self.container = container
                self.fired = False

            def __hash__(self):
                return self.h

            def __eq__(self, other):
                if not self.fired and other == "0:0:0:0:0:0":
                    self.fired = True
                    self.container["0"]["0"]["0"]["0"].clear()
                    gc.collect()
                    for _ in range(256):
                        spray4.append(C.create_string_buffer(128))
                return False

        r = Root()
        t = Top()
        o4 = Outer()
        m4 = Mid()
        inn4 = Inner()
        m4.p = C.pointer(inn4)
        o4.m = m4
        t.o = o4
        r.t = t
        sub4 = r.t.o.m.p.contents
        del t, o4, m4, inn4
        gc.collect()

        col4 = Collider4(r._objects)
        r._objects[col4] = 1
        sub4.x = b"UAF_DEPTH4_PAYLOAD"
        self.assertTrue(col4.fired)
        self.assertEqual(sum(1 for buf in spray4 if any(buf.raw)), 0)

    def test_r62_opus_bug2_nested_ptr_array_watcher_retarget(self):
        class S(C.Structure):
            _fields_ = [("buf", C.c_char * 64)]

        arr = (C.POINTER(S) * 10)()
        for i in range(10):
            arr[i].contents = S()
        big = (S * 4)()
        p = arr[3]
        p.contents = big[0]
        del big

        replacement = S()
        victims = []
        armed = [False]

        @_DICT_WATCH_CB
        def watcher(event, d, key, new):
            if armed[0]:
                armed[0] = False
                p.contents = replacement
                for _ in range(64):
                    victims.append((S * 4)())
            return 0

        wid = _API.PyDict_AddWatcher(watcher)
        self.assertGreaterEqual(wid, 0)
        self.assertEqual(_API.PyDict_Watch(wid, arr._objects), 0)
        try:
            value = S(b"A" * 60)
            armed[0] = True
            p[2] = value
            self.assertFalse(armed[0])
            corrupted = [i for i, v in enumerate(victims) if v[2].buf[:4] == b"AAAA"]
            self.assertEqual(corrupted, [])
        finally:
            _API.PyDict_Unwatch(wid, arr._objects)
            _API.PyDict_ClearWatcher(wid)

    def test_external_error_rollback_does_not_uaf_freed_buffer(self):
        class Inner(C.Structure):
            _fields_ = [("x", C.c_char_p), ("pad", C.c_char * 120)]

        class Mid(C.Structure):
            _fields_ = [("p", C.POINTER(Inner))]

        class Outer(C.Structure):
            _fields_ = [("m", Mid)]

        spray = []

        class FailingCollider:
            def __init__(self, container):
                self.h = hash("0:0:0:0")
                self.container = container
                self.fired = False

            def __hash__(self):
                return self.h

            def __eq__(self, other):
                if not self.fired and other == "0:0:0:0":
                    self.fired = True
                    # Free Inner AND raise an exception to trigger error rollback!
                    self.container["0"]["0"].clear()
                    gc.collect()
                    for _ in range(256):
                        spray.append(C.create_string_buffer(b"\x5a" * 127))
                    raise RuntimeError("callback freed target and failed")
                return False

        o = Outer()
        m = Mid()
        inn = Inner()
        m.p = C.pointer(inn)
        o.m = m
        sub = o.m.p.contents
        del m, inn
        gc.collect()

        col = FailingCollider(o._objects)
        o._objects[col] = 1
        with self.assertRaisesRegex(RuntimeError, "callback freed target"):
            sub.x = b"SHOULD_NOT_ROLLBACK_INTO_SPRAY"
        self.assertTrue(col.fired)
        # None of the sprayed buffers may be zeroed or overwritten by rollback.
        expected = b"\x5a" * 127 + b"\x00"
        corrupted = sum(1 for buf in spray if buf.raw != expected)
        self.assertEqual(corrupted, 0)

    def test_pre_store_aba_and_inline_none_reentrancy(self):
        h0 = hash("0")

        class Box:
            def __init__(self, tag):
                self.tag = tag

        # Case 1: Pre-store ABA (outer A -> inner B -> inner2 A)
        a = Box("A")
        b = Box("B")
        fired = [0]

        class KEqABA:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    if fired[0] == 0:
                        fired[0] = 1
                        x.value = b
                        x.value = a
                    return True
                return self is other

        k = KEqABA()
        d = {k: Box("init")}
        x = C.py_object(d)
        x.value = a
        self.assertEqual(fired[0], 1)
        self.assertIs(x.value, a)
        self.assertIs(d[k], a)

        # Case 2: Outer is mortal inline int; pre-store collider sets None.
        fired2 = [False]

        class KEqNone:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    if not fired2[0]:
                        fired2[0] = True
                        x2.value = None
                    return True
                return self is other

        k2 = KEqNone()
        d2 = {k2: Box("init2")}
        x2 = C.py_object(d2)
        mortal_int = int("987654321") + 1
        x2.value = mortal_int
        self.assertTrue(fired2[0])
        gc.collect()
        self.assertIsNone(x2.value)

    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_pure_oom_rollback_restores_previous_value(self):
        # Test OOM during KeepRef_defer on ctypes_setfunc_and_keepref and _PyCData_set
        arr = (C.py_object * 2)()
        init_val = _fresh_str("init")
        arr[0] = init_val
        arr[1] = _fresh_str("keep")

        # Trigger OOM on new key insertion (dict resize / unique_key) across a
        # small range of allocation failure points.
        for delay in range(0, 6):
            arr2 = (C.py_object * 2)()
            arr2[0] = init_val
            _testcapi.set_nomemory(delay, 1)
            try:
                arr2[0] = int("123456789") + delay
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            gc.collect()
            _spray = [b"Q" * 64 for _ in range(128)]
            val = arr2[0]
            self.assertIn(val, (init_val, 123456789 + delay))

        # Test Pointer.contents OOM rollback
        a = C.c_int(111)
        b = C.c_int(222)
        for delay in range(0, 6):
            p = C.pointer(a)
            _testcapi.set_nomemory(delay, 1)
            try:
                p.contents = b
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            self.assertIn(p.contents.value, (111, 222))

    def test_tuple_prewrite_pinning_depth2_indexed_base_and_cycle(self):
        # Case 1: Opus Bug 2 scenario via tuple constructor (p[2] = (b"B"*60,))
        armed = [False]
        victims = []
        replacement = None

        class S(C.Structure):
            _fields_ = [("buf", C.c_char * 64)]

            def __init__(self, buf=b""):
                super().__init__(buf)
                if armed[0]:
                    armed[0] = False
                    p.contents = replacement
                    gc.collect()
                    for _ in range(64):
                        victims.append((S * 4)())

        replacement = S()
        arr = (C.POINTER(S) * 10)()
        for i in range(10):
            arr[i].contents = S()
        big = (S * 4)()
        p = arr[3]
        p.contents = big[0]
        # Add a cycle into arr._objects to verify DFS cycle safety!
        arr._objects["cycle"] = arr._objects
        arr._objects["cycle_tuple"] = (arr._objects,)
        del big
        gc.collect()

        armed[0] = True
        p[2] = (b"B" * 60,)
        self.assertFalse(armed[0])
        corrupted = [i for i, v in enumerate(victims) if v[2].buf[:4] == b"BBBB"]
        self.assertEqual(corrupted, [])
        del arr._objects["cycle"], arr._objects["cycle_tuple"]

        # Case 2: Depth-2 nested struct tuple constructor pinning + release
        armed2 = [False]

        class Leaf(C.Structure):
            _fields_ = [("pad", C.c_char * 120), ("v", C.c_int)]

            def __init__(self, pad=b"", v=0):
                super().__init__(pad, v)
                if armed2[0]:
                    armed2[0] = False
                    o._objects["0"]["0"].clear()
                    gc.collect()

        class Mid2(C.Structure):
            _fields_ = [("p", C.POINTER(Leaf))]

        class Outer2(C.Structure):
            _fields_ = [("m", Mid2)]

        o = Outer2()
        m = Mid2()
        leaf = Leaf(b"X" * 120, 1)
        leaf_ref = weakref.ref(leaf)
        m.p = C.pointer(leaf)
        o.m = m
        sub = o.m.p
        del m, leaf
        gc.collect()

        armed2[0] = True
        sub[0] = (b"Y" * 120, 99)
        self.assertFalse(armed2[0])
        gc.collect()
        # Pin was released after assignment completed, so unreferenced leaf is gone.
        self.assertIsNone(leaf_ref())


class TestTypePrimaryDepthDuringBasesMutation(unittest.TestCase):
    def test_r62_opus_bug3_issubclass_isinstance_during_custom_mro_rollback(self):
        class M(type):
            armed = False

            def mro(cls):
                if M.armed and cls.__name__ == "F":
                    during = (issubclass(D, A), isinstance(D(), A))
                    self.assertEqual(during, (True, True))
                    raise ZeroDivisionError
                return super().mro()

        class Y:
            pass

        class X(Y):
            pass

        class A(X):
            pass

        class F(A, metaclass=M):
            pass

        class D(A):
            pass

        M.armed = True
        with self.assertRaises(ZeroDivisionError):
            A.__bases__ = (Y,)
        M.armed = False
        self.assertIn(A, D.__mro__)
        self.assertTrue(issubclass(D, A))
        self.assertTrue(isinstance(D(), A))
        self.assertTrue(issubclass(D, X))

    def test_r62_opus_bug3_success_and_jit_warm_isinstance(self):
        observed = []

        def check_inst(obj, cls):
            return isinstance(obj, cls)

        class M(type):
            armed = False

            def mro(cls):
                if M.armed and cls.__name__ == "F":
                    observed.append((
                        issubclass(D, A),
                        isinstance(D(), A),
                        check_inst(D(), A),
                        issubclass(D, X),
                    ))
                return super().mro()

        class Y:
            pass

        class X(Y):
            pass

        class A(X):
            pass

        class F(A, metaclass=M):
            pass

        class D(A):
            pass

        # Warm up JIT inline isinstance specialization before __bases__ mutation.
        d_inst = D()
        for _ in range(200):
            self.assertTrue(check_inst(d_inst, A))

        M.armed = True
        A.__bases__ = (Y,)
        M.armed = False

        self.assertEqual(observed, [(True, True, True, True)])
        self.assertTrue(issubclass(D, A))
        self.assertTrue(isinstance(D(), A))
        self.assertTrue(check_inst(d_inst, A))
        self.assertTrue(issubclass(D, Y))
        self.assertFalse(issubclass(D, X))
        self.assertFalse(check_inst(d_inst, X))

    def test_r62_opus_bug3_reentrant_bases_mutation_in_mro(self):
        class Z:
            pass

        class Y:
            pass

        class X(Y):
            pass

        class M(type):
            armed = False

            def mro(cls):
                if M.armed and cls.__name__ == "F":
                    M.armed = False
                    self.assertTrue(issubclass(D, A))
                    A.__bases__ = (Z,)
                    raise RuntimeError("abort outer after reentrant set_bases")
                return super().mro()

        class A(X):
            pass

        class F(A, metaclass=M):
            pass

        class D(A):
            pass

        M.armed = True
        with self.assertRaises(RuntimeError):
            A.__bases__ = (Y,)
        self.assertTrue(issubclass(A, Z))
        self.assertTrue(issubclass(D, A))
        self.assertTrue(issubclass(D, Z))
        self.assertFalse(issubclass(D, Y))
        self.assertFalse(issubclass(D, X))


class TestTracemallocInlineValuesAndFreelists(unittest.TestCase):
    def tearDown(self):
        if tracemalloc.is_tracing():
            tracemalloc.stop()

    def test_r62_opus_bug4_inline_scalars_no_bogus_query_traceback(self):
        tracemalloc.start(1)
        x_int = int("1000000000000")
        x_flt = float("3.1415926535") + 0.0
        big_int_line = inspect.currentframe().f_lineno + 1
        x_big = (1 << 100) + int("7")

        for scalar in (x_int, x_flt, None, True, False):
            self.assertIsNone(_tracemalloc._get_object_traceback(scalar))
            self.assertIsNone(tracemalloc.get_object_traceback(scalar))

        tb_big = tracemalloc.get_object_traceback(x_big)
        self.assertIsNotNone(tb_big)
        self.assertEqual(tb_big[0].lineno, big_int_line)

    def test_r62_opus_bug5_inline_instances_fresh_and_reused(self):
        class P:
            def __init__(self, x):
                self.x = x

        def make(n):
            return [P(i) for i in range(n)]

        # Populate inline_instances freelist before tracemalloc starts.
        for _ in range(100):
            make(100)

        tracemalloc.start(1)
        objs = make(100)
        missing = sum(tracemalloc.get_object_traceback(o) is None for o in objs)
        self.assertEqual(missing, 0)

        def alloc_a():
            return P(1)

        def alloc_b():
            return P(2)

        line_b = inspect.getsourcelines(alloc_b)[1] + 1
        a = alloc_a()
        del a
        b = alloc_b()
        tb = tracemalloc.get_object_traceback(b)
        self.assertIsNotNone(tb)
        self.assertEqual(tb[0].lineno, line_b)

    def test_pyjit_only_freelists_traced_under_tracemalloc(self):
        def make_fn():
            def f():
                return 1
            return f

        def make_gen():
            yield 1

        # Warm up every PyJIT-only freelist before tracemalloc.start().
        for _ in range(100):
            [f"s{i}_abcdef" for i in range(20)]
            [f"long_ascii_{i}_0123456789" for i in range(20)]
            [make_fn() for _ in range(20)]
            [set([i]) for i in range(20)]
            [ValueError(i) for i in range(20)]
            [AttributeError(i) for i in range(20)]
            [StopIteration(i) for i in range(20)]
            [make_gen() for _ in range(20)]

        tracemalloc.start(1)
        groups = [
            ("ascii_48", [f"a{i}_xyz" for i in range(20)]),
            ("ascii_64", [f"longer_str_{i}_01234567" for i in range(20)]),
            ("functions", [make_fn() for _ in range(20)]),
            ("sets", [set([i]) for i in range(20)]),
            ("base_exceptions", [ValueError(i) for i in range(20)]),
            ("attr_errors", [AttributeError(i) for i in range(20)]),
            ("stop_iterations", [StopIteration(i) for i in range(20)]),
            ("generators", [make_gen() for _ in range(20)]),
        ]
        for name, objs in groups:
            with self.subTest(freelist=name):
                missing = sum(
                    tracemalloc.get_object_traceback(o) is None for o in objs
                )
                self.assertEqual(missing, 0)

        # Also check reuse does not report stale traceback from alloc_first.
        def alloc_set_1():
            return {1, 2, 3}

        def alloc_set_2():
            return {4, 5, 6}

        line_s2 = inspect.getsourcelines(alloc_set_2)[1] + 1
        s1 = alloc_set_1()
        del s1
        s2 = alloc_set_2()
        tb_s2 = tracemalloc.get_object_traceback(s2)
        self.assertIsNotNone(tb_s2)
        self.assertEqual(tb_s2[0].lineno, line_s2)


class TestPropertyIsAbstractMethodFreshFields(unittest.TestCase):
    def test_r62_opus_bug7_fget_reinit_sets_abstract_fset(self):
        class Abstract:
            __isabstractmethod__ = True

        class Getter:
            @property
            def __isabstractmethod__(self):
                p.__init__(g, Abstract())
                return False

        g = Getter()
        p = property(g)
        self.assertTrue(p.__isabstractmethod__)

    def test_r62_opus_bug7_fset_reinit_sets_abstract_fdel(self):
        class Abstract:
            __isabstractmethod__ = True

        class NonAbstract:
            __isabstractmethod__ = False

        class Setter:
            @property
            def __isabstractmethod__(self):
                p.__init__(NonAbstract(), s, Abstract())
                return False

        s = Setter()
        p = property(NonAbstract(), s)
        self.assertTrue(p.__isabstractmethod__)

    def test_r62_opus_bug7_fget_reinit_clears_abstract_fset(self):
        class Abstract:
            __isabstractmethod__ = True

        class Getter:
            @property
            def __isabstractmethod__(self):
                p.__init__(g, None, None)
                return False

        g = Getter()
        p = property(g, Abstract(), Abstract())
        self.assertFalse(p.__isabstractmethod__)


if __name__ == "__main__":
    unittest.main()
