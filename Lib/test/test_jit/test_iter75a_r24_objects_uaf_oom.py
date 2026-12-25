"""Iter 75A regression & contract tests for Round-24 Objects/*.c bugs:

- Opus R24-02: super() cache version snapshot before MRO walk (no UAF / stale attr).
- Opus R24-03: reversed() reentrant exhaustion guard in next / setstate / len / reduce.
- Opus R24-04: set.add / set.update resize-OOM ownership (no double-close UAF).
- Opus R24-05: PyValue_FromObjectSteal(NULL) -> _PyValue_FromObjectResult across
               long.real, float.real, and complex ops under OOM.
- Opus R24-06: float.as_integer_ratio() OOM error label PyValue_XCLOSE.
- Opus R24-07: range_iterator.__reduce__() boxed PyValue_FromInt64 OOM checks.
- Opus R24-09 / Neon R24-01: property.__init__() infallible zero-alloc cache
               invalidation under OOM (no stale getter / borrowed-fget UAF).
- Opus R24-10: super() cache excludes PyModule_Type from IMMUTABLE_NO_DESCR.
- Opus R24-11: dictiter_reduce() detaches and closes lazily-allocated di_result.
- Opus R24-12: property.__init__() closes reentrantly written self->prop_doc.
- Opus R24-13: memoryview pack_single() checks release after item conversion.
"""

import gc
import sys
import textwrap
import types
import unittest
import warnings
import weakref

from test.support import import_helper
from test.test_jit._support import AVAILABLE, run


CORE_MODES = (
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "exits"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
)


def _check_modes(testcase, source, expected=None, modes=CORE_MODES):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    if expected is not None:
        testcase.assertEqual(base, expected)
    for xopt, env in modes:
        got = run(source, xopt, env=env).strip()
        testcase.assertEqual(got, base, f"mismatch in {xopt} {env}: {got!r} != {base!r}")


