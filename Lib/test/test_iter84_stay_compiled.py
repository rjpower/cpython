"""Tests for Iter 84 Track 84A (Layer 2A: Staying Inside Compiled Code).

Covers:
1. C -> fast_entry native bridge (_PyMethodTarget_EnterFastFromC) via
   sorted/min/max(key=...), isinstance/__instancecheck__, __hash__/__eq__,
   vectorcall callbacks, exceptions, finalizer drain, monitoring/tracing, and
   deep C+Python recursion.
2. Strong-typed MJFastCallPostKind unification:
   - Call.Init (normal None, non-None TypeError, raising, finalizer drain,
     closures, local/temp receivers).
   - GetAttr.Property (local & temporary receivers, raising, nested,
     finalizer drain, dynamic mutation).
   - Call.PolyExact (functions, bound methods, mixed, weakrefs, bailout).
   - Closures, Call.BoundGeneral, CallKw.BoundMethod, exact-tuple CallEx.Py.
3. Megamorphic Call.Generic Python fast-call path (7+ classes, bound methods,
   free functions, mixed C callables, defaults, mutations, exceptions).
4. Polymorphic MJ_PIC_PROPERTY mixed with slots, __dict__, memoized_property
   (non-data descriptor), and custom __getattr__ fallback.
5. Recursive fast_call stack-limit handling and live-ancestor retired-unit
   safety in may_run()/reclaim().
"""

import functools
import gc
import sys
import unittest
import weakref


class _FinalizerBox:
    """Object whose __del__ records finalization to trigger MJ_BAIL_FAST_DRAIN_1."""

    def __init__(self, log, tag):
        self.log = log
        self.tag = tag

    def __del__(self):
        self.log.append(self.tag)


class TestCBridgeFastEntry(unittest.TestCase):
    """Deliverable 1: C -> fast_entry bridge (_PyMethodTarget_EnterFastFromC)."""

    def test_sorted_min_max_key_callbacks(self):
        def key_fn(x):
            return (x * 7) % 19

        def run(items):
            a = sorted(items, key=key_fn)
            b = min(items, key=key_fn)
            c = max(items, key=key_fn)
            dup = list(items)
            dup.sort(key=key_fn)
            return a, b, c, dup

        data = list(range(40))
        expected = sorted(data, key=key_fn)
        expected_min = min(data, key=key_fn)
        expected_max = max(data, key=key_fn)
        for _ in range(40):
            a, b, c, dup = run(data)
            self.assertEqual(a, expected)
            self.assertEqual(dup, expected)
            self.assertEqual(b, expected_min)
            self.assertEqual(c, expected_max)

    def test_hash_eq_and_isinstance_callbacks(self):
        class Key:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

            def __hash__(self):
                return (self.v * 2654435761) & 0xFFFFFFFF

            def __eq__(self, other):
                if isinstance(other, Key):
                    return self.v == other.v
                return NotImplemented

        class EvenMeta(type):
            def __instancecheck__(cls, inst):
                return isinstance(inst, Key) and (inst.v & 1) == 0

        class EvenKey(metaclass=EvenMeta):
            pass

        def workload():
            d = {}
            keys = [Key(i) for i in range(30)]
            for k in keys:
                d[k] = k.v * 3
            total = 0
            evens = 0
            for i in range(30):
                probe = Key(i)
                total += d[probe]
                if isinstance(probe, EvenKey):
                    evens += 1
            return total, evens

        for _ in range(40):
            total, evens = workload()
            self.assertEqual(total, sum(i * 3 for i in range(30)))
            self.assertEqual(evens, 15)

    def test_vectorcall_map_filter_reduce(self):
        def add_two(a, b):
            return a + b

        def is_odd(x):
            return (x & 1) == 1

        def run(xs, ys):
            m = list(map(add_two, xs, ys))
            f = list(filter(is_odd, m))
            r = functools.reduce(add_two, f, 0)
            return r

        xs = list(range(30))
        ys = [i * 2 + 1 for i in range(30)]
        for _ in range(40):
            self.assertEqual(run(xs, ys), sum(a + b for a, b in zip(xs, ys) if (a + b) & 1))

    def test_c_bridge_exception_and_drain(self):
        log = []

        def key_with_drain(x):
            _tmp = _FinalizerBox(log, x)
            del _tmp
            if x == 17:
                raise ValueError("boom-17")
            return -x

        # Warm up without raising
        for _ in range(40):
            res = sorted(range(10), key=key_with_drain)
            self.assertEqual(res, list(range(9, -1, -1)))
        self.assertGreater(len(log), 0)

        # Now trigger exception inside C-invoked fast_entry callee
        with self.assertRaisesRegex(ValueError, "boom-17"):
            sorted(range(20), key=key_with_drain)

    def test_c_bridge_deep_recursion(self):
        def rec_key(x):
            if x <= 0:
                return 0
            return sorted([x - 1], key=rec_key)[0] + 1

        # Exceeds MJ_FAST_CALL_MAX_DEPTH (24) cleanly via fallback
        for _ in range(20):
            self.assertEqual(rec_key(35), 35)

    def test_c_bridge_monitoring_mid_call(self):
        events = []
        tool_id = sys.monitoring.DEBUGGER_ID

        def key_fn(x):
            if x == 15 and not events:
                sys.monitoring.use_tool_id(tool_id, "test_iter84")
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.PY_RETURN,
                    lambda code, off, val: events.append(val),
                )
                sys.monitoring.set_events(tool_id, sys.monitoring.events.PY_RETURN)
            return -x

        try:
            for _ in range(40):
                self.assertEqual(sorted(range(10), key=key_fn), list(range(9, -1, -1)))
            self.assertEqual(sorted(range(20), key=key_fn), list(range(19, -1, -1)))
            self.assertGreater(len(events), 0)
        finally:
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.PY_RETURN, None)
            if sys.monitoring.get_tool(tool_id) == "test_iter84":
                sys.monitoring.free_tool_id(tool_id)


