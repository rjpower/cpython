"""Tests for Iter 26D:
- layouts.rop alloc field cleanup in special_alloc.c
- Lowering MJ_TERM_{TAKE_ARGS,SPEND_ARGS,ALLOC_INIT} out of x86_64/method.c
- AttrWrite.Slot support in MJ_INL_INIT and fast fixed-size __slots__ allocation
"""

from dataclasses import dataclass
import gc
import os
import subprocess
import sys
import tracemalloc
import unittest
import weakref


class Vec3:
    __slots__ = ("x", "y", "z")

    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def sub(self, other):
        return Vec3(self.x - other.x, self.y - other.y, self.z - other.z)

    def scale(self, s):
        return Vec3(self.x * s, self.y * s, self.z * s)

    def dot(self, other):
        return self.x * other.x + self.y * other.y + self.z * other.z

    def set_x(self, v):
        self.x = v


@dataclass(slots=True)
class Point3D:
    x: float
    y: float
    z: float


class TestSlotsInlInit(unittest.TestCase):
    def test_vec3_inlining_and_nested_call_init(self):
        code = """
class Vec3:
    __slots__ = ("x", "y", "z")
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z
    def sub(self, other):
        return Vec3(self.x - other.x, self.y - other.y, self.z - other.z)
    def scale(self, s):
        return Vec3(self.x * s, self.y * s, self.z * s)
    def dot(self, other):
        return self.x * other.x + self.y * other.y + self.z * other.z

def make_vec(x, y, z):
    return Vec3(x, y, z)

def step(a, b, s):
    d = a.sub(b)
    v = d.scale(s)
    return v.dot(d)

a = Vec3(3.0, 4.0, 5.0)
b = Vec3(1.0, 2.0, 3.0)
acc = 0.0
for i in range(20000):
    acc += step(a, b, 0.5)
    mv = make_vec(1.0, 2.0, 3.0)
    acc += mv.x - mv.x
assert abs(acc - 20000.0 * 6.0) < 1e-6, acc
print("OK")
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "off"
        res = subprocess.run(
            [sys.executable, "-X", "method_dump=inline", "-c", code],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stdout.strip(), "OK")
        self.assertIn("make_vec", res.stderr)
        self.assertIn("-> Vec3.__init__", res.stderr)
        self.assertIn("step", res.stderr)
        self.assertIn("-> Vec3.sub", res.stderr)
        self.assertIn("depth=2", res.stderr)

    def test_dataclass_slots(self):
        def make_and_sum(n):
            total = 0.0
            for i in range(n):
                p = Point3D(float(i), float(i + 1), float(i + 2))
                total += p.x + p.y + p.z
            return total

        self.assertEqual(make_and_sum(3000), sum(3.0 * i + 3.0 for i in range(3000)))

    def test_empty_and_large_slots(self):
        class EmptySlots:
            __slots__ = ()

            def __init__(self):
                pass

        class BigSlots:
            __slots__ = tuple(f"f{i}" for i in range(20))

            def __init__(self, v):
                self.f0 = v
                self.f19 = v + 1

        def run(n):
            acc = 0
            for i in range(n):
                e = EmptySlots()
                b = BigSlots(i)
                acc += b.f0 + b.f19 + (1 if type(e) is EmptySlots else 0)
            return acc

        self.assertEqual(run(2500), sum(2 * i + 2 for i in range(2500)))

    def test_inherited_slots(self):
        class Base:
            __slots__ = ("x",)

            def __init__(self, x):
                self.x = x

        class Child(Base):
            __slots__ = ("y", "z")

            def __init__(self, x, y, z):
                self.x = x
                self.y = y
                self.z = z

        def run(n):
            acc = 0
            for i in range(n):
                c = Child(i, i + 1, i + 2)
                acc += c.x + c.y + c.z
            return acc

        self.assertEqual(run(3000), sum(3 * i + 3 for i in range(3000)))

    def test_slots_with_dict_and_weakref(self):
        class WithDict:
            __slots__ = ("x", "__dict__")

            def __init__(self, x, extra):
                self.x = x
                self.extra = extra

        class WithWeakref:
            __slots__ = ("x", "__weakref__")

            def __init__(self, x):
                self.x = x

        def run_dict(n):
            acc = 0
            for i in range(n):
                o = WithDict(i, i * 2)
                acc += o.x + o.extra
            return acc

        def run_weak(n):
            acc = 0
            last_ref = None
            for i in range(n):
                o = WithWeakref(i)
                r = weakref.ref(o)
                acc += r().x
                last_ref = r
            return acc, last_ref

        self.assertEqual(run_dict(2500), sum(3 * i for i in range(2500)))
        acc, ref = run_weak(2500)
        self.assertEqual(acc, sum(range(2500)))
        gc.collect()
        self.assertIsNone(ref())

    def test_slots_custom_new_not_bypassed(self):
        calls = 0

        class CustomNew:
            __slots__ = ("x",)

            def __new__(cls, x):
                nonlocal calls
                calls += 1
                obj = super().__new__(cls)
                return obj

            def __init__(self, x):
                self.x = x + 10

        def run(n):
            acc = 0
            for i in range(n):
                o = CustomNew(i)
                acc += o.x
            return acc

        self.assertEqual(run(2500), sum(i + 10 for i in range(2500)))
        self.assertEqual(calls, 2500)

    def test_slots_custom_del_runs(self):
        deleted = 0

        class WithDel:
            __slots__ = ("x", "y")

            def __init__(self, x, y):
                self.x = x
                self.y = y

            def __del__(self):
                nonlocal deleted
                deleted += 1

        def run(n):
            acc = 0
            for i in range(n):
                o = WithDel(i, i + 1)
                acc += o.x + o.y
            return acc

        self.assertEqual(run(2500), sum(2 * i + 1 for i in range(2500)))
        gc.collect()
        self.assertEqual(deleted, 2500)

    def test_slots_raise_mid_init_no_leak(self):
        alive = 0

        class Payload:
            def __init__(self, v):
                nonlocal alive
                alive += 1
                self.v = v

            def __del__(self):
                nonlocal alive
                alive -= 1

        class Partial:
            __slots__ = ("a", "b", "c")

            def __init__(self, v, fail):
                self.a = Payload(v)
                if fail:
                    raise ValueError("mid-init")
                self.b = Payload(v + 1)
                self.c = v + 2

        def run(n):
            ok = 0
            errs = 0
            for i in range(n):
                try:
                    p = Partial(i, (i % 7) == 0)
                    ok += p.a.v + p.b.v + p.c
                except ValueError:
                    errs += 1
            return ok, errs

        ok, errs = run(2800)
        gc.collect()
        self.assertEqual(errs, 400)
        self.assertGreater(ok, 0)
        self.assertEqual(alive, 0)

    def test_slots_init_non_none_return_raises(self):
        class BadInit:
            __slots__ = ("x",)

            def __init__(self, x, bad):
                self.x = x
                if bad:
                    return 42

        def run(n):
            acc = 0
            for i in range(n):
                o = BadInit(i, False)
                acc += o.x
            return acc

        self.assertEqual(run(2500), sum(range(2500)))
        with self.assertRaises(TypeError):
            BadInit(1, True)

    def test_slots_setter_and_self_cycle_gc(self):
        deleted = 0

        class Node:
            __slots__ = ("val", "next")

            def __init__(self, val):
                self.val = val
                self.next = None

            def set_next(self, nxt):
                self.next = nxt

            def link_self(self):
                self.next = self

            def __del__(self):
                nonlocal deleted
                deleted += 1

        def run(n):
            acc = 0
            for i in range(n):
                a = Node(i)
                b = Node(i + 1)
                a.set_next(b)
                b.set_next(a)
                acc += a.next.val
            return acc

        self.assertEqual(run(2000), sum(i + 1 for i in range(2000)))
        gc.collect()
        self.assertEqual(deleted, 4000)

        # Self-assignment aliasing test (obj_slot == val_slot)
        deleted = 0
        for i in range(500):
            n = Node(i)
            n.link_self()
            self.assertIs(n.next, n)
        del n
        gc.collect()
        self.assertEqual(deleted, 500)

    def test_slots_settrace_and_monkeypatch_and_tracemalloc(self):
        class Box:
            __slots__ = ("x",)

            def __init__(self, x):
                self.x = x

        def make(n):
            acc = 0
            for i in range(n):
                acc += Box(i).x
            return acc

        # Warm up JIT
        self.assertEqual(make(3000), sum(range(3000)))

        # Trace must observe __init__ calls
        events = []

        def tracer(frame, event, arg):
            if event == "call" and frame.f_code.co_name == "__init__":
                events.append(frame.f_code.co_qualname)
            return tracer

        sys.settrace(tracer)
        try:
            self.assertEqual(make(5), 10)
        finally:
            sys.settrace(None)
        self.assertEqual(len(events), 5)

        # tracemalloc hooks _PyRuntime.allocators.standard.obj.malloc -> slow path
        tracemalloc.start()
        try:
            self.assertEqual(make(200), sum(range(200)))
        finally:
            tracemalloc.stop()

        # Monkeypatch __init__ -> version guard invalidates inlined init
        def new_init(self, x):
            self.x = x * 10

        Box.__init__ = new_init
        self.assertEqual(make(100), sum(i * 10 for i in range(100)))


class TestHelperTerminatorsAndAllocPaths(unittest.TestCase):
    def test_high_arity_take_and_spend_args(self):
        # >8 positional args exercises MJ_TERM_TAKE_ARGS -> frame.TakeCallArgs
        # and MJ_TERM_SPEND_ARGS -> frame.SpendArgs with temp + local args.
        closed = 0

        class Arg:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                nonlocal closed
                closed += 1

        def sum12(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11):
            return (
                a0.v + a1.v + a2.v + a3.v + a4 + a5
                + a6 + a7 + a8 + a9 + a10 + a11
            )

        def driver(n):
            acc = 0
            for i in range(n):
                loc = Arg(i)
                acc += sum12(
                    loc, Arg(i + 1), Arg(i + 2), Arg(i + 3),
                    4, 5, 6, 7, 8, 9, 10, 11,
                )
            return acc

        expected = sum(4 * i + 6 + sum(range(4, 12)) for i in range(2500))
        self.assertEqual(driver(2500), expected)
        gc.collect()
        self.assertEqual(closed, 2500 * 4)

    def test_freelist_and_mimalloc_alloc_paths(self):
        def run(n):
            acc = 0
            for i in range(n):
                lst0 = []
                lst3 = [i, i + 1, i + 2]
                d = {}
                s = set()
                t1 = f"k{i}" + "_tail"
                t2 = "abcdefghij" + f"_{i:06d}"
                pair = (i, i + 1)
                a, b = pair
                acc += len(lst0) + len(lst3) + len(d) + len(s) + len(t1) + len(t2) + a + b
            return acc

        got = run(3000)
        gc.collect()
        self.assertGreater(got, 0)


if __name__ == "__main__":
    unittest.main()
