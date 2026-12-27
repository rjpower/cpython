"""Regression tests for Track 113A Round-57 PyJIT fixes.

Covers:
1. Modules/_io/bufferedio.c & textio.c: NULL receiver guards on re-entrant
   detach()/reconfigure() before _PyValue_* calls (Opus Bug 2 + _io audit).
2. Python/register_ops/getattr.rop: py.GetAttr.Generic preserving
   AttributeError.name/.obj on warm polymorphic misses, module-only sites,
   and type-version invalidation (Opus Bug 4 = Neon BUG-02).
3. Python/specialize_attr.c: attr_specialize() rejecting metaclass custom
   tp_getattro and overriding descriptors (e.g. type.__name__) before probing
   the class object so cleared/untagged watched classes are not re-tagged
   (Opus Bug 6).
4. Python/ceval_call.c: eval_new_generator() binding arguments before checking
   the Python recursion limit so invalid calls raise TypeError at the recursion
   limit while valid calls still enforce recursion depth (Opus Bug 7).
5. Python/ir.c: _PyCode_PrelowerCallableGraph() not counting skipped
   PyFunctionObject globals against PRELOWER_MAX_CONTAINERS_PER_FUNC
   (Neon BUG-04) and probing heap-type/dict-bearing closure-cell instances
   (Neon BUG-05).
6. Modules/_operator.c: methodcaller TypeError precedence parity with upstream
   for both vectorcall (< _METHODCALLER_MAX_ARGS) and tp_call (>= 8 or
   __call__) paths (Opus Bug 8 = Neon BUG-03).
7. Python/jit/method/passes/entry_adapters.c: external entry adapters guarding
   incoming MJDomInitSet immutable-field facts on loop headers and fast-call
   returns (Opus Wave 8 hardening).
"""

import io
import operator
import sys
import types
import unittest
import weakref

try:
    import _testcapi
except ImportError:
    _testcapi = None


class TestIONullReceiverGuards(unittest.TestCase):
    """Opus Bug 2 + _io audit: re-entrant detach/reconfigure must not NULL-deref."""

    def test_buffered_raw_seek_reentrant_detach(self):
        b = io.BufferedReader(io.BytesIO(b"abcdef"))

        class Evil:
            def __index__(self):
                b.detach()
                return 0

        with self.assertRaises(SystemError) as cm:
            b.seek(Evil(), 2)
        self.assertIn("null argument to internal routine", str(cm.exception))

    def test_buffered_writer_seek_reentrant_detach(self):
        b = io.BufferedWriter(io.BytesIO())
        b.write(b"hello")

        class Evil:
            def __index__(self):
                b.detach()
                return 0

        with self.assertRaises(SystemError) as cm:
            b.seek(Evil(), 0)
        self.assertIn("null argument to internal routine", str(cm.exception))

    def test_buffered_random_seek_reentrant_detach(self):
        b = io.BufferedRandom(io.BytesIO(b"abcdef"))

        class Evil:
            def __index__(self):
                b.detach()
                return 1

        with self.assertRaises(SystemError) as cm:
            b.seek(Evil(), 0)
        self.assertIn("null argument to internal routine", str(cm.exception))

    def test_textio_fix_encoder_state_reentrant_clear(self):
        tw = None
        triggered = [False]

        class ReadOnlyBuf(io.BytesIO):
            def writable(self):
                return False

        class EvilBuf(io.BytesIO):
            def tell(self):
                if tw is not None and not triggered[0]:
                    triggered[0] = True
                    # Re-entering __init__ with a read-only buffer clears
                    # self->encoder = NULL before setstate(0) runs.
                    tw.__init__(ReadOnlyBuf(b"xyz"), encoding="utf-8")
                return 5

        tw = io.TextIOWrapper.__new__(io.TextIOWrapper)
        with self.assertRaises(SystemError) as cm:
            tw.__init__(EvilBuf(b"abcdef"), encoding="utf-8")
        self.assertIn("null argument to internal routine", str(cm.exception))


