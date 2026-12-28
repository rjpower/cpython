"""Regression tests for Track 114A Round-58 PyJIT fixes.

Covers:
1. Python/register_ops/getattr.rop + Python/specialize.c (Opus Bug 1 & Bug 2):
   - py.GetAttr.Generic always routes through _PyValue_GetAttr (never claims
     Python frames in place), preserving AttributeError.name/.obj on
     __code__ swaps, polymorphic misses, and de-specialized sites.
   - Failed GetAttr re-specialization de-specializes back to GetAttr.Generic
     with exponential backoff and clears stale FB_ATTR payloads, matching
     upstream unspecialize(instr).
2. Modules/_operator.c (Opus Bug 3):
   - methodcaller_call() (tp_call, used for >= _METHODCALLER_MAX_ARGS total
     args and explicit __call__) routes through _PyValue_GetAttr +
     _PyValue_Call, rejecting non-string keyword keys with
     "keywords must be strings" while keeping vectorcall parity for < 8 args.
3. Python/ir.c (Neon BUG-02):
   - prelower_process_item() probes container attributes on func.__defaults__
     and func.__kwdefaults__ (instances, classes, modules, weakref.proxy)
     without invoking __eq__ or starving the container budget under OOM.
"""

import gc
import operator
import types
import unittest
import weakref

try:
    import _testcapi
except ImportError:
    _testcapi = None


class TestGetAttrGenericParity(unittest.TestCase):
    """Opus Bug 1 & Bug 2: GetAttr.Generic parity and failed respec unspecialize."""

    def test_getattribute_code_swap_preserves_attr_error_context(self):
        class C:
            def __getattribute__(self, name):
                return 1

        def replacement(self, name):
            raise AttributeError("boom")

        def load(o):
            return o.foo

        c = C()
        for _ in range(500):
            self.assertEqual(load(c), 1)

        C.__getattribute__.__code__ = replacement.__code__
        with self.assertRaises(AttributeError) as cm:
            load(c)
        self.assertEqual(cm.exception.name, "foo")
        self.assertIs(cm.exception.obj, c)

    def test_property_code_swap_preserves_attr_error_context(self):
        class C:
            @property
            def x(self):
                return 1

        def replacement(self):
            raise AttributeError("prop boom")

        def load(o):
            return o.x

        c = C()
        for _ in range(500):
            self.assertEqual(load(c), 1)

        C.x.fget.__code__ = replacement.__code__
        with self.assertRaises(AttributeError) as cm:
            load(c)
        self.assertEqual(cm.exception.name, "x")
        self.assertIs(cm.exception.obj, c)

    def test_failed_respec_unspecializes_property_and_preserves_ctx(self):
        class C:
            bad = False

            @property
            def x(self):
                if self.bad:
                    raise AttributeError("boom")
                return 1

        class Data:
            def __get__(self, o, t):
                return 2

            def __set__(self, o, v):
                pass

        class D:
            x = Data()

        def trial(misses):
            ns = {}
            exec("def load(o): return o.x", ns)
            load, good, bad, d = ns["load"], C(), C(), D()
            bad.bad = True
            for _ in range(500):
                self.assertEqual(load(good), 1)
            for _ in range(misses):
                self.assertEqual(load(d), 2)
            with self.assertRaises(AttributeError) as cm:
                load(bad)
            return cm.exception.name, cm.exception.obj is bad

        # After 60..199 misses on D (unspecializable data descriptor), the site
        # unspecializes back to GetAttr.Generic; only the single backoff-expiry
        # boundary (89) re-specializes on `bad` itself, matching upstream.
        results = [trial(n) for n in range(60, 200)]
        names = [name for name, _ in results]
        obj_matches = [m for name, m in results if name == "x"]
        self.assertEqual(names.count("x"), 139, names)
        self.assertEqual(names.count(None), 1, names)
        self.assertTrue(all(obj_matches))

    def test_failed_respec_unspecializes_getattribute_and_preserves_ctx(self):
        class C:
            bad = False

            def __getattribute__(self, name):
                if object.__getattribute__(self, "bad"):
                    raise AttributeError("ga boom")
                return 1

        class Data:
            def __get__(self, o, t):
                return 2

            def __set__(self, o, v):
                pass

        class D:
            x = Data()

        def load(o):
            return o.x

        good, bad, d = C(), C(), D()
        bad.bad = True
        for _ in range(500):
            self.assertEqual(load(good), 1)
        for _ in range(120):
            self.assertEqual(load(d), 2)
        with self.assertRaises(AttributeError) as cm:
            load(bad)
        self.assertEqual(cm.exception.name, "x")
        self.assertIs(cm.exception.obj, bad)


