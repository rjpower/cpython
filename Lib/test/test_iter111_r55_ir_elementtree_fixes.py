"""Regression tests for Iter 111 Track 111A (Round-55 _PyCode_PrelowerCallableGraph
UAF/completeness, _elementtree XMLParser re-init OOM, and Method JIT hardening).

Covers:
1. Python/ir.c (_PyCode_PrelowerCallableGraph):
   - Strictly non-re-entrant, zero-Python-callback exact-str dict lookup (both
     unicode and general tables): non-string keys with colliding __hash__ and
     hostile __eq__ never execute during weakref.ref(), __del__ assignment, or
     weakref.finalize(), preventing UAF and spurious callbacks while still
     discovering real string keys in the same hash bucket.
   - Complete callable graph pre-lowering under OOM (_testcapi.set_nomemory):
     * Inherited template-method MRO overrides (Base.__del__ -> Base.close -> Sub._impl)
     * Bound methods & bound classmethods as weakref callbacks calling self/cls helpers
     * classmethod, staticmethod, property wrappers
     * functools.partial (func, args, keywords, nested) as __del__ and weakref callback
     * Callable instances (__call__, instance __dict__, __slots__)
     * Custom descriptors (__get__ returning a stored callable)
     * Keyword-only default helpers (func.__kwdefaults__)
     * Deep helper call chains (> 4, up to 16) and cyclic callable graphs
     * weakref.finalize(obj, func, *args, **kwargs) via _weakref._prelower
2. Modules/_elementtree.c (XMLParser.__init__ / makeuniversal):
   - Re-init OOM allocates all resources before committing to self, so
     self->names is never left NULL while self->parser/self->target stay live;
     makeuniversal also guards self->names == NULL cleanly.
3. Python/jit/method/ hardening:
   - passes/mask_fusion.c: cross-block mask fusion respects same-block And masks,
     same-block slot reloads, and FastDrainAfter.
   - lower/viter.c: adjacent-zip and slice prologue snapshot errors raise with
     generic raise ingress (entry=0) at prologue_w.
"""

import functools
import gc
import sys
import unittest
import weakref
import xml.etree.ElementTree as ET

try:
    import _testcapi
except ImportError:
    _testcapi = None


def _drop_list_under_oom(objs, start=0, stop=1000):
    # Refill small tuple/dict freelists that earlier OOM tests may have drained,
    # so slot_tp_call / finalize.__call__ match fresh-process OOM behavior.
    # Use dynamically constructed containers (not co_consts literals).
    _warm = [dict() for _ in range(4)] + [tuple([i]) for i in range(4)] + [tuple([i, i]) for i in range(4)]
    del _warm
    errs = []
    old_hook = sys.unraisablehook

    def hook(args):
        errs.append(args.exc_type.__name__ if args.exc_type else None)

    sys.unraisablehook = hook
    try:
        _testcapi.set_nomemory(start, stop)
        try:
            objs.clear()
        except MemoryError:
            pass
        finally:
            _testcapi.remove_mem_hooks()
    finally:
        _testcapi.remove_mem_hooks()
        sys.unraisablehook = old_hook
    return errs