class TestFastCallPostKind(unittest.TestCase):
    """Deliverable 2: MJFastCallPostKind (Init, Property, PolyExact, Closures, CallEx)."""

    def test_call_init_normal_error_raise_drain_closure(self):
        destroyed = []
        drain_log = []

        class Good:
            def __init__(self, x, y=1):
                self.x = x
                self.y = y
                self.total = x + y

        class BadReturn:
            def __init__(self, x):
                self.x = x
                return x  # non-None!

            def __del__(self):
                destroyed.append(self.x)

        class RaisingInit:
            def __init__(self, x):
                self.x = x
                if x < 0:
                    raise RuntimeError(f"neg {x}")

        class DrainingInit:
            def __init__(self, x, bad=False):
                self.x = x
                tmp = _FinalizerBox(drain_log, x)
                del tmp
                if bad:
                    return 123

        offset = 100

        class ClosureInit:
            def __init__(self, x):
                self.v = x + offset

        def make_good(n):
            acc = 0
            for i in range(n):
                g = Good(i, i + 1)
                acc += g.total + Good(i).total
            return acc

        def make_closure(n):
            return sum(ClosureInit(i).v for i in range(n))

        def make_draining(n):
            return sum(DrainingInit(i).x for i in range(n))

        for _ in range(40):
            self.assertEqual(make_good(20), sum((2 * i + 1) + (i + 1) for i in range(20)))
            self.assertEqual(make_closure(20), sum(i + 100 for i in range(20)))
            self.assertEqual(make_draining(10), sum(range(10)))
        self.assertGreater(len(drain_log), 0)

        # Non-None return raises TypeError cleanly (including inside compiled caller)
        def call_bad(x):
            return BadReturn(x)

        for i in range(40):
            with self.assertRaisesRegex(TypeError, r"__init__\(\) should return None, not 'int'"):
                call_bad(i)
        gc.collect()
        self.assertEqual(len(destroyed), 40)

        # Non-None return + finalizer drain still raises TypeError
        def call_drain_bad(x):
            return DrainingInit(x, True)

        for i in range(40):
            with self.assertRaisesRegex(TypeError, r"__init__\(\) should return None, not 'int'"):
                call_drain_bad(i)

        # Raising __init__ propagates cleanly
        def call_raise(x):
            return RaisingInit(x)

        for i in range(40):
            self.assertEqual(call_raise(i).x, i)
        with self.assertRaisesRegex(RuntimeError, "neg -5"):
            call_raise(-5)

    def test_getattr_property_local_temp_nested_drain_raise(self):
        drain_log = []

        class Leaf:
            def __init__(self, v):
                self._v = v

            @property
            def val(self):
                return self._v * 2

            @property
            def draining(self):
                tmp = _FinalizerBox(drain_log, self._v)
                del tmp
                return self._v + 1

            @property
            def boom(self):
                if self._v < 0:
                    raise KeyError("bad-prop")
                return self._v

        class Wrapper:
            def __init__(self, leaf):
                self._leaf = leaf

            @property
            def inner(self):
                return self._leaf

        def make_leaf(i):
            return Leaf(i)

        def read_all(n):
            s = 0
            for i in range(n):
                obj = Leaf(i)
                w = Wrapper(obj)
                # Local receiver, temporary expression receiver, nested property, draining property
                s += obj.val + make_leaf(i).val + w.inner.val + obj.draining + obj.boom
            return s

        for _ in range(40):
            expected = sum(2 * i + 2 * i + 2 * i + (i + 1) + i for i in range(15))
            self.assertEqual(read_all(15), expected)
        self.assertGreater(len(drain_log), 0)

        def read_boom(obj):
            return obj.boom

        for i in range(40):
            self.assertEqual(read_boom(Leaf(i)), i)
        with self.assertRaises(KeyError):
            read_boom(Leaf(-1))

        # Dynamic property mutation invalidates direct fast_call cache
        class MutableProp:
            def __init__(self, v):
                self._v = v

            @property
            def p(self):
                return self._v + 1

        def read_mut(o):
            return o.p

        inst = MutableProp(10)
        for _ in range(40):
            self.assertEqual(read_mut(inst), 11)
        MutableProp.p = property(lambda self: self._v + 99)
        for _ in range(10):
            self.assertEqual(read_mut(inst), 109)

    def test_call_poly_exact_functions_and_bound_methods(self):
        def f1(x):
            return x + 1

        def f2(x):
            return x * 2

        def f3(x):
            return x - 3

        class A:
            def __init__(self, k):
                self.k = k

            def m(self, x):
                return x + self.k

        class B:
            def __init__(self, k):
                self.k = k

            def m(self, x):
                return x * self.k

        def call_poly(fns, x):
            acc = 0
            for fn in fns:
                acc += fn(x)
            return acc

        a = A(10)
        b = B(3)
        # 2-way functions, 2-way bound methods, 4-way mixed, plus weakref-bearing method
        fn_groups = [
            [f1, f2],
            [a.m, b.m],
            [f1, a.m, f2, b.m],
        ]
        for _ in range(40):
            self.assertEqual(call_poly(fn_groups[0], 5), 6 + 10)
            self.assertEqual(call_poly(fn_groups[1], 5), 15 + 15)
            self.assertEqual(call_poly(fn_groups[2], 5), 6 + 15 + 10 + 15)

        # Weakref-bearing bound method + 5th unseen callee bailout
        bm = a.m
        ref = weakref.ref(bm)
        self.assertIs(ref(), bm)
        self.assertEqual(call_poly([f1, bm, f2, b.m, f3], 5), 6 + 15 + 10 + 15 + 2)

    def test_closures_bound_general_callkw_callex(self):
        def make_adder(base):
            total = base

            def add(x):
                nonlocal total
                total += x
                return total

            return add

        class Service:
            def __init__(self, bias):
                self.bias = bias

            def compute(self, a, b=2, *, scale=1):
                return (a + b + self.bias) * scale

            def var_sum(self, a, b, c):
                return self.bias + a + b + c

        def call_closure(fn):
            s = 0
            for i in range(10):
                s += fn(i)
            return s

        def call_kw_and_general(svc):
            s = 0
            for i in range(10):
                s += svc.compute(i)
                s += svc.compute(i, 5)
                s += svc.compute(i, scale=3)
                s += svc.compute(a=i, b=4, scale=2)
            return s

        def call_ex(fn, args):
            return fn(*args)

        def call_ex_kw(fn, args, kw):
            return fn(*args, **kw)

        def plain_sum(a, b, c):
            return a + b + c

        class TupleSub(tuple):
            pass

        svc = Service(7)
        for _ in range(40):
            adder = make_adder(10)
            self.assertEqual(call_closure(adder), sum(10 + sum(range(i + 1)) for i in range(10)))
            expected_kw = sum(
                (i + 2 + 7) + (i + 5 + 7) + (i + 2 + 7) * 3 + (i + 4 + 7) * 2
                for i in range(10)
            )
            self.assertEqual(call_kw_and_general(svc), expected_kw)
            self.assertEqual(call_ex(plain_sum, (1, 2, 3)), 6)
            self.assertEqual(call_ex(svc.var_sum, (1, 2, 3)), 13)
            # Fallbacks: list, tuple subclass, kwargs
            self.assertEqual(call_ex(plain_sum, [4, 5, 6]), 15)
            self.assertEqual(call_ex(plain_sum, TupleSub((2, 3, 4))), 9)
            self.assertEqual(call_ex_kw(svc.compute, (3,), {"scale": 4}), (3 + 2 + 7) * 4)

        with self.assertRaises(TypeError):
            call_ex(plain_sum, (1, 2))
        with self.assertRaises(TypeError):
            svc.compute(1, unknown=2)