class TestGetAttrGenericWarmMissAttrContext(unittest.TestCase):
    """Opus Bug 4 = Neon BUG-02: warm GetAttr misses preserve AttributeError .name/.obj."""

    def test_warm_instance_miss_to_property_and_getattribute(self):
        class A:
            def __init__(self):
                self.x = 123

        class B:
            @property
            def x(self):
                raise AttributeError("from B prop")

        class C:
            def __getattribute__(self, name):
                raise AttributeError("from C getattribute")

        def get_x(o):
            return o.x

        a = A()
        for _ in range(1000):
            self.assertEqual(get_x(a), 123)

        b = B()
        with self.assertRaises(AttributeError) as cm_b:
            get_x(b)
        self.assertEqual(cm_b.exception.name, "x")
        self.assertIs(cm_b.exception.obj, b)

        c = C()
        with self.assertRaises(AttributeError) as cm_c:
            get_x(c)
        self.assertEqual(cm_c.exception.name, "x")
        self.assertIs(cm_c.exception.obj, c)

    def test_warm_module_site_miss_to_untagged_property_class(self):
        mod = types.ModuleType("m_iter113")
        mod.x = 42

        class Fresh:
            @property
            def x(self):
                raise AttributeError("fresh prop")

        def get_x(o):
            return o.x

        for _ in range(500):
            self.assertEqual(get_x(mod), 42)

        f = Fresh()
        with self.assertRaises(AttributeError) as cm:
            get_x(f)
        self.assertEqual(cm.exception.name, "x")
        self.assertIs(cm.exception.obj, f)

    def test_type_version_invalidation_preserves_attr_context(self):
        class Dyn:
            def __init__(self):
                self.x = 1

        def get_x(o):
            return o.x

        d = Dyn()
        for _ in range(500):
            self.assertEqual(get_x(d), 1)

        # Mutate Dyn to replace instance attr with a failing @property
        def failing_prop(self):
            raise AttributeError("after mutation")

        Dyn.x = property(failing_prop)
        with self.assertRaises(AttributeError) as cm:
            get_x(d)
        self.assertEqual(cm.exception.name, "x")
        self.assertIs(cm.exception.obj, d)

    def test_warm_monomorphic_property_still_works(self):
        class Good:
            @property
            def val(self):
                return 99

        def get_val(o):
            return o.val

        g = Good()
        for _ in range(1000):
            self.assertEqual(get_val(g), 99)


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class TestSpecializeClassMetaclassDescriptorNoRetag(unittest.TestCase):
    """Opus Bug 6: metaclass data descriptor must not re-tag watched class."""

    def test_type_dunder_name_does_not_retag_watched_class(self):
        def warm(k):
            for _ in range(20000):
                _ = k.__name__

        class C:
            pass

        wid = _testcapi.add_type_watcher(0)
        try:
            _testcapi.watch_type(wid, C)
            C.a = 1
            v0 = _testcapi.type_get_version(C)
            self.assertEqual(v0, 0)
            warm(C)
            v1 = _testcapi.type_get_version(C)
            self.assertEqual(v1, 0)
            C.b = 2
            events = _testcapi.get_type_modified_events()
            self.assertEqual(len(events), 1)
        finally:
            _testcapi.clear_type_watcher(wid)

    def test_custom_metaclass_getattribute_does_not_retag_watched_class(self):
        class Meta(type):
            def __getattribute__(cls, name):
                if name == "special":
                    return 7
                return super().__getattribute__(name)

        class D(metaclass=Meta):
            pass

        def warm(k):
            for _ in range(20000):
                _ = k.special

        wid = _testcapi.add_type_watcher(0)
        try:
            _testcapi.watch_type(wid, D)
            D.a = 1
            self.assertEqual(_testcapi.type_get_version(D), 0)
            warm(D)
            self.assertEqual(_testcapi.type_get_version(D), 0)
            D.b = 2
            events = _testcapi.get_type_modified_events()
            self.assertEqual(len(events), 1)
        finally:
            _testcapi.clear_type_watcher(wid)


