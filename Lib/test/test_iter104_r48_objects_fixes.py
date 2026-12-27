"""Regression tests for Iter 104 Track 104B (Round 48 Objects/** fixes).

Covers:
- R48-O02 & R48-O08: Objects/typeobject.c (call_legacy_del, subtype_dealloc,
  legacy_del_ran) — resurrection while queued in _PyFinalizerQueue, __class__
  mutation inside tp_del, and unraisablehook interactions.
- R48-O05: Objects/object.c (PyObject_RichCompareBool) — NULL argument checks
  matching upstream SystemError / identity semantics, plus C-API NULL audit.
- R48-O06: Objects/typeobject.c (inherit_slots) — conditional inheritance of
  tp_value_vectorcall_offset when subtypes override tp_call/tp_vectorcall_offset.
- R48-O07: Objects/typeobject.c (type_get_annotations, type_get_annotate,
  type_set_abstractmethods) — never hold _PyTypeMutation_Begin across Python
  callbacks (__annotate__, descriptor __get__, __bool__).
- R48-O09: Objects/dictobject.c (dict_update) — METH_VARARGS | METH_KEYWORDS
  upstream parity for positional-before-kwargs order, str-subclass cached hash
  preservation, and unbound dict.update error atomicity.
"""

import ctypes
import functools
import gc
import operator
import os
import sys
import threading
import unittest

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")


class TestLegacyDelDeferredDealloc(unittest.TestCase):
    def test_resurrection_while_queued_via_gc_get_objects(self):
        # R48-O02: an earlier finalizer resurrecting a queued tp_del object
        # must not trigger assert(Py_REFCNT(self) == 1) or UAF.
        saved = []
        del_calls = []

        @_testcapi.with_tp_del
        class B:
            def __init__(self):
                self.payload = [1, 2, 3]

            def __tp_del__(self):
                del_calls.append(self.payload)

        class A:
            def __del__(self):
                saved.extend(o for o in gc.get_objects() if type(o) is B)

        x = [B(), A(), B()]
        del x
        # Allocate churn to expose any UAF immediately under PYTHONMALLOC=debug.
        junk = [B() for _ in range(50)]
        self.assertGreaterEqual(len(saved), 1)
        for o in saved:
            self.assertEqual(o.payload, [1, 2, 3])

        before = len(del_calls)
        saved.clear()
        del junk
        gc.collect()
        # Resurrected B instances run __tp_del__ once they actually die.
        self.assertGreater(len(del_calls), before)

    def test_resurrection_inside_tp_del_and_second_death(self):
        resurrected = []
        calls = []

        @_testcapi.with_tp_del
        class R:
            def __init__(self):
                self.tag = "alive"

            def __tp_del__(self):
                calls.append(len(calls))
                if len(calls) == 1:
                    resurrected.append(self)

        r = R()
        del r
        self.assertEqual(len(calls), 1)
        self.assertEqual(len(resurrected), 1)
        self.assertEqual(resurrected[0].tag, "alive")

        resurrected.clear()
        self.assertEqual(len(calls), 2)

    def test_class_change_in_tp_del_does_not_leak_legacy_del_ran(self):
        # R48-O08: mutating self.__class__ to a non-tp_del class inside tp_del
        # must not leave self's address in legacy_del_ran.
        log = []

        class Plain:
            pass

        @_testcapi.with_tp_del
        class B:
            def __tp_del__(self):
                log.append("del")
                if len(log) == 1:
                    self.__class__ = Plain

        pool = [B() for _ in range(32)]
        b = pool.pop()
        addr = id(b)
        del b
        self.assertEqual(len(log), 1)

        kept = []
        reused = False
        for _ in range(4000):
            c = B()
            if id(c) == addr:
                reused = True
                before = len(log)
                del c
                after = len(log)
                self.assertEqual(after - before, 1)
                break
            kept.append(c)
        self.assertTrue(reused, "expected allocator address reuse")
        kept.clear()
        pool.clear()

    def test_class_change_to_other_tp_del_class(self):
        log = []

        @_testcapi.with_tp_del
        class B2:
            def __tp_del__(self):
                log.append("B2")

        @_testcapi.with_tp_del
        class B1:
            def __tp_del__(self):
                log.append("B1")
                self.__class__ = B2

        b = B1()
        addr = id(b)
        del b
        self.assertEqual(log, ["B1"])

        # Reuse address and ensure a fresh B2 still runs its tp_del.
        kept = []
        for _ in range(4000):
            c = B2()
            if id(c) == addr:
                before = len(log)
                del c
                self.assertEqual(len(log) - before, 1)
                break
            kept.append(c)
        kept.clear()

    def test_tp_del_exception_unraisablehook_resurrection_and_class_change(self):
        saved = []
        hook_events = []

        class Plain:
            pass

        @_testcapi.with_tp_del
        class ExcResurrect:
            def __init__(self, mode):
                self.mode = mode
                self.payload = [7, 8, 9]

            def __tp_del__(self):
                if self.mode == "silent":
                    return
                raise RuntimeError(self.mode)

        old_hook = sys.unraisablehook

        def custom_hook(unraisable):
            hook_events.append(str(unraisable.exc_value))
            for o in gc.get_objects():
                if type(o) is ExcResurrect:
                    if o.mode == "resurrect" and o not in saved:
                        saved.append(o)
                    elif o.mode == "reclass":
                        o.__class__ = Plain

        sys.unraisablehook = custom_hook
        try:
            a = ExcResurrect("resurrect")
            del a
            # Resurrected by unraisablehook: must stay alive and intact.
            self.assertEqual(len(saved), 1)
            self.assertEqual(saved[0].payload, [7, 8, 9])

            b = ExcResurrect("reclass")
            addr = id(b)
            del b
            # Must not leave stale legacy_del_ran.
            kept = []
            for _ in range(4000):
                c = ExcResurrect("plain")
                if id(c) == addr:
                    before = len(hook_events)
                    del c
                    self.assertEqual(len(hook_events) - before, 1)
                    break
                kept.append(c)
            for item in kept:
                item.mode = "silent"
            kept.clear()
            for item in saved:
                item.mode = "silent"
            saved.clear()
            c = None
            item = None
            gc.collect()
        finally:
            sys.unraisablehook = old_hook

    def test_tp_del_with_del_finalizer(self):
        events = []

        @_testcapi.with_tp_del
        class Both:
            def __del__(self):
                events.append("del")

            def __tp_del__(self):
                events.append("tp_del")

        x = Both()
        del x
        self.assertEqual(events, ["del", "tp_del"])


