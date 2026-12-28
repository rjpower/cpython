"""Regression tests for Track 115A Round-59 PyJIT fixes.

Covers:
1. Python/specialize.c (Neon BUG-01):
   - _PyRop_Install() clears cached FB_ATTR recipe when transitioning to
     generic (including FB_MEGA early return when the word is already
     GetAttr.Generic), so stale Property / GetattributeOverridden recipes
     cannot survive and drop AttributeError.name/.obj context.
2. Python/jit/method/lower/attr.c (Neon BUG-02):
   - Polymorphic/megamorphic GetAttr.Generic sites do not emit
     MJ_PIC_PROPERTY (routing to _PyValue_GetAttr instead), preserving
     AttributeError.name/.obj context under Method JIT OPT (both cold and
     hot-loop compiled sites) to match upstream unspecialized LOAD_ATTR.
3. Python/ceval_call.c (Opus Bug 3):
   - _PyRop_PlanGenerator() binds arguments directly into _PyGen_NewCall
     and returns the new generator without pre-publishing into dst, so
     Call.PlanGenerator and CallKw.Generator perform a single publication
     and run old_dst.__del__ after dst holds the generator (preserving
     f_locals mutations made inside __del__).
4. Modules/itertoolsmodule.c (Opus Bug 5):
   - repeat_repr() snapshots ro->cnt before calling _PyValue_Repr(ro->element),
     matching upstream evaluation order when element.__repr__ advances the
     repeat iterator.
"""

from itertools import repeat
import sys
import unittest


class TestSpecializeMegaAttrRecipe(unittest.TestCase):
    """Neon BUG-01: FB_MEGA early return must clear stale FB_ATTR recipe."""

    def test_fb_mega_property_preserves_attr_error_context(self):
        class CProp:
            bad = False

            @property
            def x(self):
                if self.bad:
                    raise AttributeError("prop_boom")
                return 1

        class CSlot:
            __slots__ = ("x",)

            def __init__(self):
                self.x = 4

        class CMethod:
            def x(self):
                return 5

        def load(o):
            return o.x

        gp, bp, cs, cm = CProp(), CProp(), CSlot(), CMethod()
        bp.bad = True

        for _ in range(100):
            self.assertEqual(load(gp), 1)
        for _ in range(100):
            self.assertEqual(load(cs), 4)
        for _ in range(200):
            self.assertEqual(load(cm)(), 5)
        # Re-sample CProp while already GetAttr.Generic -> latches FB_MEGA
        for _ in range(200):
            self.assertEqual(load(gp), 1)
        for _ in range(1000):
            self.assertEqual(load(cs), 4)

        with self.assertRaises(AttributeError) as cm_err:
            load(bp)
        self.assertEqual(cm_err.exception.name, "x")
        self.assertIs(cm_err.exception.obj, bp)

    def test_fb_mega_getattribute_overridden_preserves_attr_error_context(self):
        class CGetAttr:
            def __init__(self, bad=False):
                object.__setattr__(self, "bad", bad)

            def __getattribute__(self, name):
                if object.__getattribute__(self, "bad"):
                    raise AttributeError("getattribute_boom")
                return 11

        class CSlot:
            __slots__ = ("x",)

            def __init__(self):
                self.x = 22

        class CMethod:
            def x(self):
                return 33

        def load(o):
            return o.x

        good, bad, cs, cm = CGetAttr(False), CGetAttr(True), CSlot(), CMethod()

        for _ in range(100):
            self.assertEqual(load(good), 11)
        for _ in range(100):
            self.assertEqual(load(cs), 22)
        for _ in range(200):
            self.assertEqual(load(cm)(), 33)
        for _ in range(200):
            self.assertEqual(load(good), 11)
        for _ in range(1000):
            self.assertEqual(load(cs), 22)

        with self.assertRaises(AttributeError) as cm_err:
            load(bad)
        self.assertEqual(cm_err.exception.name, "x")
        self.assertIs(cm_err.exception.obj, bad)


class TestPolymorphicPicPropertyAttrError(unittest.TestCase):
    """Neon BUG-02: Polymorphic GetAttr.Generic must preserve AttributeError ctx."""

    def test_poly_property_minimal_repro(self):
        class CProp:
            bad = False

            @property
            def x(self):
                if self.bad:
                    raise AttributeError("prop_boom")
                return 1

        class CSlot:
            __slots__ = ("x",)

            def __init__(self):
                self.x = 4

        class CMethod:
            def x(self):
                return 5

        def load(o):
            return o.x

        gp, bp, cs, cm = CProp(), CProp(), CSlot(), CMethod()
        bp.bad = True

        for _ in range(500):
            self.assertEqual(load(gp), 1)
        for _ in range(200):
            self.assertEqual(load(cs), 4)
        for _ in range(200):
            self.assertEqual(load(cm)(), 5)

        with self.assertRaises(AttributeError) as cm_err:
            load(bp)
        self.assertEqual(cm_err.exception.name, "x")
        self.assertIs(cm_err.exception.obj, bp)

    def test_poly_property_hot_loop_jit_opt(self):
        class CProp:
            def __init__(self, bad=False):
                self.bad = bad

            @property
            def x(self):
                if self.bad:
                    raise AttributeError("hot_prop_boom")
                return 7

        class CSlot:
            __slots__ = ("x",)

            def __init__(self):
                self.x = 8

        class CPlain:
            def __init__(self):
                self.x = 9

        def sum_x(objs):
            total = 0
            for o in objs:
                total += o.x
            return total

        gp, bp, cs, cp = CProp(False), CProp(True), CSlot(), CPlain()
        objs = [gp, cs, cp] * 20
        for _ in range(200):
            self.assertEqual(sum_x(objs), (7 + 8 + 9) * 20)

        with self.assertRaises(AttributeError) as cm_err:
            sum_x([cs, cp, bp])
        self.assertEqual(cm_err.exception.name, "x")
        self.assertIs(cm_err.exception.obj, bp)