class TestMethodcallerNonStrKwargs(unittest.TestCase):
    """Opus Bug 3: methodcaller large/tp_call non-str kwargs parity."""

    def test_large_and_small_nonstr_kwargs_parity(self):
        def f(**kw):
            return kw

        ns = types.SimpleNamespace(D=dict, f=f)
        big = {i: i for i in range(8)}
        small = {0: 0}

        # >= 8 total args (method name + kwargs): uses tp_call -> PyObject_Call
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("D", **big)(ns)
        self.assertEqual(str(cm.exception), "keywords must be strings")

        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("f", **big)(ns)
        self.assertEqual(str(cm.exception), "keywords must be strings")

        # < 8 total args: vectorcall path matches upstream
        self.assertEqual(operator.methodcaller("D", **small)(ns), {0: 0})
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("f", **small)(ns)
        self.assertEqual(str(cm.exception), f"{f.__qualname__}() keywords must be strings")

        # Explicit __call__ always routes through tp_call -> PyObject_Call
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("D", **small).__call__(ns)
        self.assertEqual(str(cm.exception), "keywords must be strings")
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("f", **small).__call__(ns)
        self.assertEqual(str(cm.exception), "keywords must be strings")

    def test_boundary_pos_plus_kw_threshold(self):
        def f(*args, **kw):
            return (args, kw)

        ns = types.SimpleNamespace(D=dict, f=f)
        # 1 (name) + 6 (pos) + 1 (kw) = 8 -> >= _METHODCALLER_MAX_ARGS -> tp_call
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("f", 1, 2, 3, 4, 5, 6, **{0: 0})(ns)
        self.assertEqual(str(cm.exception), "keywords must be strings")

        # 1 (name) + 5 (pos) + 1 (kw) = 7 -> < _METHODCALLER_MAX_ARGS -> vectorcall
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("f", 1, 2, 3, 4, 5, **{0: 0})(ns)
        self.assertEqual(str(cm.exception), f"{f.__qualname__}() keywords must be strings")

    def test_typeerror_precedence_preserved(self):
        small = operator.methodcaller("foo")
        large = operator.methodcaller("foo", *range(10))

        with self.assertRaises(TypeError) as cm:
            small(x=1)
        self.assertEqual(str(cm.exception), "methodcaller expected 1 argument, got 0")

        with self.assertRaises(TypeError) as cm:
            small(1, 2, x=1)
        self.assertEqual(str(cm.exception), "methodcaller expected 1 argument, got 2")

        with self.assertRaises(TypeError) as cm:
            large(1, 2, x=1)
        self.assertEqual(str(cm.exception), "methodcaller() takes no keyword arguments")

        with self.assertRaises(TypeError) as cm:
            small.__call__(1, 2, x=1)
        self.assertEqual(str(cm.exception), "methodcaller() takes no keyword arguments")


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class TestPrelowerDefaultsContainerOOM(unittest.TestCase):
    """Neon BUG-02: prelower_process_item probes defaults & kwdefaults containers."""

    def test_weakref_callbacks_with_default_containers_under_oom(self):
        hits = [0]

        class Holder:
            def release(self):
                hits[0] += 1

        class Registry:
            @classmethod
            def cleanup(cls):
                hits[0] += 10

        mod = types.ModuleType("iter114_prelower_mod")

        def mod_finish():
            hits[0] += 100

        mod.finish = mod_finish

        class ProxyTarget:
            def done(self):
                hits[0] += 1000

        h = Holder()
        pt = ProxyTarget()
        proxy = weakref.proxy(pt)

        def cb_pos_default(r, _h=h, _m=mod):
            _h.release()
            _m.finish()

        def cb_kw_default(r, *, _reg=Registry, _p=proxy):
            _reg.cleanup()
            _p.done()

        class Target:
            pass

        t1 = Target()
        t2 = Target()
        r1 = weakref.ref(t1, cb_pos_default)
        r2 = weakref.ref(t2, cb_kw_default)

        _testcapi.set_nomemory(0, 80)
        try:
            del t1
            del t2
        finally:
            _testcapi.remove_mem_hooks()

        self.assertEqual(hits[0], 1111)
        self.assertIsNone(r1())
        self.assertIsNone(r2())

    def test_finalizer_del_with_default_container_under_oom(self):
        hits = [0]

        class Registry:
            @classmethod
            def cleanup(cls):
                hits[0] += 1

        class Resource:
            def __del__(self, *, _reg=Registry):
                _reg.cleanup()

        obj = Resource()
        _testcapi.set_nomemory(0, 80)
        try:
            del obj
        finally:
            _testcapi.remove_mem_hooks()

        self.assertEqual(hits[0], 1)

    def test_default_container_probing_does_not_invoke_eq(self):
        eq_calls = [0]

        class EqTrap:
            def __eq__(self, other):
                eq_calls[0] += 1
                return False

            def ping(self):
                return 1

        trap = EqTrap()

        def cb(r, _t=trap, *, _t2=trap):
            _t.ping()
            _t2.ping()

        class Target:
            pass

        t = Target()
        r = weakref.ref(t, cb)
        self.assertEqual(eq_calls[0], 0)
        del t
        gc.collect()
        self.assertIsNone(r())
        self.assertEqual(eq_calls[0], 0)


if __name__ == "__main__":
    unittest.main()
