"""Iter 65A regression & contract tests for Round-22 bugs:

1. CRITICAL UAF & Stale Type Cmp (Opus R22-01 & R22-03):
   - method_is_overloaded() in Objects/typeobject.c takes PyValueBorrow operands
     and re-reads PyValue_TYPE(left) after looking up the reflected dunder on
     right's type, preventing UAF when a metaclass descriptor swaps left.__class__
     and collects the old type.
   - SLOT1BINFULL_VALUE and 3-arg slot_nb_power_value compare live
     PyValue_TYPE(self) == PyValue_TYPE(other) after calling the left dunder.

2. Specialized BINARY_OP Fallback (Opus R22-04):
   - _PyNumber_PyMethodAdmits / _PyNumber_BinaryAfterFirst in Objects/abstract.c
     only dispatch a right-hand slot when tw has an immutable class and slots,
     preventing double left-dunder execution when the left dunder mutates
     w.__class__ or W.__radd__.

3. _Py_slot_tp_getattr_hook_value Lookup Order (Opus R22-05):
   - Resolves __getattr__ on tp BEFORE invoking _PyObject_GenericLookupAttrValue
     under _Py_TPATTR_GENERIC_GETATTRO, preventing descriptor mutations from
     hijacking __getattr__ or freeing tp before lookup.

4. CRITICAL Silent Corruption on PyModule_Type __class__ Swap (Opus R22-02):
   - _PyJitType_HasImmutableClass() in Python/jit/ir/api/jit_ir.h mirrors
     object_set_class_world_stopped() and excludes PyModule_Type subtypes from
     immutable-class folding across facts.c, mem.c, state.c, and expand_calls.c.

5. Trace-JIT Sunk Tuple Teardown Parity (Neon R22-04):
   - sink.c + exit.c close remaining elements of a sunk container non-draining
     (npre_releases prefix) before draining queued finalizers, matching
     tupledealloc across all execution modes while keeping unrelated post-drain
     releases alive until after draining.
"""

import gc
import textwrap
import types
import unittest
import weakref

from test.test_jit._support import AVAILABLE, run