class TestPlanGeneratorSinglePublish(unittest.TestCase):
    """Opus Bug 3: _PyRop_PlanGenerator single-publish semantics."""

    def test_callkw_generator_single_publish_del_sees_gen_and_mutates_dst(self):
        def gen(k):
            yield k

        seen = []

        class D:
            def __init__(self, frame):
                self.frame = frame

            def __del__(self):
                fl = self.frame.f_locals
                seen.append(("g" in fl, type(fl.get("g")).__name__))
                fl["g"] = "from_del"

        def run(n=500):
            frame = sys._getframe()
            for i in range(n):
                g = D(frame) if i == n - 1 else None
                g = gen(k=i)
            return g, seen

        g, log = run()
        self.assertEqual(g, "from_del")
        self.assertEqual(log, [(True, "generator")])

    def test_call_plan_generator_positional_defaults_and_varargs(self):
        def gen_pos(a, b=10, *args, c=20):
            yield (a, b, args, c)

        seen = []

        class D:
            def __init__(self, frame):
                self.frame = frame

            def __del__(self):
                fl = self.frame.f_locals
                seen.append(("g" in fl, type(fl.get("g")).__name__))
                fl["g"] = "from_pos_del"

        def run_defaults(n=500):
            frame = sys._getframe()
            for i in range(n):
                g = D(frame) if i == n - 1 else None
                g = gen_pos(i)
            return g

        def run_varargs(n=500):
            frame = sys._getframe()
            for i in range(n):
                g = D(frame) if i == n - 1 else None
                g = gen_pos(i, 2, 3, 4)
            return g

        res1 = run_defaults()
        self.assertEqual(res1, "from_pos_del")
        res2 = run_varargs()
        self.assertEqual(res2, "from_pos_del")
        self.assertEqual(seen, [(True, "generator"), (True, "generator")])

        # Verify normal bound values after hot specialization
        g_norm = gen_pos(1, 2, 3, 4)
        self.assertEqual(next(g_norm), (1, 2, (3, 4), 20))

    def test_callkw_generator_full_signature_with_kwargs(self):
        def gen_full(a, b=10, *args, c=20, **kw):
            yield (a, b, args, c, kw)

        seen = []

        class D:
            def __init__(self, frame):
                self.frame = frame

            def __del__(self):
                fl = self.frame.f_locals
                seen.append(("g" in fl, type(fl.get("g")).__name__))
                fl["g"] = "from_full_del"

        def run(n=500):
            frame = sys._getframe()
            last_val = None
            for i in range(n):
                g = D(frame) if i == n - 1 else None
                g = gen_full(i, c=99, extra=i + 1)
                if i == n - 2:
                    last_val = next(g)
            return g, last_val

        g, val = run()
        self.assertEqual(g, "from_full_del")
        self.assertEqual(val, (498, 10, (), 99, {"extra": 499}))
        self.assertEqual(seen, [(True, "generator")])

    def test_callkw_generator_dst_used_as_argument(self):
        def gen(k):
            yield k

        destroyed = []

        class Marker:
            def __del__(self):
                destroyed.append(True)

        def run(n=500):
            for i in range(n):
                g = Marker() if i == n - 1 else i
                g = gen(k=g)
            return g

        g = run()
        # Marker must still be alive inside the generator frame
        self.assertEqual(destroyed, [])
        val = next(g)
        self.assertIsInstance(val, Marker)
        del val, g
        self.assertEqual(destroyed, [True])


class TestItertoolsRepeatReprSnapshot(unittest.TestCase):
    """Opus Bug 5: repeat_repr() must snapshot ro->cnt before element repr."""

    def test_repeat_repr_advances_self(self):
        class E:
            def __repr__(self):
                next(r)
                return "E"

        r = repeat(E(), 5)
        self.assertEqual(repr(r), "repeat(E, 5)")
        self.assertEqual(repr(r), "repeat(E, 4)")
        self.assertEqual(len(list(r)), 3)

    def test_repeat_repr_exhausts_self(self):
        class E:
            def __repr__(self):
                try:
                    next(r)
                except StopIteration:
                    pass
                return "E"

        r = repeat(E(), 1)
        self.assertEqual(repr(r), "repeat(E, 1)")
        self.assertEqual(list(r), [])
        self.assertEqual(repr(r), "repeat(E, 0)")

    def test_repeat_repr_advances_multiple_times(self):
        class E:
            def __repr__(self):
                for _ in range(3):
                    next(r, None)
                return "E"

        r = repeat(E(), 5)
        self.assertEqual(repr(r), "repeat(E, 5)")
        self.assertEqual(repr(r), "repeat(E, 2)")
        self.assertEqual(repr(r), "repeat(E, 0)")

    def test_repeat_repr_unbounded(self):
        class E:
            def __repr__(self):
                next(r)
                return "E"

        r = repeat(E())
        self.assertEqual(repr(r), "repeat(E)")

    def test_repeat_repr_exception_propagates(self):
        class Boom:
            def __repr__(self):
                raise RuntimeError("repr boom")

        r = repeat(Boom(), 3)
        with self.assertRaisesRegex(RuntimeError, "repr boom"):
            repr(r)


if __name__ == "__main__":
    unittest.main()