class TestObjectRichCompareBoolNull(unittest.TestCase):
    def test_richcomparebool_null_args_match_upstream(self):
        # R48-O05: PyObject_RichCompareBool must match upstream NULL handling
        # instead of dereferencing NULL inside _PyValue_RichCompareBool.
        rcb = ctypes.pythonapi.PyObject_RichCompareBool
        rcb.argtypes = [ctypes.py_object, ctypes.py_object, ctypes.c_int]
        rcb.restype = ctypes.c_int

        Py_LT, Py_LE, Py_EQ, Py_NE, Py_GT, Py_GE = 0, 1, 2, 3, 4, 5
        null = ctypes.py_object()

        # Identity short-circuit on (NULL, NULL) for EQ/NE matches upstream.
        self.assertEqual(rcb(null, null, Py_EQ), 1)
        self.assertEqual(rcb(null, null, Py_NE), 0)
        for op in (Py_LT, Py_LE, Py_GT, Py_GE):
            with self.assertRaises(SystemError):
                rcb(null, null, op)

        for other in ([], 1, 0, -5, 1.5, "abc", None, True, (1, 2)):
            for op in (Py_LT, Py_LE, Py_EQ, Py_NE, Py_GT, Py_GE):
                with self.assertRaises(SystemError):
                    rcb(null, other, op)
                with self.assertRaises(SystemError):
                    rcb(other, null, op)

    def test_other_object_capi_null_handling(self):
        # Sibling audit of public C-API entrypoints in Objects/object.c.
        rc = ctypes.pythonapi.PyObject_RichCompare
        rc.argtypes = [ctypes.py_object, ctypes.py_object, ctypes.c_int]
        rc.restype = ctypes.py_object
        null = ctypes.py_object()
        with self.assertRaises(SystemError):
            rc(null, 1, 2)
        with self.assertRaises(SystemError):
            rc(1, null, 2)

        for fn_name, expected in (
            ("PyObject_Repr", "<NULL>"),
            ("PyObject_Str", "<NULL>"),
            ("PyObject_ASCII", "<NULL>"),
            ("PyObject_Bytes", b"<NULL>"),
        ):
            fn = getattr(ctypes.pythonapi, fn_name)
            fn.argtypes = [ctypes.py_object]
            fn.restype = ctypes.py_object
            self.assertEqual(fn(null), expected)

        callable_check = ctypes.pythonapi.PyCallable_Check
        callable_check.argtypes = [ctypes.py_object]
        callable_check.restype = ctypes.c_int
        self.assertEqual(callable_check(null), 0)