class PrelowerZeroCallbackTests(unittest.TestCase):
    def test_weakref_prelower_never_calls_eq_or_uafs(self):
        # Round-55 Opus Bug 2 (bug3_prelower_eq_uaf.py)
        ns = {}
        exec("def cb(r):\n helper\n" + "".join(f" n{i}\n" for i in range(40)), ns)

        called = []

        class EvilKey:
            def __hash__(self):
                return hash("helper")

            def __eq__(self, other):
                called.append(other)
                ns["cb"].__code__ = (lambda r: None).__code__
                _junk = [tuple(range(42)) for _ in range(50)]
                return False

        ns[EvilKey()] = None

        class Obj:
            pass

        o = Obj()
        r = weakref.ref(o, ns["cb"])
        self.assertEqual(called, [])
        del r, o

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_general_dict_colliding_key_still_prelowers_real_str_helper(self):
        # Even when a non-string key collides in hash with "helper", exact-str
        # probing must skip EvilKey without calling __eq__ and still pre-lower
        # the real "helper" function in the same dict.
        eq_count = [0]
        ran = [0]

        class EvilKey:
            def __hash__(self):
                return hash("helper")

            def __eq__(self, other):
                eq_count[0] += 1
                return False

        ns = {"ran": ran}
        ns[EvilKey()] = None
        exec(
            "def helper():\n"
            "    ran[0] = 1\n"
            "def cb(r):\n"
            "    helper()\n",
            ns,
        )
        # Clear any __eq__ calls triggered by exec() itself inserting "helper".
        eq_count[0] = 0

        class Target:
            pass

        objs = [Target()]
        r = weakref.ref(objs[0], ns["cb"])
        # Zero __eq__ invocations during weakref.ref() pre-lowering.
        self.assertEqual(eq_count[0], 0)

        errs = _drop_list_under_oom(objs)
        self.assertEqual(ran[0], 1, f"helper failed under OOM: errs={errs}")
        del r

    def test_finalize_prelower_never_calls_eq(self):
        called = []

        class EvilKey:
            def __hash__(self):
                return hash("helper")

            def __eq__(self, other):
                called.append(other)
                return False

        ns = {}
        ns[EvilKey()] = None
        exec("def cb():\n helper\n", ns)

        class Target:
            pass

        t = Target()
        fin = weakref.finalize(t, ns["cb"])
        self.assertEqual(called, [])
        fin.detach()
        del t


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class PrelowerCallableGraphOomTests(unittest.TestCase):
    def _run_oom_case(self, setup_fn):
        flag = [0]
        objs = [setup_fn(flag)]
        errs = _drop_list_under_oom(objs)
        return flag[0], errs

    def test_kwdefaults_partial_callable_and_finalize(self):
        # Round-55 Opus Bug 7 (bug2_prelower_oom_gaps.py)
        res = [0, 0, 0, 0]

        def helper_kw():
            res[0] = 1

        def del_kw(self, *, fn=helper_kw):
            fn()

        class ObjKw:
            __del__ = del_kw

        def cb_partial(x, ref):
            res[1] = x

        class CallableCb:
            def __call__(self, ref):
                res[2] = 1

        def fin_fn():
            res[3] = 1

        class Target:
            pass

        objs = [ObjKw(), Target(), Target(), Target()]
        r1 = weakref.ref(objs[1], functools.partial(cb_partial, 1))
        r2 = weakref.ref(objs[2], CallableCb())
        f3 = weakref.finalize(objs[3], fin_fn)

        errs = _drop_list_under_oom(objs)
        self.assertEqual(res, [1, 1, 1, 1], f"res={res}, errs={errs}")
        del r1, r2, f3

    def test_finalize_callable_args(self):
        res = [0]

        def arg_fn():
            res[0] = 1

        def runner(a):
            a()

        class Target:
            pass

        objs = [Target()]
        f = weakref.finalize(objs[0], runner, arg_fn)

        errs = _drop_list_under_oom(objs)
        self.assertEqual(res, [1], f"res={res}, errs={errs}")
        del f

    def test_inherited_mro_template_method_override(self):
        # Round-55 Opus Bug 7b (bug2b_prelower_inherited_mro_oom.py)
        ran = [0]

        class Base:
            def __del__(self):
                self.close()

            def close(self):
                self._impl()

        class Sub(Base):
            def _impl(self):
                ran[0] = 1

        objs = [Sub()]
        errs = _drop_list_under_oom(objs)
        self.assertEqual(ran[0], 1, f"Sub._impl failed under OOM: errs={errs}")

    def test_classmethod_and_staticmethod_del(self):
        def setup_cm(flag):
            def cm_del(cls):
                flag[0] = 1

            class C:
                __del__ = classmethod(cm_del)

            return C()

        def setup_sm(flag):
            def sm_del():
                flag[0] = 1

            class C:
                __del__ = staticmethod(sm_del)

            return C()

        v1, e1 = self._run_oom_case(setup_cm)
        v2, e2 = self._run_oom_case(setup_sm)
        self.assertEqual(v1, 1, f"classmethod __del__ failed: {e1}")
        self.assertEqual(v2, 1, f"staticmethod __del__ failed: {e2}")

    def test_partial_del_and_nested_partial_args(self):
        def setup_p(flag):
            def inner(f):
                f[0] = 1

            def p_del(cb, f, inst):
                cb(f)

            class C:
                __del__ = functools.partial(p_del, inner, flag)

            return C()

        v, errs = self._run_oom_case(setup_p)
        self.assertEqual(v, 1, f"partial __del__ failed: {errs}")

    def test_weakref_bound_method_and_bound_classmethod_helpers(self):
        refs = []

        def setup_bound(flag):
            class Target:
                pass

            class Watcher:
                def helper(self):
                    flag[0] = 1

                def on_dead(self, ref):
                    self.helper()

            w = Watcher()
            obj = Target()
            refs.append(weakref.ref(obj, w.on_dead))
            return obj

        def setup_bound_cm(flag):
            class Target:
                pass

            class Watcher:
                @classmethod
                def helper(cls):
                    flag[0] = 1

                @classmethod
                def on_dead(cls, ref):
                    cls.helper()

            obj = Target()
            refs.append(weakref.ref(obj, Watcher.on_dead))
            return obj

        v1, e1 = self._run_oom_case(setup_bound)
        v2, e2 = self._run_oom_case(setup_bound_cm)
        self.assertEqual(v1, 1, f"bound method weakref helper failed: {e1}")
        self.assertEqual(v2, 1, f"bound classmethod weakref helper failed: {e2}")
        refs.clear()

    def test_custom_descriptor_and_property_del(self):
        def setup_descr_dict(flag):
            def real_del():
                flag[0] = 1

            class Descr:
                def __init__(self, fn):
                    self.fn = fn

                def __get__(self, inst, owner=None):
                    return self.fn

            class C:
                __del__ = Descr(real_del)

            return C()

        def setup_descr_slots(flag):
            def real_del():
                flag[0] = 1

            class SlottedDescr:
                __slots__ = ("fn",)

                def __init__(self, fn):
                    self.fn = fn

                def __get__(self, inst, owner=None):
                    return self.fn

            class C:
                __del__ = SlottedDescr(real_del)

            return C()

        def setup_prop(flag):
            class C:
                @property
                def cleanup(self):
                    flag[0] = 1
                    return None

                def __del__(self):
                    _ = self.cleanup

            return C()

        v1, e1 = self._run_oom_case(setup_descr_dict)
        v2, e2 = self._run_oom_case(setup_descr_slots)
        v3, e3 = self._run_oom_case(setup_prop)
        self.assertEqual(v1, 1, f"descriptor __del__ failed: {e1}")
        self.assertEqual(v2, 1, f"slotted descriptor __del__ failed: {e2}")
        self.assertEqual(v3, 1, f"property in __del__ failed: {e3}")

    def test_deep_helper_chain_and_cyclic_graph(self):
        def setup_depth10(flag):
            def d10(): flag[0] = 1
            def d9(): d10()
            def d8(): d9()
            def d7(): d8()
            def d6(): d7()
            def d5(): d6()
            def d4(): d5()
            def d3(): d4()
            def d2(): d3()
            def d1(): d2()

            class C:
                def __del__(self):
                    d1()

            return C()

        v, errs = self._run_oom_case(setup_depth10)
        self.assertEqual(v, 1, f"depth-10 helper chain failed: {errs}")

        # Cyclic callable instance must not infinite-loop during prelower
        class CycleCb:
            def __call__(self, ref):
                pass

        c = CycleCb()
        c.self_ref = c

        class Target:
            pass

        t = Target()
        r = weakref.ref(t, c)
        del r, t, c


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class ElementTreeXmlParserOomTests(unittest.TestCase):
    def test_xmlparser_reinit_oom_no_segv(self):
        # Round-55 Opus Bug 3 (bug7_elementtree_xmlparser_oom_segv.py)
        hits = 0
        for n in range(80):
            p = ET.XMLParser()
            p.feed("<root>")
            failed = False
            _testcapi.set_nomemory(n, n + 1)
            try:
                p.__init__()
            except MemoryError:
                failed = True
            finally:
                _testcapi.remove_mem_hooks()
            if failed:
                hits += 1
                # Previous parser remains intact and valid (no NULL self->names SEGV)
                p.feed("<child a='1'/>")
                p.feed("</root>")
                root = p.close()
                self.assertEqual(root.tag, "root")
        self.assertGreater(hits, 0)

    def test_xmlparser_first_init_oom_clean_error(self):
        hits = 0
        for n in range(40):
            p = ET.XMLParser.__new__(ET.XMLParser)
            failed = False
            _testcapi.set_nomemory(n, n + 1)
            try:
                p.__init__()
            except MemoryError:
                failed = True
            finally:
                _testcapi.remove_mem_hooks()
            if failed:
                hits += 1
                with self.assertRaises(ValueError):
                    p.feed("<root/>")
        self.assertGreater(hits, 0)

    def test_xmlparser_reinit_bad_target_preserves_state(self):
        class BoomTarget:
            @property
            def start(self):
                raise RuntimeError("boom")

        p = ET.XMLParser()
        p.feed("<root>")
        with self.assertRaisesRegex(RuntimeError, "boom"):
            p.__init__(target=BoomTarget())
        p.feed("<ok/></root>")
        root = p.close()
        self.assertEqual(root.tag, "root")
        self.assertEqual(len(root), 1)
        self.assertEqual(root[0].tag, "ok")