ALL_MODES = (
    ("jit=on", {"PYTHON_TRACE": "off"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "on"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "exits"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
    ("jit=always", {"PYTHON_TRACE": "always"}),
    ("jit=always", {"PYTHON_TRACE": "deopt"}),
    ("jit=off", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=on", {"PYTHON_TRACE": "on", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=always", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=on", {"PYTHON_TRACE": "always", "PYTHON_JIT_ANNOTATE": "1"}),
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


class TestR22MethodIsOverloadedAndStaleTypeCmp(unittest.TestCase):
    """Opus R22-01 (method_is_overloaded UAF) and R22-03 (stale self_type == other_type)."""

    def test_method_is_overloaded_metaclass_uaf_in_process(self):
        class C:
            def __add__(self, o): return "C.__add__"
            def __sub__(self, o): return "C.__sub__"
            def __pow__(self, o, m=None): return "C.__pow__"

        class Base2:
            def __add__(self, o): return "Base2.__add__"
            def __sub__(self, o): return "Base2.__sub__"
            def __pow__(self, o, m=None): return "Base2.__pow__"

        state = {}

        def _swap(cls):
            a = state.pop("a", None)
            if a is not None:
                a.__class__ = C
                cls.__bases__ = (Base2,)
                del a
                gc.collect()
            return "x"

        class M(type):
            __radd__ = property(_swap)
            __rsub__ = property(_swap)
            __rpow__ = property(_swap)

        def make():
            class A:
                def __add__(self, o): return "A.__add__"
                def __radd__(self, o): return "A.__radd__"
                def __sub__(self, o): return "A.__sub__"
                def __rsub__(self, o): return "A.__rsub__"
                def __pow__(self, o, m=None): return "A.__pow__"
                def __rpow__(self, o, m=None): return "A.__rpow__"

            class B(A, metaclass=M):
                def __radd__(self, o): return "B.__radd__"
                def __rsub__(self, o): return "B.__rsub__"
                def __rpow__(self, o, m=None): return "B.__rpow__"

            return A, B

        out = []
        for op in ("add", "sub", "pow2", "pow3"):
            A, B = make()
            a, b = A(), B()
            state["a"] = a
            del A, a
            if op == "add":
                out.append(state["a"] + b)
            elif op == "sub":
                out.append(state["a"] - b)
            elif op == "pow2":
                out.append(state["a"] ** b)
            else:
                out.append(pow(state["a"], b, 7))
        self.assertEqual(out, ["B.__radd__", "B.__rsub__", "B.__rpow__", "B.__rpow__"])

    def test_slot1bin_and_pow3_live_type_cmp_in_process(self):
        class A:
            def __add__(self, o):
                o.__class__ = A
                return NotImplemented
            def __radd__(self, o):
                return "A.__radd__"
            def __mul__(self, o):
                o.__class__ = A
                return NotImplemented
            def __rmul__(self, o):
                return "A.__rmul__"
            def __pow__(self, o, m=None):
                o.__class__ = A
                return NotImplemented
            def __rpow__(self, o, m=None):
                return "A.__rpow__"

        class B:
            def __radd__(self, o): return "B.__radd__"
            def __rmul__(self, o): return "B.__rmul__"
            def __rpow__(self, o, m=None): return "B.__rpow__"

        with self.assertRaises(TypeError):
            _ = A() + B()
        with self.assertRaises(TypeError):
            _ = A() * B()
        with self.assertRaises(TypeError):
            _ = A() ** B()
        with self.assertRaises(TypeError):
            _ = pow(A(), B(), 5)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_r22_01_and_03_all_modes(self):
        source = textwrap.dedent("""
            import gc

            class C:
                def __add__(self, o): return "C.__add__"
                def __pow__(self, o, m=None): return "C.__pow__"

            class Base2:
                def __add__(self, o): return "Base2.__add__"
                def __pow__(self, o, m=None): return "Base2.__pow__"

            state = {}
            class M(type):
                @property
                def __radd__(cls):
                    a = state.pop("a", None)
                    if a is not None:
                        a.__class__ = C
                        cls.__bases__ = (Base2,)
                        del a
                        gc.collect()
                    return "x"
                @property
                def __rpow__(cls):
                    a = state.pop("a", None)
                    if a is not None:
                        a.__class__ = C
                        cls.__bases__ = (Base2,)
                        del a
                        gc.collect()
                    return "x"

            def make():
                class A:
                    def __add__(self, o): return "A.__add__"
                    def __radd__(self, o): return "A.__radd__"
                    def __pow__(self, o, m=None): return "A.__pow__"
                    def __rpow__(self, o, m=None): return "A.__rpow__"
                class B(A, metaclass=M):
                    def __radd__(self, o): return "B.__radd__"
                    def __rpow__(self, o, m=None): return "B.__rpow__"
                return A, B

            out = []
            for op in ("add", "pow"):
                A, B = make()
                a, b = A(), B()
                state["a"] = a
                del A, a
                out.append((state["a"] + b) if op == "add" else pow(state["a"], b, 7))

            class S1:
                def __add__(self, o):
                    o.__class__ = S1
                    return NotImplemented
                def __radd__(self, o): return "S1.__radd__"
                def __pow__(self, o, m=None):
                    o.__class__ = S1
                    return NotImplemented
                def __rpow__(self, o, m=None): return "S1.__rpow__"

            class S2:
                def __radd__(self, o): return "S2.__radd__"
                def __rpow__(self, o, m=None): return "S2.__rpow__"

            for fn in (lambda a, b: a + b, lambda a, b: pow(a, b, 5)):
                try:
                    out.append(fn(S1(), S2()))
                except TypeError as e:
                    out.append(type(e).__name__)
            print(out)
        """)
        _check_all_modes(
            self,
            source,
            expected="['B.__radd__', 'B.__rpow__', 'TypeError', 'TypeError']",
        )


class TestR22BinaryAfterFirst(unittest.TestCase):
    """Opus R22-04: _PyNumber_BinaryAfterFirst must not re-dispatch mutated mutable rhs."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_binary_after_first_class_swap_and_dict_patch_all_modes(self):
        source = textwrap.dedent("""
            log = []
            class W:
                pass
            class W2:
                def __radd__(self, o):
                    log.append("W2.__radd__")
                    return "W2.__radd__"
                def __rsub__(self, o):
                    log.append("W2.__rsub__")
                    return "W2.__rsub__"
            class V:
                def __add__(self, o):
                    log.append("V.__add__")
                    if type(o) is W:
                        o.__class__ = W2
                    return NotImplemented
                def __sub__(self, o):
                    log.append("V.__sub__")
                    if type(o) is W:
                        o.__class__ = W2
                    return NotImplemented

            def add(x, y): return x + y
            def sub(x, y): return x - y

            out_add = set()
            out_sub = set()
            for _ in range(400):
                log.clear()
                try:
                    r = add(V(), W())
                except TypeError:
                    r = "TypeError"
                out_add.add((r, tuple(log)))
                log.clear()
                try:
                    r = sub(V(), W())
                except TypeError:
                    r = "TypeError"
                out_sub.add((r, tuple(log)))

            # Also test dynamic patching of W.__radd__ during V.__add__
            class WPatch:
                pass
            class VPatch:
                def __add__(self, o):
                    log.append("VPatch.__add__")
                    WPatch.__radd__ = lambda self, other: "patched"
                    return NotImplemented

            out_patch = set()
            for _ in range(300):
                if "__radd__" in WPatch.__dict__:
                    del WPatch.__radd__
                log.clear()
                try:
                    r = add(VPatch(), WPatch())
                except TypeError:
                    r = "TypeError"
                out_patch.add((r, tuple(log)))

            # Immutable rhs (int) still reflects to int.__add__ after NotImplemented
            class MyInt(int):
                def __add__(self, o):
                    return NotImplemented
            imm_res = [add(MyInt(3), 4) for _ in range(200)]

            # Mutable int subclass rhs still uses pre-call C slot even if mutated
            class SubInt(int):
                pass
            class VMut(int):
                def __add__(self, o):
                    SubInt.__radd__ = lambda self, other: "wrong"
                    return NotImplemented
            mut_res = []
            for _ in range(200):
                if "__radd__" in SubInt.__dict__:
                    del SubInt.__radd__
                mut_res.append(add(VMut(2), SubInt(5)))

            print(sorted(out_add), sorted(out_sub), sorted(out_patch),
                  set(imm_res), set(mut_res))
        """)
        _check_all_modes(
            self,
            source,
            expected=(
                "[('TypeError', ('V.__add__',))] "
                "[('TypeError', ('V.__sub__',))] "
                "[('TypeError', ('VPatch.__add__',))] "
                "{7} {7}"
            ),
        )


class TestR22GetAttrHookOrder(unittest.TestCase):
    """Opus R22-05: _Py_slot_tp_getattr_hook_value resolves __getattr__ before descriptors."""

    def test_getattr_hook_descriptor_mutation_delete_and_class_swap(self):
        class A:
            def __getattr__(self, name):
                return "old"

            @property
            def mut(self):
                type(self).__getattr__ = lambda s, n: "new"
                raise AttributeError("mut")

            @property
            def delete(self):
                del type(self).__getattr__
                raise AttributeError("delete")

        for _ in range(20):
            A.__getattr__ = lambda s, n: "old"
            a = A()
            a.y = 1
            self.assertEqual(a.mut, "old")
            self.assertEqual(a.missing, "new")

            A.__getattr__ = lambda s, n: "old_del"
            self.assertEqual(a.delete, "old_del")

        # Class swap + gc.collect inside property raising AttributeError (no UAF)
        class Stable:
            pass

        for _ in range(10):
            def mk():
                class Eph:
                    def __getattr__(self, name):
                        return "eph_old"

                    @property
                    def x(self):
                        self.__class__ = Stable
                        gc.collect()
                        raise AttributeError("x")
                return Eph()

            o = mk()
            self.assertEqual(o.x, "eph_old")

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_getattr_hook_all_modes(self):
        source = textwrap.dedent("""
            import gc
            class A:
                def __getattr__(self, name):
                    return "old __getattr__"
                @property
                def x(self):
                    type(self).__getattr__ = lambda s, n: "new __getattr__"
                    raise AttributeError("x")

            def get(o):
                return o.x

            res = []
            for i in range(40):
                A.__getattr__ = lambda s, n: "old __getattr__"
                a = A()
                a.y = 1
                r = get(a)
                if i in (0, 39):
                    res.append((i, r))

            class Stable:
                pass
            def mk():
                class Eph:
                    def __getattr__(self, name):
                        return "eph_old"
                    @property
                    def x(self):
                        self.__class__ = Stable
                        gc.collect()
                        raise AttributeError("x")
                return Eph()
            res.append(("swap", get(mk())))
            print(res)
        """)
        _check_all_modes(
            self,
            source,
            expected="[(0, 'old __getattr__'), (39, 'old __getattr__'), ('swap', 'eph_old')]",
        )


class TestR22ModuleTypeClassSwap(unittest.TestCase):
    """Opus R22-02: PyModule_Type instances are NOT immutable-class types."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_module_class_swap_roi_opaque_and_global_const_all_modes(self):
        source = textwrap.dedent("""
            import types

            MT = types.ModuleType

            class LazyMod(types.ModuleType):
                @property
                def x(self):
                    return 100

            class Swapper:
                def __init__(self, mm, C):
                    self.mm, self.C = mm, C
                def __eq__(self, o):
                    self.mm.__class__ = self.C
                    return False
                __hash__ = object.__hash__

            def f_roi(mm, C, n):
                s = 0
                a = 0.5
                for i in range(n):
                    s += mm.x
                    mm.__class__ = C
                    s += mm.x * 1000
                    mm.__class__ = MT
                    a = a * 1.0000001 + 0.25 - a * 0.5 + i * 0.001 - a * 0.25 + a * a * 0.0001
                    a = a * 1.0000001 + 0.25 - a * 0.5 + i * 0.001 - a * 0.25 + a * a * 0.0001
                    a = a * 1.0000001 + 0.25 - a * 0.5 + i * 0.001 - a * 0.25 + a * a * 0.0001
                    a = a * 1.0000001 + 0.25 - a * 0.5 + i * 0.001 - a * 0.25 + a * a * 0.0001
                return s, round(a, 6)

            def f_opaque_eq(mm, sw, n):
                s = 0
                for i in range(n):
                    s += mm.x
                    sw == 0
                    s += mm.x * 1000
                    mm.__class__ = MT
                return s

            GMOD = types.ModuleType("gmod")
            GMOD.x = 1

            def f_global_const(C, n):
                s = 0
                for _ in range(n):
                    s += GMOD.x
                    GMOD.__class__ = C
                    s += GMOD.x * 10
                    GMOD.__class__ = MT
                return s

            m = types.ModuleType("mm")
            m.x = 1
            sw0 = Swapper(m, MT)
            for _ in range(6):
                r1 = f_roi(m, MT, 3000)
                f_opaque_eq(m, sw0, 500)
                f_global_const(MT, 400)
            print("roi:", r1, f_roi(m, LazyMod, 3000))
            print("opaque_eq:", f_opaque_eq(m, Swapper(m, LazyMod), 500))
            print("global_const:", f_global_const(LazyMod, 400))
        """)
        _check_all_modes(
            self,
            source,
            expected=(
                "roi: (3003000, 4.3345) (300003000, 4.3345)\n"
                "opaque_eq: 50000500\n"
                "global_const: 400400"
            ),
        )


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR22TraceSinkTupleTeardown(unittest.TestCase):
    """Neon R22-04: sunk tuple element closes must not drain mid-tuple."""

    def test_sunk_tuple_closes_all_elements_before_drain_all_modes(self):
        source = textwrap.dedent("""
            import weakref

            log = []

            class Dummy:
                pass

            class A:
                pass

            class B:
                def __init__(self, r):
                    self.r = r
                def __del__(self):
                    log.append(self.r() is not None)

            def run_loop(la, lb):
                s = 0
                for _ in range(len(la)):
                    (la.pop(), lb.pop())
                    s += 1
                return s

            la = []
            lb = []
            for _ in range(50):
                a = A()
                ra = weakref.ref(a)
                b = B(ra)
                la.append(a)
                lb.append(b)
                del a, b
            for _ in range(4000):
                la.append(Dummy())
                lb.append(Dummy())

            res = run_loop(la, lb)
            print(res, len(log), sum(log), sum(not x for x in log))
        """)
        _check_all_modes(self, source, expected="4050 50 0 50")

    def test_sunk_tuple_3elem_order_and_live_peer_drain_all_modes(self):
        source = textwrap.dedent("""
            import weakref

            order = []
            alive_checks = []
            drain_step = []

            class Dummy:
                pass

            class Plain:
                pass

            class Track:
                def __init__(self, tag, refs=(), step_box=None):
                    self.tag = tag
                    self.refs = refs
                    self.step_box = step_box
                def __del__(self):
                    order.append(self.tag)
                    if self.refs:
                        alive_checks.append(tuple(r() is not None for r in self.refs))
                    if self.step_box is not None:
                        drain_step.append(self.step_box[0])

            def run_3tuple(la, lb, lc):
                s = 0
                for _ in range(len(la)):
                    (la.pop(), lb.pop(), lc.pop())
                    s += 1
                return s

            la, lb, lc = [], [], []
            for i in range(30):
                a = Plain()
                b = Track("b")
                c = Track("c", (weakref.ref(a), weakref.ref(b)))
                la.append(a); lb.append(b); lc.append(c)
                del a, b, c
            for _ in range(3000):
                la.append(Dummy()); lb.append(Dummy()); lc.append(Dummy())

            r3 = run_3tuple(la, lb, lc)

            # First element still referenced (refcnt == 2), second element dies:
            # finalizer MUST still drain immediately on the same iteration.
            step_box = [0]
            def run_live_first(keep, lb2):
                s = 0
                for i in range(len(lb2)):
                    step_box[0] = i
                    (keep, lb2.pop())
                    s += 1
                return s

            keep = Plain()
            lb2 = [Track("d", (), step_box) for _ in range(20)]
            lb2.extend(Dummy() for _ in range(3000))
            r_live = run_live_first(keep, lb2)

            print(
                r3,
                order[:4],
                len(alive_checks),
                set(alive_checks),
                r_live,
                drain_step == list(range(3000, 3020)),
            )
        """)
        _check_all_modes(
            self,
            source,
            expected="3030 ['c', 'b', 'c', 'b'] 30 {(False, True)} 3020 True",
        )


if __name__ == "__main__":
    unittest.main()