class TestInheritSlotsValueVectorcallOffset(unittest.TestCase):
    def test_make_vectorcall_class_subclassing_partial(self):
        # R48-O06: C subtype with its own tp_call / tp_vectorcall_offset must
        # not inherit functools.partial's tp_value_vectorcall_offset.
        C = _testcapi.make_vectorcall_class(functools.partial)
        x = C(lambda: "BASE partial ran")
        self.assertEqual(x(), "tp_call")
        x.set_vectorcall(C)
        self.assertEqual(x(), "vectorcall")

    def test_python_subclass_of_make_vectorcall_class_partial(self):
        # Multi-level inheritance (D -> C -> functools.partial -> object) must
        # also keep C's dispatch instead of inheriting partial's value offset.
        C = _testcapi.make_vectorcall_class(functools.partial)

        class D(C):
            pass

        x = D(lambda: "BASE partial ran")
        self.assertEqual(x(), "tp_call")
        x.set_vectorcall(C)
        self.assertEqual(x(), "vectorcall")

    def test_plain_python_subclass_of_partial_inherits_vectorcall(self):
        class SubPartial(functools.partial):
            pass

        class SubSubPartial(SubPartial):
            pass

        for cls in (SubPartial, SubSubPartial):
            p = cls(lambda a, b=0: a + b, 10)
            self.assertEqual(p(5), 15)
            self.assertEqual(p(b=7), 17)

    def test_python_subclass_overriding_call(self):
        class CustomCall(functools.partial):
            def __call__(self, *args, **kwargs):
                return ("custom", args, kwargs)

        class Mixin:
            def __call__(self, *args, **kwargs):
                return ("mixin", args, kwargs)

        class MixinPartial(Mixin, functools.partial):
            pass

        c = CustomCall(lambda: "base")
        self.assertEqual(c(1, x=2), ("custom", (1,), {"x": 2}))
        m = MixinPartial(lambda: "base")
        self.assertEqual(m(3, y=4), ("mixin", (3,), {"y": 4}))

    def test_metaclass_overriding_call(self):
        class Meta(type):
            def __call__(cls, *args, **kwargs):
                return ("meta", cls.__name__, args, kwargs)

        class Foo(metaclass=Meta):
            pass

        self.assertEqual(Foo(1, k=2), ("meta", "Foo", (1,), {"k": 2}))


