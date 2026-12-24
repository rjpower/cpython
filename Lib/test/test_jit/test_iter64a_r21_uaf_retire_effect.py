"""Iter 64A regression & contract tests for Round-21 CRITICAL/HIGH bugs:

1. CRITICAL UAF — Slot formatters caching borrowed PyTypeObject *tp across
   dunder calls (Opus R21-01 + ternary_op sibling):
   - _PyValue_Index, _PyValue_Long, _PyValue_Float, ternary_op (Objects/abstract.c),
     _PyValue_AsDouble (Objects/floatobject.c), and _PyValue_Repr / value_str_slow
     (Objects/object.c) reload the live type after calling user dunders instead
     of formatting stale/freed PyTypeObject* pointers.
   - check_value_slot_result() in Objects/abstract.c also takes PyValueBorrow
     and reloads PyValue_TYPE() after the slot call.

2. CRITICAL Silent Corruption — Draining `effects(releases)` in rop_jit_ops.py
   (Opus R21-02):
   - written_fields() maps any draining `effects(releases)` (without `nodrain`)
     to ALL_FIELDS (giving _PyJIT_HEAP_CONTAINERS | _PyJIT_HEAP_SHAPES |
     _PyJIT_HEAP_PYTHON, Frame.flags, Frame.slots, and raw-mem clobber),
     op_effect_aspects() sets WRITES_FRAME_SLOTS for Reentry.DRAINS, and
     check_coverage() enforces this invariant at generation time.
   - Trace-JIT ref_pinned_in_caller() also invalidates across REENTRY_DRAINS.

3. Observer-Transparency & Coroutine/Generator Frame Teardown
   (Opus R21-07 == Neon R21-04):
   - _PyFrame_ClearSlot() drains per slot via _PyValue_XCloseDraining(), while
     _PyFrame_ClearSlotNoDrain() / _PyFrame_ClearSlotsNoDrain() keep tp_dealloc
     and GC tp_clear strictly non-draining.
   - _PyFrame_ClearExceptCode() and _PyFrame_ClearGenerator() clear f_funcobj
     before calling _PyObject_XDecRefDraining() on live frames/generators.
   - own.RetireFrame declares draining `effects(allocates(absorbed), releases)`.
"""

import gc
import math
import operator
import sys
import textwrap
import unittest
import warnings
import weakref

from test.test_jit._support import AVAILABLE, run