class TestMegamorphicGenericAndPicProperty(unittest.TestCase):
    """Deliverables 3 & 4: Megamorphic Call.Generic + MJ_PIC_PROPERTY."""

    def test_megamorphic_call_generic_many_classes(self):
        classes = []
        for idx in range(8):
            def make_cls(k):
                class C:
                    def __init__(self, base):
                        self.base = base

                    def run(self, x, y=1):
                        return self.base + x * (k + 1) + y
                C.__name__ = f"Mega{k}"
                return C
            classes.append(make_cls(idx))

        def free_fn(x, y=1):
            return x * 10 + y

        def make_closure(k):
            def cl(x, y=1):
                return x + y + k
            return cl

        callables = [cls(i * 10).run for i, cls in enumerate(classes)]
        callables.append(free_fn)
        callables.append(make_closure(5))

        def dispatch_mega(fns, x):
            acc = 0
            for fn in fns:
                acc += fn(x)
            return acc

        expected = sum(i * 10 + 4 * (i + 1) + 1 for i in range(8)) + (40 + 1) + (4 + 1 + 5)
        for _ in range(50):
            self.assertEqual(dispatch_mega(callables, 4), expected)

        # Mix in a C builtin callable and a raising Python callable
        def boom(x):
            raise ZeroDivisionError("mega-boom")

        self.assertEqual(dispatch_mega([abs, free_fn, callables[0]], -3), 3 + (-29) + (0 - 3 + 1))
        with self.assertRaisesRegex(ZeroDivisionError, "mega-boom"):
            dispatch_mega([callables[0], boom], 2)

        # Dynamic __defaults__ mutation invalidates func_call_meta cleanly
        def dyn(x, y=10):
            return x + y

        def call_one(fn, x):
            return fn(x)

        for _ in range(40):
            self.assertEqual(call_one(dyn, 5), 15)
        dyn.__defaults__ = (100,)
        for _ in range(10):
            self.assertEqual(call_one(dyn, 5), 105)

    def test_mj_pic_property_mixed_with_slots_dict_memoized_getattr(self):
        class memoized_property:
            """Non-data descriptor (no __set__/__delete__) that materializes __dict__."""

            def __init__(self, fget):
                self.fget = fget
                self.__name__ = fget.__name__

            def __get__(self, obj, cls=None):
                if obj is None:
                    return self
                val = self.fget(obj)
                setattr(obj, self.__name__, val)
                return val

        class PropA:
            def __init__(self, v):
                self._v = v

            @property
            def val(self):
                return self._v * 2

        class PropB:
            __slots__ = ("_v",)

            def __init__(self, v):
                self._v = v

            @property
            def val(self):
                return self._v * 3 + 1

        class Slotted:
            __slots__ = ("val",)

            def __init__(self, v):
                self.val = v * 4

        class PlainDict:
            def __init__(self, v):
                self.val = v * 5

        class Memoized:
            calls = 0

            def __init__(self, v):
                self._v = v

            @memoized_property
            def val(self):
                Memoized.calls += 1
                return self._v * 6

        class FallbackGetAttr:
            def __init__(self, v):
                self._v = v

            @property
            def val(self):
                raise AttributeError("delegate to __getattr__")

            def __getattr__(self, name):
                if name == "val":
                    return self._v * 7
                raise AttributeError(name)

        def sum_vals(objs):
            s = 0
            for o in objs:
                s += o.val
            return s

        # Test 3-way polymorphic PIC: PropA + PropB + Slotted (all fast)
        fast_objs = [PropA(10), PropB(10), Slotted(10)]
        for _ in range(50):
            self.assertEqual(sum_vals(fast_objs), 20 + 31 + 40)

        # Test mixed PIC with PlainDict + Memoized (non-data descriptor) + FallbackGetAttr
        m = Memoized(10)
        mixed = [PropA(10), Slotted(10), PlainDict(10), m, FallbackGetAttr(10)]
        for _ in range(50):
            self.assertEqual(sum_vals(mixed), 20 + 40 + 50 + 60 + 70)
        self.assertEqual(Memoized.calls, 1)