class TestGeneratorRecursionArgOrder(unittest.TestCase):
    """Opus Bug 7: invalid generator/coro/agen call at recursion limit raises TypeError."""

    def test_invalid_args_at_recursion_limit_raise_typeerror(self):
        def plain(x):
            return x

        def gen(x):
            yield x

        async def coro(x):
            return x

        async def agen(x):
            yield x

        for fn in (plain, gen, coro, agen):
            with self.subTest(fn=fn.__name__):
                result = []

                def recurse():
                    try:
                        recurse()
                    except RecursionError:
                        if not result:
                            try:
                                fn()
                            except Exception as e:
                                result.append(type(e))

                recurse()
                self.assertEqual(result, [TypeError])

    def test_valid_generator_call_still_enforces_recursion_limit(self):
        old_limit = sys.getrecursionlimit()
        sys.setrecursionlimit(200)
        try:
            def g(x):
                yield x

            def a(n):
                return a(n - 1) if n else g(1)

            def b(n):
                return b(n - 1) if n else 1

            for _ in range(500):
                a(1)
                b(1)

            def deepest(fn):
                n = 0
                while True:
                    try:
                        fn(n)
                    except RecursionError:
                        return n
                    n += 1

            self.assertEqual(deepest(b) - deepest(a), 1)
        finally:
            sys.setrecursionlimit(old_limit)


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class TestPrelowerCallableGraphOOM(unittest.TestCase):
    """Neon BUG-04 & BUG-05: pre-lowering globals quota & closure instances."""

    def test_global_functions_do_not_starve_container_quota(self):
        ns = {}
        for i in range(40):
            exec(f"def gf_{i}(): return {i}", ns)

        hits = [0]
        ns["hits"] = hits

        class Registry:
            @staticmethod
            def release():
                hits[0] += 1

        ns["Registry"] = Registry

        src = ["def on_dead(ref):"]
        for i in range(40):
            src.append(f"    if False: gf_{i}()")
        src.append("    Registry.release()")
        exec("\n".join(src), ns)

        class Target:
            pass

        t = Target()
        wr = weakref.ref(t, ns["on_dead"])
        _testcapi.set_nomemory(0, 100)
        try:
            del t
        finally:
            _testcapi.remove_mem_hooks()
        del wr
        self.assertEqual(hits[0], 1)

    def test_closure_heap_instance_method_prelowered_under_oom(self):
        hits = [0]

        class Holder:
            def release(self):
                hits[0] += 1

        class SubHolder(Holder):
            def release(self):
                hits[0] += 2

        h = SubHolder()

        def make_cb(obj):
            def inner(r):
                obj.release()
            return inner

        cb = make_cb(h)

        class Target:
            pass

        t = Target()
        ref = weakref.ref(t, cb)
        _testcapi.set_nomemory(0, 80)
        try:
            del t
        finally:
            _testcapi.remove_mem_hooks()
        del ref
        self.assertEqual(hits[0], 2)

    def test_closure_instance_dict_callable_prelowered_under_oom(self):
        hits = [0]

        class Box:
            pass

        ns = {"hits": hits}
        exec("def cleanup():\n    hits[0] += 3\n", ns)
        box = Box()
        box.cleanup = ns["cleanup"]

        def make_cb(b):
            def inner(r):
                b.cleanup()
            return inner

        cb = make_cb(box)

        class Target:
            pass

        t = Target()
        ref = weakref.ref(t, cb)
        _testcapi.set_nomemory(0, 80)
        try:
            del t
        finally:
            _testcapi.remove_mem_hooks()
        del ref
        self.assertEqual(hits[0], 3)

    def test_closure_instance_probe_zero_eq_callbacks(self):
        eq_calls = [0]

        class NoEq:
            def __eq__(self, other):
                eq_calls[0] += 1
                return False

            def release(self):
                pass

        obj = NoEq()

        def make_cb(x):
            def inner(r):
                x.release()
            return inner

        class Target:
            pass

        t = Target()
        ref = weakref.ref(t, make_cb(obj))
        self.assertEqual(eq_calls[0], 0)
        del t, ref


