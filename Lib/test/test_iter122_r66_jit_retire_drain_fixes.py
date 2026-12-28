"""Regression tests for Round-66 JIT retire/drain code-lifetime & hardening fixes (Iter 122A)."""

import collections
import gc
import sys
import unittest
import weakref


def _spray_heap():
    """Allocate/free varied objects so freed PyCodeObject/_PyCodeExec memory is reused."""
    junk = [bytearray(256) for _ in range(128)]
    junk.extend([(i, f"spray_{i}") for i in range(128)])
    junk.clear()


class TestRetireDrainCodeLifetime(unittest.TestCase):
    """R66-N01 & whole-class audit: post-depart finalizers swapping fn.__code__."""

    def test_return_empty_inline_retire_code_swap_uaf(self):
        """Standard Return.Empty inline-retire drain guard (Neon R66-N01 repro)."""
        def make_fn(tag):
            ns = {}
            exec(f"def f(x): y = x; return ({tag!r}, y is not None)", ns)
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__
        orig_wref = weakref.ref(fn.__code__)

        # Warm up via C-level map() so no caller trace retains orig_code,
        # ensuring orig_code is freed immediately inside SwapCodeOnDel.__del__.
        collections.deque(map(fn, range(5000)), maxlen=0)

        dead_in_del = []

        class SwapCodeOnDel:
            def __del__(self):
                fn.__code__ = alt_code
                dead_in_del.append(orig_wref() is None)
                _spray_heap()

        res = fn(SwapCodeOnDel())
        self.assertEqual(res, ("orig", True))
        self.assertEqual(fn(1), ("alt", True))
        self.assertEqual(dead_in_del, [True])
        gc.collect()
        self.assertIsNone(orig_wref())

    def test_return_empty_multi_local_order_and_code_swap(self):
        """Verify reverse-slot finalizer order is preserved across code swap."""
        events = []

        def make_fn(tag):
            ns = {}
            exec(
                f"def f(a, b, c):\n"
                f"    r = ({tag!r}, a is not None, b is not None, c is not None)\n"
                f"    return r\n",
                ns,
            )
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(5000):
            self.assertEqual(fn(1, 2, 3), ("orig", True, True, True))

        class Tracked:
            def __init__(self, name, swap=False, peer_wref=None):
                self.name = name
                self.swap = swap
                self.peer_wref = peer_wref

            def __del__(self):
                alive = self.peer_wref() is not None if self.peer_wref else None
                events.append((self.name, alive))
                if self.swap:
                    fn.__code__ = alt_code
                    _spray_heap()

        a = Tracked("a")
        w_a = weakref.ref(a)
        b = Tracked("b", swap=True, peer_wref=w_a)
        w_b = weakref.ref(b)
        c = Tracked("c", swap=False, peer_wref=w_b)

        res = fn(a, b, c)
        del a, b, c
        # Drop our local references before calling fn so fn holds the sole refs.
        events.clear()
        a2 = Tracked("a")
        w_a2 = weakref.ref(a2)
        b2 = Tracked("b", swap=True, peer_wref=w_a2)
        w_b2 = weakref.ref(b2)
        c2 = Tracked("c", swap=False, peer_wref=w_b2)
        box = [a2, b2, c2]
        del a2, b2, c2
        fn = make_fn("orig")
        for _ in range(5000):
            fn(1, 2, 3)
        res = fn(box.pop(0), box.pop(0), box.pop(0))
        self.assertEqual(res, ("orig", True, True, True))
        self.assertEqual(fn(1, 2, 3), ("alt", True, True, True))
        # Reverse-slot teardown: c closes while b is alive, b closes while a is alive
        # and swaps fn.__code__, then a closes via _PyRop_RetireFixed.
        self.assertEqual(events, [("c", True), ("b", True), ("a", None)])

    def test_return_empty_moved_return_local_with_code_swap(self):
        """Moved return local must not be double-closed when another local swaps code."""
        def make_fn(tag):
            ns = {}
            exec(
                f"def f(x, keep):\n"
                f"    ret = ({tag!r}, keep)\n"
                f"    return ret\n",
                ns,
            )
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(5000):
            self.assertEqual(fn(1, 7), ("orig", 7))

        class SwapCodeOnDel:
            def __del__(self):
                fn.__code__ = alt_code
                _spray_heap()

        sentinel = object()
        res = fn(SwapCodeOnDel(), sentinel)
        self.assertEqual(res[0], "orig")
        self.assertIs(res[1], sentinel)
        self.assertEqual(fn(1, 9), ("alt", 9))

    def test_retire_drain_triggers_nested_jit_compile_and_reclaim(self):
        """Nested compilation/reclaim inside post-depart __del__ must keep unit live."""
        def make_fn(tag):
            ns = {}
            exec(f"def f(x): y = x; return ({tag!r}, y is not None)", ns)
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(5000):
            fn(1)

        class CompileOnDel:
            def __del__(self):
                fn.__code__ = alt_code
                _spray_heap()
                # Compile a fresh function inside the departure window so
                # _PyJit_Reclaim() runs while jit_departing is saved on the
                # parent activation.
                other = make_fn("nested")
                for _ in range(5000):
                    other(2)

        self.assertEqual(fn(CompileOnDel()), ("orig", True))
        self.assertEqual(fn(1), ("alt", True))

    def test_retire_drain_unraisable_exception_and_code_swap(self):
        """Exception raised inside post-depart __del__ after code swap is handled cleanly."""
        def make_fn(tag):
            ns = {}
            exec(f"def f(x): y = x; return ({tag!r}, y is not None)", ns)
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__
        for _ in range(5000):
            fn(1)

        caught = []
        old_hook = sys.unraisablehook
        sys.unraisablehook = lambda args: caught.append(args.exc_value)
        try:
            class BoomOnDel:
                def __del__(self):
                    fn.__code__ = alt_code
                    _spray_heap()
                    raise RuntimeError("del-boom")

            self.assertEqual(fn(BoomOnDel()), ("orig", True))
            self.assertEqual(fn(1), ("alt", True))
        finally:
            sys.unraisablehook = old_hook

        self.assertEqual(len(caught), 1)
        self.assertIsInstance(caught[0], RuntimeError)
        self.assertEqual(str(caught[0]), "del-boom")

    def test_tuple2_fast_return_inline_retire_code_swap_uaf(self):
        """2-tuple fast return path (t2_emit_inline_retire, Neon R66-N01b repro)."""
        def make_fn(tag):
            ns = {}
            exec(f"def f(x): z = len(str(x)); return ({tag!r}, z)", ns)
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        def caller(f, box):
            a, b = f(box.pop())
            return (a, b)

        for _ in range(5000):
            self.assertEqual(caller(fn, [1]), ("orig", 1))

        class SwapCodeOnDel:
            def __str__(self):
                return "abcd"

            def __del__(self):
                fn.__code__ = alt_code
                _spray_heap()

        self.assertEqual(caller(fn, [SwapCodeOnDel()]), ("orig", 4))
        self.assertEqual(caller(fn, [1]), ("alt", 1))

    def test_tuple2_fast_return_const_and_unpack_code_swap(self):
        """2-tuple const-return and unpack-return variants with code swap in __del__."""
        def make_const_fn(tag):
            ns = {}
            exec(f"def f(x): y = x; return ({tag!r}, 99)", ns)
            return ns["f"]

        def make_unpack_fn(tag):
            ns = {}
            exec(f"def f(x): t = ({tag!r}, x is not None); return t", ns)
            return ns["f"]

        for factory, expected_orig, expected_alt in (
            (make_const_fn, ("orig", 99), ("alt", 99)),
            (make_unpack_fn, ("orig", True), ("alt", True)),
        ):
            fn = factory("orig")
            alt_code = factory("alt").__code__

            def caller(f, box):
                a, b = f(box.pop())
                return (a, b)

            for _ in range(5000):
                self.assertEqual(caller(fn, [1]), expected_orig)

            class SwapCodeOnDel:
                def __del__(self):
                    fn.__code__ = alt_code
                    _spray_heap()

            self.assertEqual(caller(fn, [SwapCodeOnDel()]), expected_orig)
            self.assertEqual(caller(fn, [1]), expected_alt)

    def test_pea_scalarized_tuple_retire_code_swap(self):
        """PEA close-only stub / scalarized teardown before own.RetireFixed."""
        def make_fn(tag):
            ns = {}
            exec(
                f"def f(x, y):\n"
                f"    t = (x, 1)\n"
                f"    x = None\n"
                f"    z = y\n"
                f"    return ({tag!r}, t[1], z is not None)\n",
                ns,
            )
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(5000):
            self.assertEqual(fn(1, 2), ("orig", 1, True))

        class SwapCodeOnDel:
            def __del__(self):
                fn.__code__ = alt_code
                _spray_heap()

        self.assertEqual(fn(SwapCodeOnDel(), SwapCodeOnDel()), ("orig", 1, True))
        self.assertEqual(fn(0, 0), ("alt", 1, True))

    def test_pea_scalarized_instance_with_loop_retire_code_swap(self):
        """PEA scalarized instance retiring before C-call own.RetireFixed."""
        class Box:
            def __init__(self, v, k):
                self.v = v
                self.k = k

        def make_fn(tag):
            ns = {"Box": Box}
            exec(
                f"def f(x, a, b):\n"
                f"    s = 0\n"
                f"    for i in range(a):\n"
                f"        s += i\n"
                f"    o = Box(x, b)\n"
                f"    x = None\n"
                f"    return ({tag!r}, o.k, s)\n",
                ns,
            )
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(5000):
            self.assertEqual(fn(1, 3, 7), ("orig", 7, 3))

        class SwapCodeOnDel:
            def __del__(self):
                fn.__code__ = alt_code
                _spray_heap()

        self.assertEqual(fn(SwapCodeOnDel(), 3, 7), ("orig", 7, 3))
        self.assertEqual(fn(0, 3, 7), ("alt", 7, 3))

    def test_departed_frame_object_weakref_callback_code_swap(self):
        """Sibling UAF in frame_clear_except_code_impl / _PyFrame_ClearSlots."""
        refs = []

        def cb(_w):
            fn.__code__ = alt_code
            _spray_heap()

        def make_fn(tag):
            ns = {"sys": sys, "weakref": weakref, "refs": refs, "cb": cb}
            exec(
                f"def f(x):\n"
                f"    fr = sys._getframe()\n"
                f"    refs.append(weakref.ref(fr, cb))\n"
                f"    del fr\n"
                f"    return ({tag!r}, x)\n",
                ns,
            )
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(200):
            # Warm up without triggering cb yet
            pass
        self.assertEqual(fn(42), ("orig", 42))
        self.assertEqual(fn(42), ("alt", 42))

    def test_generator_return_and_close_code_swap(self):
        """Generator frame owns its code across __del__ swapping fn.__code__."""
        def make_gen(tag):
            ns = {}
            exec(
                f"def g(x):\n"
                f"    y = x\n"
                f"    yield ({tag!r}, y is not None)\n"
                f"    return {tag!r}\n",
                ns,
            )
            return ns["g"]

        gen_fn = make_gen("orig")
        alt_code = make_gen("alt").__code__

        class SwapCodeOnDel:
            def __del__(self):
                gen_fn.__code__ = alt_code
                _spray_heap()

        for _ in range(200):
            g = gen_fn(1)
            self.assertEqual(next(g), ("orig", True))
            with self.assertRaises(StopIteration) as cm:
                next(g)
            self.assertEqual(cm.exception.value, "orig")

        g = gen_fn(SwapCodeOnDel())
        self.assertEqual(next(g), ("orig", True))
        with self.assertRaises(StopIteration) as cm:
            next(g)
        self.assertEqual(cm.exception.value, "orig")
        del g
        gc.collect()

        g2 = gen_fn(1)
        self.assertEqual(next(g2), ("alt", True))
        g2.close()

    def test_exception_unwind_local_del_code_swap(self):
        """Exception unwind retiring a frame whose local __del__ swaps fn.__code__."""
        def make_fn(tag):
            ns = {}
            exec(
                f"def f(x, fail):\n"
                f"    y = x\n"
                f"    if fail:\n"
                f"        raise ValueError({tag!r})\n"
                f"    return ({tag!r}, y is not None)\n",
                ns,
            )
            return ns["f"]

        fn = make_fn("orig")
        alt_code = make_fn("alt").__code__

        for _ in range(5000):
            self.assertEqual(fn(1, False), ("orig", True))

        class SwapCodeOnDel:
            def __del__(self):
                fn.__code__ = alt_code
                _spray_heap()

        with self.assertRaises(ValueError) as cm:
            fn(SwapCodeOnDel(), True)
        self.assertEqual(cm.exception.args, ("orig",))
        self.assertEqual(fn(1, False), ("alt", True))