class MethodJitHardeningTests(unittest.TestCase):
    def test_mask_fusion_distinct_masks_and_overflow(self):
        def f1(a, b):
            p = a * b
            q = p & 0xFFFF00
            p = p & 0xFF
            return q + p

        def f2(a, b):
            p = a * b
            q = p & 0xFFFF00
            r = (p & 0xFF) + q
            return r

        def f3(a, b, flag):
            p = a * b
            if flag:
                q = p & 0xFFFF00
                return q + (p & 0xFF)
            return p & 0xFF

        for i in range(4000):
            # Include large inputs whose product exceeds 51-bit inline int
            a = (1 << 30) + 0x12345 + (i & 7)
            b = (1 << 25) + 0x6789
            want = (a * b) & 0xFFFFFF
            self.assertEqual(f1(a, b), want)
            self.assertEqual(f2(a, b), want)
            self.assertEqual(f3(a, b, 1), want)
            self.assertEqual(f3(a, b, 0), (a * b) & 0xFF)

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_viter_slice_and_adj_zip_prologue_oom(self):
        def slice_loop(a):
            n = 0
            try:
                for x in a[1:500]:
                    n += x
            except MemoryError:
                return "oom"
            return n

        def adj_loop(a):
            n = 0
            try:
                for p, q in zip(a[:-1], a[1:]):
                    n += q - p
            except MemoryError:
                return "oom"
            return n

        a = list(range(1000))
        for fn in (slice_loop, adj_loop):
            want = None
            for _ in range(500):
                want = fn(a)
            saw_oom = False
            for k in range(40):
                _testcapi.set_nomemory(k, k + 1)
                try:
                    got = fn(a)
                except MemoryError:
                    got = "oom"
                finally:
                    _testcapi.remove_mem_hooks()
                if got == "oom":
                    saw_oom = True
                self.assertIn(got, (want, "oom"))
            self.assertTrue(saw_oom, f"{fn.__name__} never hit OOM")


if __name__ == "__main__":
    unittest.main()