ALL_MODES = (
    ("jit=on", {"PYTHON_TRACE": "off"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "on"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
    ("jit=always", {"PYTHON_TRACE": "always"}),
    ("jit=always", {"PYTHON_TRACE": "deopt"}),
    ("jit=off", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=on", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=always", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
)


def _check_all_modes(testcase, source, expected=None, modes=ALL_MODES):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    if expected is not None:
        testcase.assertEqual(base, expected)
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


class TestR21SlotStaleTypeReload(unittest.TestCase):
    """Fix 1 (Opus R21-01): reload live type after dunder calls in slot formatters."""

    def test_slot_formatters_class_reassignment_in_process(self):
        class Stable:
            pass

        class MyInt(int):
            pass

        class MyFloat(float):
            pass

        def mk(dunder, ret):
            def m(self, *a):
                self.__class__ = Stable
                gc.collect()
                return ret
            return type("Eph", (), {dunder: m})

        stable_qn = f"{Stable.__module__}.{Stable.__qualname__}"
        bad_cases = [
            ("__index__", (), operator.index, f"{stable_qn}.__index__() must return an int, not tuple"),
            ("__int__", (), int, f"{stable_qn}.__int__() must return an int, not tuple"),
            ("__float__", (), float, f"{stable_qn}.__float__() must return a float, not tuple"),
            ("__float__", (), math.sqrt, f"{stable_qn}.__float__() must return a float, not tuple"),
            ("__repr__", (), repr, f"{stable_qn}.__repr__() must return a str, not tuple"),
            ("__str__", (), str, f"{stable_qn}.__str__() must return a str, not tuple"),
        ]
        for dunder, ret, fn, expected_msg in bad_cases:
            with self.subTest(dunder=dunder, fn=fn.__name__):
                o = mk(dunder, ret)()
                with self.assertRaises(TypeError) as cm:
                    fn(o)
                self.assertEqual(str(cm.exception), expected_msg)

        warn_cases = [
            ("__index__", MyInt(3), operator.index, 3, f"{stable_qn}.__index__()"),
            ("__int__", MyInt(4), int, 4, f"{stable_qn}.__int__()"),
            ("__float__", MyFloat(1.5), float, 1.5, f"{stable_qn}.__float__()"),
            ("__float__", MyFloat(4.0), math.sqrt, 2.0, f"{stable_qn}.__float__()"),
        ]
        for dunder, ret, fn, expected_val, prefix in warn_cases:
            with self.subTest(warn=dunder, fn=fn.__name__):
                o = mk(dunder, ret)()
                with warnings.catch_warnings(record=True) as caught:
                    warnings.simplefilter("always")
                    val = fn(o)
                self.assertEqual(val, expected_val)
                self.assertEqual(len(caught), 1)
                self.assertIs(caught[0].category, DeprecationWarning)
                self.assertTrue(str(caught[0].message).startswith(prefix),
                                msg=str(caught[0].message))

    def test_ternary_pow_class_reassignment_not_implemented(self):
        class Stable:
            pass

        def mk_pow():
            def m(self, other, mod=None):
                self.__class__ = Stable
                gc.collect()
                return NotImplemented
            return type("EphPow", (), {"__pow__": m})

        a = mk_pow()()
        with self.assertRaises(TypeError) as cm2:
            pow(a, 2)
        self.assertIn("'Stable'", str(cm2.exception))
        self.assertNotIn("EphPow", str(cm2.exception))

        b = mk_pow()()
        with self.assertRaises(TypeError) as cm3:
            pow(b, 2, 5)
        self.assertIn("'Stable'", str(cm3.exception))
        self.assertNotIn("EphPow", str(cm3.exception))

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_slot_formatters_all_modes(self):
        source = textwrap.dedent("""
            import gc, math, operator, warnings
            warnings.simplefilter("always")
            warnings.showwarning = lambda m, c, *a: print("WARN", c.__name__, m)
            class Stable: pass
            class MyInt(int): pass
            class MyFloat(float): pass
            def mk(dunder, ret):
                def m(self, *a):
                    self.__class__ = Stable
                    gc.collect()
                    return ret
                return type("Eph", (), {dunder: m})
            for name, dunder, ret, fn in [
                ("index_bad", "__index__", (), operator.index),
                ("index_sub", "__index__", MyInt(3), operator.index),
                ("int_bad", "__int__", (), int),
                ("int_sub", "__int__", MyInt(4), int),
                ("float_bad", "__float__", (), float),
                ("float_sub", "__float__", MyFloat(1.5), float),
                ("asdouble_bad", "__float__", (), math.sqrt),
                ("asdouble_sub", "__float__", MyFloat(4.0), math.sqrt),
                ("repr_bad", "__repr__", (), repr),
                ("str_bad", "__str__", (), str),
            ]:
                o = mk(dunder, ret)()
                try:
                    r = fn(o)
                except Exception as e:
                    r = (type(e).__name__, str(e))
                print(name, r)
        """)
        _check_all_modes(self, source)


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR21RetireFixedEffectSoundness(unittest.TestCase):
    """Fix 2 (Opus R21-02): draining releases must clobber Frame.flags and heap."""

    def test_retire_fixed_disturbed_cse_all_modes(self):
        source = textwrap.dedent("""
            import sys
            cnt = [0, -1]
            class D:
                def __del__(self):
                    cnt[0] += 1
                    if cnt[0] == cnt[1]:
                        sys._getframe(1).f_locals["k"] = 1000
            def callee(i):
                a = D()
                return i
            def caller(n):
                k = 0
                for i in range(n):
                    callee(i)
                    k = k + 1
                return k
            for _ in range(4):
                print(caller(300))
            cnt[0] = 0
            cnt[1] = 200
            print(caller(300))
        """)
        _check_all_modes(self, source, expected="300\n300\n300\n300\n1101")

    def test_retire_fixed_flocals_multi_and_type_change_all_modes(self):
        source = textwrap.dedent("""
            import sys
            cnt = [0, -1]
            class D:
                def __del__(self):
                    cnt[0] += 1
                    if cnt[0] == cnt[1]:
                        f = sys._getframe(1)
                        f.f_locals["k"] = 5
                        f.f_locals["j"] = "x"
            def callee(i):
                a = D()
                return i
            def caller(n):
                t = 0
                k = 0
                j = 1
                for i in range(n):
                    t += callee(i)
                    t += k
                return t, k, j
            for _ in range(4):
                print(caller(300))
            cnt[0] = 0
            cnt[1] = 200
            print(caller(300))
        """)
        _check_all_modes(
            self,
            source,
            expected="(44850, 0, 1)\n(44850, 0, 1)\n(44850, 0, 1)\n(44850, 0, 1)\n(45355, 5, 'x')",
        )

    def test_retire_fixed_nested_inlining_flocals_all_modes(self):
        source = textwrap.dedent("""
            import sys
            cnt = [0, -1]
            class D:
                def __del__(self):
                    cnt[0] += 1
                    if cnt[0] == cnt[1]:
                        f = sys._getframe(1)
                        f.f_locals["m"] = 100
                        f.f_back.f_locals["k"] = 1000
            def inner(i):
                a = D()
                return i
            def mid(i):
                m = 0
                b = D()
                inner(i)
                return m + 1
            def caller(n):
                k = 0
                t = 0
                for i in range(n):
                    t += mid(i)
                    k = k + 1
                return t, k
            for _ in range(4):
                print(caller(300))
            cnt[0] = 0
            cnt[1] = 401
            print(caller(300))
        """)
        _check_all_modes(
            self,
            source,
            expected="(300, 300)\n(300, 300)\n(300, 300)\n(300, 300)\n(400, 1100)",
        )

    def test_retire_fixed_heap_cse_invalidation_all_modes(self):
        source = textwrap.dedent("""
            class C:
                v = 0
            class Obj:
                pass
            obj = Obj()
            obj.a = 0
            L = [0]
            G = 0
            class D:
                def __del__(self):
                    global G
                    G += 1
                    obj.a += 1
                    L[0] += 1
                    C.v += 1
            def callee(i):
                a = D()
                return i
            def caller(n):
                t = 0
                dg = da = dl = dc = 0
                for i in range(n):
                    g0 = G; a0 = obj.a; l0 = L[0]; c0 = C.v
                    t += callee(i)
                    dg += G - g0
                    da += obj.a - a0
                    dl += L[0] - l0
                    dc += C.v - c0
                return t, dg, da, dl, dc
            for _ in range(5):
                print(caller(300))
        """)
        row = "(44850, 300, 300, 300, 300)"
        _check_all_modes(self, source, expected="\n".join([row] * 5))


class TestR21ClearSlotObserverTransparency(unittest.TestCase):
    """Fix 3 (Opus R21-07 == Neon R21-04): draining _PyFrame_ClearSlot & f_funcobj."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_monitoring_settrace_gen_and_frame_clear_all_modes(self):
        source = textwrap.dedent("""
            import sys, weakref
            log = []
            class A: pass
            class B:
                def __init__(self, ref):
                    self.ref = ref
                def __del__(self):
                    log.append(self.ref() is not None)
            def f(la, lb):
                a = la.pop()
                b = lb.pop()
                return 1
            def probe(tag):
                log.clear()
                a = A(); r = weakref.ref(a); b = B(r)
                la, lb = [a], [b]; del a, b
                f(la, lb)
                return tag, list(log)

            r_before = probe("unmonitored")
            sys.monitoring.use_tool_id(3, "r21_obs")
            sys.monitoring.register_callback(3, sys.monitoring.events.PY_RETURN, lambda c, o, rv: None)
            sys.monitoring.set_events(3, sys.monitoring.events.PY_RETURN)
            try:
                r_monitored = probe("monitored")
            finally:
                sys.monitoring.set_events(3, 0)
                sys.monitoring.free_tool_id(3)

            sys.settrace(lambda frame, event, arg: None)
            try:
                r_traced = probe("settrace")
            finally:
                sys.settrace(None)

            def gen(la, lb):
                a = la.pop()
                b = lb.pop()
                yield 1
            log.clear()
            a = A(); r = weakref.ref(a); b = B(r)
            la, lb = [a], [b]; del a, b
            g = gen(la, lb)
            next(g)
            g.close()
            r_gen = ("gen_close", list(log))

            print(r_before, r_monitored, r_traced, r_gen)
        """)
        expected = (
            "('unmonitored', [True]) ('monitored', [True]) "
            "('settrace', [True]) ('gen_close', [True])"
        )
        _check_all_modes(self, source, expected=expected)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_sync_coro_clear_slot_all_modes(self):
        source = textwrap.dedent("""
            import weakref
            seen = []
            cur = [None]
            class O: pass
            class D:
                def __del__(self):
                    w = cur[0]
                    seen.append(w is not None and w() is not None)
            async def leaf_coro(a, b):
                return 5
            async def run_all(n):
                acc = 0
                for _ in range(30):
                    acc += await leaf_coro(1, 2)
                for _ in range(n):
                    o = O(); cur[0] = weakref.ref(o)
                    la, lb = [o], [D()]; del o
                    acc += await leaf_coro(la.pop(), lb.pop())
                return acc
            c = run_all(40)
            try:
                c.send(None)
            except StopIteration as e:
                print("sync_coro:", e.value, len(seen), sorted(set(seen)))
        """)
        _check_all_modes(self, source, expected="sync_coro: 350 40 [True]")

    def test_unawaited_coro_and_gc_frame_dealloc_safe(self):
        """Ensure gen_dealloc & frame_dealloc/tp_clear remain non-draining and safe."""
        finalized = []

        class Track:
            def __del__(self):
                finalized.append("del")

        async def unused(x):
            return x

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            for _ in range(20):
                c = unused(Track())
                del c
            gc.collect()
        self.assertEqual(len(finalized), 20)

        # Frame cycle collected by GC (exercises frame_tp_clear under gc.collecting)
        def make_cycle():
            x = Track()
            f = sys._getframe()
            x.f = f
            return weakref.ref(f)

        finalized.clear()
        wr = make_cycle()
        gc.collect()
        self.assertIsNone(wr())
        self.assertEqual(len(finalized), 1)


if __name__ == "__main__":
    unittest.main()