class TestTypeMutationScopeNoCallbacks(unittest.TestCase):
    def test_type_get_annotations_inside_annotate_and_fork(self):
        # R48-O07: type_get_annotations must not hold _PyTypeMutation_Begin
        # across user __annotate__().
        class Unrelated:
            pass

        class A:
            pass

        observed = []

        def annotate(fmt):
            observed.append(_testcapi.type_assign_version(Unrelated))
            return {"x": int}

        A.__annotate__ = annotate
        self.assertEqual(A.__annotations__, {"x": int})
        self.assertEqual(observed, [1])

        if not hasattr(os, "fork"):
            return

        class Unrelated2:
            pass

        class B:
            pass

        ready = threading.Event()
        release = threading.Event()
        inside = []

        def blocking_annotate(fmt):
            inside.append(_testcapi.type_assign_version(Unrelated2))
            ready.set()
            release.wait(timeout=5.0)
            return {}

        B.__annotate__ = blocking_annotate
        t = threading.Thread(target=lambda: B.__annotations__)
        t.start()
        try:
            self.assertTrue(ready.wait(timeout=5.0))
            r, w = os.pipe()
            pid = os.fork()
            if pid == 0:
                os.close(r)
                class ChildCls:
                    pass
                cv = _testcapi.type_assign_version(ChildCls)
                os.write(w, str(cv).encode())
                os.close(w)
                os._exit(0)
            os.close(w)
            _, status = os.waitpid(pid, 0)
            child_v = os.read(r, 64).decode()
            os.close(r)
        finally:
            release.set()
            t.join()

        self.assertEqual(inside, [1])
        self.assertEqual(status, 0)
        self.assertEqual(child_v, "1")
        class After:
            pass
        self.assertEqual(_testcapi.type_assign_version(After), 1)

    def test_type_get_annotations_descriptor_no_mutation_depth(self):
        class Unrelated:
            pass

        observed = []

        class Descr:
            def __get__(self, obj, objtype=None):
                observed.append(_testcapi.type_assign_version(Unrelated))
                return {"a": str}

        A = type("A", (), {"__annotations__": Descr()})
        self.assertEqual(A.__annotations__, {"a": str})
        self.assertEqual(observed, [1])

    def test_type_get_annotate_descriptor_no_mutation_depth(self):
        # Sibling of R48-O07: type_get_annotate must not hold mutation_depth
        # across descriptor __get__.
        class Unrelated:
            pass

        observed = []

        class Descr:
            def __get__(self, obj, objtype=None):
                observed.append(_testcapi.type_assign_version(Unrelated))
                return lambda fmt: {}

        A = type("A", (), {"__annotate__": Descr()})
        self.assertTrue(callable(A.__annotate__))
        self.assertEqual(observed, [1])

    def test_type_set_abstractmethods_bool_no_mutation_depth(self):
        # Sibling of R48-O07: type_set_abstractmethods must not hold
        # mutation_depth across value.__bool__().
        class Unrelated:
            pass

        observed = []

        class Truthy:
            def __bool__(self):
                observed.append(_testcapi.type_assign_version(Unrelated))
                return True

        class A:
            pass

        A.__abstractmethods__ = Truthy()
        self.assertEqual(observed, [1])


class TestDictUpdateSemantics(unittest.TestCase):
    def test_bound_update_kwargs_preserves_str_subclass_cached_hash(self):
        # R48-O09 Case A: d.update(**kw) must reuse cached hashes from kw
        # without re-calling str subclass __hash__.
        class K(str):
            bad = False

            def __hash__(self):
                if K.bad:
                    raise ValueError("rehash")
                return str.__hash__(self)

        kw = {"a": 1, K("b"): 2}
        K.bad = True
        d = {}
        d.update(**kw)
        self.assertEqual(sorted((str(k), v) for k, v in d.items()), [("a", 1), ("b", 2)])

    def test_bound_update_positional_applied_before_nonstr_kwargs(self):
        # R48-O09 Case B: positional mapping is merged before validating **kw.
        d = {}
        with self.assertRaises(TypeError):
            d.update({"z": 1}, **{1: 2})
        self.assertEqual(d, {"z": 1})

    def test_unbound_dict_update_kwargs_rehash_does_not_mutate_before_call(self):
        # R48-O09 Case C: unbound dict.update(d, mapping, **kw) unpacks **kw
        # into a dict before entering dict_update, so rehash error leaves d empty.
        class K(str):
            bad = False

            def __hash__(self):
                if K.bad:
                    raise ValueError("rehash")
                return str.__hash__(self)

        kw = {"a": 1, K("b"): 2}
        K.bad = True
        d = {}
        with self.assertRaisesRegex(ValueError, "rehash"):
            dict.update(d, {"z": 1}, **kw)
        self.assertEqual(d, {})

    def test_partial_and_methodcaller_atomic_nonstr_kwargs(self):
        class StrSub(str):
            pass

        d = {"keep": 0}
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            functools.partial(d.update, **{"a": 1, 2: 3})()
        self.assertEqual(d, {"keep": 0})

        d2 = {"keep": 0}
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            operator.methodcaller("update", **{"a": 1, 2: 3})(d2)
        self.assertEqual(d2, {"keep": 0})

        d3 = {}
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            functools.partial(d3.update, [("pos", 1)], **{2: 3})()
        self.assertEqual(d3, {"pos": 1})

        d4 = {}
        functools.partial(d4.update, **{StrSub("k"): 42})()
        self.assertEqual(d4, {"k": 42})


if __name__ == "__main__":
    unittest.main()