class TestR66OpusJitHardening(unittest.TestCase):
    """Targeted regression tests for R66 Opus surgical JIT hardening fixes."""

    def test_inlined_bound2_isinstance_and_append_fallback(self):
        """Exercise emit_bound2_call_fallback inside an inlined callee (site->ic != NULL)."""
        def callee_isinstance(x, cls):
            return isinstance(x, cls)

        def driver_isinstance(items, cls):
            out = 0
            for x in items:
                if callee_isinstance(x, cls):
                    out += 1
            return out

        for _ in range(200):
            self.assertEqual(driver_isinstance([1, "a", 2.0, 3], (int, str)), 3)

        class CustomMeta(type):
            def __instancecheck__(cls, inst):
                return inst == 99

        class Custom(metaclass=CustomMeta):
            pass

        self.assertEqual(driver_isinstance([1, 99, "a"], Custom), 1)

        def callee_append(seq, v):
            seq.append(v)

        def driver_append(seq, n):
            for i in range(n):
                callee_append(seq, i)

        buf = []
        for _ in range(200):
            buf.clear()
            driver_append(buf, 20)
            self.assertEqual(len(buf), 20)

        class FakeSeq:
            def __init__(self):
                self.items = []

            def append(self, v):
                self.items.append(v * 2)

        fs = FakeSeq()
        driver_append(fs, 5)
        self.assertEqual(fs.items, [0, 2, 4, 6, 8])

    def test_loop_with_cold_rejoin_and_post_loop_cold_edge(self):
        """Exercise dom.c mj_dom_loop_cold_effects hot-predecessor loop membership."""
        def loop_fn(xs, flag):
            acc = 0
            for x in xs:
                if x < 0:
                    acc += int(str(-x))
                else:
                    acc += x
            if flag:
                acc += len(xs)
            return acc

        for _ in range(200):
            self.assertEqual(loop_fn([1, 2, 3, 4], False), 10)
        self.assertEqual(loop_fn([1, -2, 3, -4], True), 14)


if __name__ == "__main__":
    unittest.main()