class TestMethodcallerUpstreamErrorPrecedence(unittest.TestCase):
    """Opus Bug 8 = Neon BUG-03: methodcaller vectorcall vs tp_call error order."""

    def _msg(self, call):
        with self.assertRaises(TypeError) as cm:
            call()
        return str(cm.exception)

    def test_small_vectorcall_vs_tp_call_precedence(self):
        mc = operator.methodcaller("upper")
        # Vectorcall path (1 + 0 < 8): positional check before keyword check
        self.assertEqual(
            self._msg(lambda: mc(x=1)),
            "methodcaller expected 1 argument, got 0",
        )
        self.assertEqual(
            self._msg(lambda: mc("a", "b", x=1)),
            "methodcaller expected 1 argument, got 2",
        )
        self.assertEqual(
            self._msg(lambda: mc("a", x=1)),
            "methodcaller() takes no keyword arguments",
        )
        # Explicit __call__ (tp_call): keyword check before positional check
        self.assertEqual(
            self._msg(lambda: mc.__call__(x=1)),
            "methodcaller() takes no keyword arguments",
        )
        self.assertEqual(
            self._msg(lambda: mc.__call__("a", "b", x=1)),
            "methodcaller() takes no keyword arguments",
        )

    def test_max_args_boundary_and_kwargs_sizing(self):
        # 1 + 6 = 7 < 8 -> vectorcall
        mc_vec = operator.methodcaller("f", 1, 2, 3, 4, 5, 6)
        self.assertEqual(
            self._msg(lambda: mc_vec(x=1)),
            "methodcaller expected 1 argument, got 0",
        )
        self.assertEqual(
            self._msg(lambda: mc_vec(1, 2, x=1)),
            "methodcaller expected 1 argument, got 2",
        )

        # 1 + 7 = 8 >= 8 -> tp_call
        mc_tp = operator.methodcaller("f", 1, 2, 3, 4, 5, 6, 7)
        self.assertEqual(
            self._msg(lambda: mc_tp(x=1)),
            "methodcaller() takes no keyword arguments",
        )
        self.assertEqual(
            self._msg(lambda: mc_tp(1, 2, x=1)),
            "methodcaller() takes no keyword arguments",
        )

        # Bound kwargs count toward _METHODCALLER_MAX_ARGS:
        # 1 + 3 + 3 = 7 < 8 -> vectorcall
        mc_kw_vec = operator.methodcaller("f", 1, 2, 3, a=1, b=2, c=3)
        self.assertEqual(
            self._msg(lambda: mc_kw_vec(x=1)),
            "methodcaller expected 1 argument, got 0",
        )
        # 1 + 3 + 4 = 8 >= 8 -> tp_call
        mc_kw_tp = operator.methodcaller("f", 1, 2, 3, a=1, b=2, c=3, d=4)
        self.assertEqual(
            self._msg(lambda: mc_kw_tp(x=1)),
            "methodcaller() takes no keyword arguments",
        )

        # Large methodcaller still invokes methods properly
        class Recv:
            def f(self, *a, **k):
                return (a, k)

        self.assertEqual(mc_tp(Recv()), ((1, 2, 3, 4, 5, 6, 7), {}))
        self.assertEqual(
            mc_kw_tp(Recv()),
            ((1, 2, 3), {"a": 1, "b": 2, "c": 3, "d": 4}),
        )


class TestMethodJitEntryAdapterInitFacts(unittest.TestCase):
    """Opus Wave 8: external entry adapters preserve/guard MJDomInitSet facts."""

    def test_loop_header_init_facts_across_reentries(self):
        # Exercises tuple length / unicode flags immutable-field facts flowing
        # into a hot loop header and across polymorphic cold/OSR entries.
        def scan(seq, n):
            total = 0
            if len(seq) >= 3:
                for i in range(n):
                    total += seq[0] + seq[1] + seq[2] + (i & 1)
            else:
                for i in range(n):
                    total += len(seq) + i
            return total

        t3 = (1, 2, 3)
        t2 = (10, 20)
        for _ in range(300):
            self.assertEqual(scan(t3, 40), 40 * 6 + 20)
        for _ in range(50):
            self.assertEqual(scan(t2, 10), 10 * 2 + 45)
        self.assertEqual(scan((4, 5, 6, 7), 20), 20 * 15 + 10)

    def test_fast_call_return_with_string_init_facts(self):
        def helper(k):
            return k + 1

        def work(s, n):
            acc = 0
            if len(s) >= 2:
                for i in range(n):
                    acc += helper(ord(s[0]) + ord(s[1]))
            return acc

        for _ in range(200):
            self.assertEqual(work("ab", 20), 20 * (ord("a") + ord("b") + 1))
        self.assertEqual(work("\u03b1\u03b2", 20), 20 * (ord("\u03b1") + ord("\u03b2") + 1))


if __name__ == "__main__":
    unittest.main()