class TestIter75AR24ObjectsUafOom(unittest.TestCase):
    # ------------------------------------------------------------------
    # Opus R24-02: super() cache UAF & permanently stale attribute
    # ------------------------------------------------------------------
    def test_r24_02_super_cache_stale_and_uaf(self):
        # Part 1: __eq__ mutates earlier base while version==0 -> no stale cache
        armed_stale = False

        class EvilStale:
            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                nonlocal armed_stale
                if armed_stale:
                    armed_stale = False
                    A0.attr = "A0"
                return False

        class BStale:
            attr = "B"

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            A1 = type("A1", (BStale,), {EvilStale(): 0})

        class A0(A1):
            pass

        class SStale(A0):
            pass

        class DStale(SStale):
            pass

        s_stale = super(SStale, DStale())
        A0.touch = 1
        armed_stale = True
        self.assertEqual(getattr(s_stale, "attr"), "B")
        for _ in range(4):
            self.assertEqual(getattr(s_stale, "attr"), "A0")

        # Part 2: __eq__ swaps __bases__ and old base is collected -> no UAF
        armed_uaf = False

        class EvilUAF:
            def __hash__(self):
                return hash("attr")

            def __eq__(self, other):
                nonlocal armed_uaf
                if armed_uaf:
                    armed_uaf = False
                    AUAF.__bases__ = (B2,)
                return False

        class Payload:
            pass

        class BUAF:
            attr = Payload()

        class B2:
            pass

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            AUAF = type("AUAF", (BUAF,), {EvilUAF(): 0})

        class SUAF(AUAF):
            pass

        class DUAF(SUAF):
            pass

        ref = weakref.ref(BUAF.__dict__["attr"])
        s_uaf = super(SUAF, DUAF())
        AUAF.touch = 1
        armed_uaf = True
        self.assertIs(getattr(s_uaf, "attr"), ref())
        del BUAF
        gc.collect()
        self.assertIsNone(ref())
        with self.assertRaises(AttributeError):
            getattr(s_uaf, "attr")

    # ------------------------------------------------------------------
    # Opus R24-03: reversed() reentrant exhaustion NULL guards
    # ------------------------------------------------------------------
    def test_r24_03_reversed_reentrant_exhaustion(self):
        class EvilGetItem:
            def __init__(self):
                self.armed = True
                self.rev = None

            def __len__(self):
                return 3

            def __getitem__(self, i):
                if self.armed:
                    self.armed = False
                    next(self.rev, None)
                    return i
                raise IndexError

        seq = EvilGetItem()
        rev = reversed(seq)
        seq.rev = rev
        self.assertEqual(next(rev), 2)
        # Iterator must stay exhausted; none of these may crash or raise SystemError.
        self.assertIsNone(rev.__setstate__(0))
        self.assertEqual(rev.__length_hint__(), 0)
        self.assertEqual(rev.__reduce__(), (reversed, ((),)))
        with self.assertRaises(StopIteration):
            next(rev)

        # Also guard reentrant exhaustion inside __len__ during __setstate__
        class EvilLen:
            def __init__(self):
                self.armed = False
                self.rev = None

            def __len__(self):
                if self.armed:
                    self.armed = False
                    next(self.rev, None)
                return 3

            def __getitem__(self, i):
                raise IndexError

        seq2 = EvilLen()
        rev2 = reversed(seq2)
        seq2.rev = rev2
        seq2.armed = True
        self.assertIsNone(rev2.__setstate__(0))
        self.assertEqual(rev2.__length_hint__(), 0)
        self.assertEqual(rev2.__reduce__(), (reversed, ((),)))

    # ------------------------------------------------------------------
    # Opus R24-04: set.add / set.update resize-OOM double-close UAF
    # ------------------------------------------------------------------
    def test_r24_04_set_resize_oom_ownership(self):
        _testcapi = import_helper.import_module("_testcapi")

        class K:
            pass

        for kind in ("add", "update"):
            s = {K() for _ in range(8)}
            k = K()
            arg = [k]
            before = sys.getrefcount(k)
            try:
                _testcapi.set_nomemory(0, 1)
                if kind == "add":
                    s.add(k)
                else:
                    s.update(arg)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

            present = sum(1 for x in s if x is k)
            delta = sys.getrefcount(k) - before
            self.assertEqual(delta, present, f"{kind}: refcount delta mismatch")
            del arg, k
            _ = [type(o) for o in s]
            s.clear()

    # ------------------------------------------------------------------
    # Opus R24-05: PyValue_FromObjectSteal(NULL) OOM across numeric ops
    # ------------------------------------------------------------------
    def test_r24_05_numeric_oom_no_steal_null(self):
        _testcapi = import_helper.import_module("_testcapi")

        class I(int):
            pass

        class F(float):
            pass

        class C(complex):
            pass

        ix = I(1 << 200)
        for fn in (lambda: ix.real, lambda: ix.numerator):
            for n in range(10):
                _testcapi.set_nomemory(n, n + 1)
                try:
                    fn()
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()

        fx = F(1.5)
        inf = float("inf")
        hold_f = [inf - inf for _ in range(400)]
        for n in range(10):
            _testcapi.set_nomemory(n, n + 1)
            try:
                _ = fx.real
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        del hold_f

        a, b, sc = 1.5 + 2j, 3 + 4j, C(1.5, 2)
        hold_c = [complex(i, 1) for i in range(400)]
        ops = (
            lambda: a + b,
            lambda: a - b,
            lambda: a * b,
            lambda: a / b,
            lambda: a ** 2,
            lambda: -a,
            lambda: +sc,
        )
        for op in ops:
            for n in range(10):
                _testcapi.set_nomemory(n, n + 1)
                try:
                    op()
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
        del hold_c

    # ------------------------------------------------------------------
    # Opus R24-06: float.as_integer_ratio() OOM error label XCLOSE
    # ------------------------------------------------------------------
    def test_r24_06_float_as_integer_ratio_oom(self):
        _testcapi = import_helper.import_module("_testcapi")

        for v in (0.1, 2.0 ** -1000, 2.0 ** 1000):
            for n in range(12):
                _testcapi.set_nomemory(n, n + 1)
                try:
                    v.as_integer_ratio()
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()

    # ------------------------------------------------------------------
    # Opus R24-07: range_iterator.__reduce__() boxed PyValue_FromInt64 OOM
    # ------------------------------------------------------------------
    def test_r24_07_rangeiter_reduce_oom(self):
        _testcapi = import_helper.import_module("_testcapi")

        base = 1 << 60
        it = iter(range(base, base + 10))
        reduce = it.__reduce__
        reduce()
        keep = []
        for n in range(30):
            keep.append([base + 1000 * n + k for k in range(100)])
            _testcapi.set_nomemory(n, n + 1)
            try:
                keep.append(reduce())
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        del keep

    # ------------------------------------------------------------------
    # Opus R24-09 / Neon R24-01: property.__init__() infallible OOM invalidation
    # ------------------------------------------------------------------
    def test_r24_09_property_init_oom_infallible_invalidation(self):
        import_helper.import_module("_testcapi")

        source = textwrap.dedent("""\
            import gc
            import weakref
            import _testcapi

            # Case 1: old getter kept alive; zero OOM and all tiers see 'new'
            class C1:
                @property
                def p(self):
                    return "old"

            prop1 = C1.__dict__["p"]
            keep = prop1.fget

            def new_getter(self):
                return "new"

            def read1(o):
                return o.p

            def read1_loop(o, n):
                r = None
                for _ in range(n):
                    r = o.p
                return r

            c1 = C1()
            for _ in range(2000):
                assert read1(c1) == "old"
            assert read1_loop(c1, 2000) == "old"

            prop_init = property.__init__
            set_nomem = _testcapi.set_nomemory
            remove_hooks = _testcapi.remove_mem_hooks
            # Warm up the hook helper call sites before arming OOM.
            set_nomem(1000, 0)
            remove_hooks()

            def reinit_under_oom(prop, fn):
                oom = False
                try:
                    set_nomem(0, 100)
                    prop_init(prop, fn)
                except MemoryError:
                    oom = True
                finally:
                    remove_hooks()
                return oom

            oom1 = reinit_under_oom(prop1, new_getter)

            # Case 2: old getter uniquely owned and freed; must not UAF
            def make_old():
                def old_fn(self):
                    return "old2"
                return old_fn

            class C2:
                p = property(make_old())

            def read2(o):
                return o.p

            c2 = C2()
            for _ in range(2000):
                assert read2(c2) == "old2"

            prop2 = C2.__dict__["p"]
            old_ref = weakref.ref(prop2.fget)
            oom2 = reinit_under_oom(prop2, new_getter)
            gc.collect()
            print(oom1, read1(c1), read1_loop(c1, 10), getattr(c1, "p"),
                  oom2, old_ref() is None, read2(c2), getattr(c2, "p"))
        """)
        expected = "False new new new False True new new"
        if AVAILABLE:
            _check_modes(self, source, expected=expected)
        else:
            self.assertEqual(run(source, "jit=off").strip(), expected)

    # ------------------------------------------------------------------
    # Opus R24-10: super() cache IMMUTABLE_NO_DESCR on ModuleType.__class__ swap
    # ------------------------------------------------------------------
    def test_r24_10_super_cache_module_class_swap(self):
        class DescrModule(types.ModuleType):
            def __get__(self, obj, owner=None):
                return "bound"

        m = types.ModuleType("m")

        class B:
            attr = m

        class S(B):
            pass

        obj = S()
        s = super(S, obj)
        for _ in range(4):
            self.assertIs(getattr(s, "attr"), m)

        m.__class__ = DescrModule
        self.assertEqual(getattr(s, "attr"), "bound")
        self.assertEqual(obj.attr, "bound")

    # ------------------------------------------------------------------
    # Opus R24-11: dictiter_reduce() must not leak lazily allocated di_result
    # ------------------------------------------------------------------
    def test_r24_11_dictiter_reduce_no_leak(self):
        class V:
            pass

        def check_no_leak(make_iter, advance=False):
            v = V()
            ref = weakref.ref(v)
            d = {"k": v, "k2": 2}
            it = make_iter(d)
            if advance:
                next(it)
            reduced = it.__reduce__()
            del reduced, it, d, v
            gc.collect()
            self.assertIsNone(ref())

        for advance in (False, True):
            check_no_leak(lambda d: iter(d.values()), advance=advance)
            check_no_leak(lambda d: iter(d.items()), advance=advance)
            check_no_leak(lambda d: reversed(d.items()), advance=advance)

    # ------------------------------------------------------------------
    # Opus R24-12: property.__init__() closes reentrant prop_doc writes
    # ------------------------------------------------------------------
    def test_r24_12_property_init_doc_reentrancy_no_leak(self):
        class Canary:
            pass

        refs = []
        p = property.__new__(property)

        class Getter:
            @property
            def __doc__(self):
                c = Canary()
                refs.append(weakref.ref(c))
                p.__doc__ = c
                return "final doc"

            def __call__(self, obj):
                return None

        for _ in range(5):
            p.__init__(Getter())
            self.assertEqual(p.__doc__, "final doc")

        gc.collect()
        alive = sum(r() is not None for r in refs)
        self.assertEqual(alive, 0)

    # ------------------------------------------------------------------
    # Opus R24-13: memoryview pack_single() checks release after conversion
    # ------------------------------------------------------------------
    def test_r24_13_memoryview_release_check_order(self):
        calls = []

        class Key:
            def __init__(self, view):
                self.view = view

            def __index__(self):
                self.view.release()
                return 0

        class Item:
            def __index__(self):
                calls.append("item")
                return 7

        m = memoryview(bytearray(4))
        with self.assertRaises(ValueError):
            m[Key(m)] = Item()
        self.assertEqual(calls, ["item"])

        m = memoryview(bytearray(4))
        with self.assertRaises(TypeError):
            m[Key(m)] = "wrong type"

        # Valid inline int still raises ValueError on released view
        m = memoryview(bytearray(4))
        with self.assertRaises(ValueError):
            m[Key(m)] = 7

        # Valid inline float for 'd' still raises ValueError on released view
        m = memoryview(bytearray(8)).cast("d")
        with self.assertRaises(ValueError):
            m[Key(m)] = 1.5


if __name__ == "__main__":
    unittest.main()