class TestRecursionAndLiveAncestorReclamation(unittest.TestCase):
    """Deliverable 4B: recursion limits + may_run()/reclaim() live-ancestor safety."""

    def test_recursive_fast_call_depth_and_recursion_error(self):
        def fact_sum(n):
            if n <= 0:
                return 0
            return n + fact_sum(n - 1)

        def mutual_a(n):
            if n <= 0:
                return 1
            return 1 + mutual_b(n - 1)

        def mutual_b(n):
            if n <= 0:
                return 1
            return 1 + mutual_a(n - 1)

        # Exceeds MJ_FAST_CALL_MAX_DEPTH (24) both directly and mutually
        for _ in range(25):
            self.assertEqual(fact_sum(60), 60 * 61 // 2)
            self.assertEqual(mutual_a(50), 51)

        def infinite(n):
            return infinite(n + 1) + 1

        with self.assertRaises(RecursionError):
            infinite(0)

    def test_live_ancestor_retired_unit_not_reclaimed(self):
        """Force JIT unit retirement/GC while ancestor is live on native C stack."""
        tool_id = sys.monitoring.DEBUGGER_ID

        def trigger_reclaim(ns, depth):
            if depth < 0:
                return 0
            if depth > 0:
                return ns["ancestor"](depth - 1)
            # Clear external references to ancestor function, toggle monitoring to
            # force unit invalidation/superseding, and run full GC while ancestor's
            # native fast_call frame is still active on the C call stack!
            ns.pop("ancestor", None)
            sys.monitoring.use_tool_id(tool_id, "test_iter84_reclaim")
            sys.monitoring.set_events(tool_id, sys.monitoring.events.PY_START)
            gc.collect()
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.free_tool_id(tool_id)
            gc.collect()
            return 42

        src = (
            "def ancestor(depth):\n"
            "    x = depth + 1\n"
            "    res = trigger_reclaim(ns, depth)\n"
            "    return res + x\n"
        )
        try:
            for _ in range(15):
                ns = {"trigger_reclaim": trigger_reclaim}
                ns["ns"] = ns
                exec(src, ns)
                fn = ns["ancestor"]
                # Warm up ancestor so it compiles a fast_entry unit
                for _w in range(40):
                    self.assertEqual(fn(-1), 0)
                # Run with depth=5 to create nested live native fast_call frames
                # and trigger retirement + GC at the leaf!
                res = fn(5)
                del fn
                self.assertEqual(res, 42 + sum(range(1, 7)))
        finally:
            if sys.monitoring.get_tool(tool_id) == "test_iter84_reclaim":
                sys.monitoring.set_events(tool_id, 0)
                sys.monitoring.free_tool_id(tool_id)


if __name__ == "__main__":
    unittest.main()
