"""Iter 74A regression & contract tests for Round-23 Opus bugs (R23-01..06):

1. CRITICAL UAF / Double-Free + Leak on Resume.Poll/Warm f_locals injection (Opus R23-01):
   - jit_rejoin, _PyEval_JitDispatch, IR_JIT_EVENT_AT, IR_JIT_WARM_AT, and
     IR_JIT_SWITCH refuse to re-enter compiled code when _PyFRAME_F_DISTURBED
     is set on the frame, preventing DomOpt/RC word-2 uncounted-slot elisions
     from dropping Dup (UAF/double-free) or Close (object leak).

2. Trace-JIT Sunk Tuple Release-Only Snapshot Override (Opus R23-02):
   - sink.c + rewrite.c splice single-element/pre-drain release-only overrides
     in-place in descending tupledealloc (n-1..0) order and refuse to sink
     multi-element containers living in post-drain release lists, preserving
     reverse element order, relative peer teardown order, and no mid-tuple
     finalizer drain.

3. _PyNumber_BinaryAfterFirst Sequence Fallback After __class__ Swap (Opus R23-03):
   - Restores sq_concat / sq_repeat / sq_inplace_concat / sq_inplace_repeat
     fallbacks after a specialized left dunder swaps __class__ and returns
     NotImplemented.

4. call_item / call_ass_item Pre-Captured Value Slot Across __len__ (Opus R23-04):
   - _PyValue_SequenceGetItem and value_sequence_ass_item capture both C and
     value-slot function pointers from Py_TYPE(s) before invoking sq_length
     for negative indices, matching upstream when __len__ swaps __class__.

5. _PyDict_FromKeys Side-Effect-Free Presizing (Opus R23-05):
   - dict.fromkeys() and frozendict.fromkeys() only presize from exact built-in
     containers and never invoke user __len__ or __length_hint__ callbacks.

6. property.__init__ Cache Invalidation & Tier Parity (Opus R23-06):
   - property_init_impl invalidates non-static type caches before releasing the
     replaced prop_get, eliminating stale ATTR_PROPERTY getter caches, UAF on
     unreferenced old getters, and JIT vs Trace tier mismatches.
"""

import builtins
from collections import Counter, deque
import gc
import sys
import textwrap
import unittest
import weakref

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
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


class TestR23RejoinDisturbed(unittest.TestCase):
    """Opus R23-01: Resume.Poll & Resume.Warm f_locals injection UAF and leak."""

    def test_resume_poll_flocals_uaf_and_leak_in_process(self):
        class Obj:
            def __init__(self, tag):
                self.tag = tag

        def reader(n, a, b):
            if n < 0:
                z = n
            try:
                got = z
            except UnboundLocalError:
                return None
            return got

        def overwriter(n, a, b):
            if n < 0:
                x = n
                y = n
            x = n + 1
            y = x * 2
            return y

        for i in range(2500):
            reader(i, None, None)
            overwriter(i, None, None)

        injected = [0]
        leaked_refs = []

        def cb(phase, info):
            if phase != "stop":
                return
            fr = sys._getframe(1)
            code = fr.f_code
            if code is reader.__code__:
                loc = fr.f_locals
                if "z" not in loc and "got" not in loc:
                    loc["z"] = Obj(42)
                    injected[0] += 1
            elif code is overwriter.__code__:
                loc = fr.f_locals
                if "x" not in loc and "y" not in loc:
                    o1 = Obj(1)
                    o2 = Obj(2)
                    leaked_refs.append(weakref.ref(o1))
                    leaked_refs.append(weakref.ref(o2))
                    loc["x"] = o1
                    loc["y"] = o2

        gc.collect()
        old = gc.get_threshold()
        gc.callbacks.append(cb)
        gc.set_threshold(1, 1000, 1000)
        kept = []
        try:
            for i in range(120):
                r = reader(i, [[]], [[]])
                if r is not None:
                    kept.append(r)
                    _ = Obj(9999)
                self.assertEqual(overwriter(i, [[]], [[]]), (i + 1) * 2)
        finally:
            gc.set_threshold(*old)
            gc.callbacks.remove(cb)

        self.assertGreater(injected[0], 0)
        self.assertTrue(all(o.tag == 42 for o in kept))
        gc.collect()
        alive = sum(1 for r in leaked_refs if r() is not None)
        self.assertGreater(len(leaked_refs), 0)
        self.assertEqual(alive, 0)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_resume_poll_and_warm_all_modes(self):
        source = textwrap.dedent("""\
            import gc, sys, weakref

            class Obj:
                def __init__(self, tag):
                    self.tag = tag

            def reader(n, a, b):
                if n < 0:
                    z = n
                try:
                    got = z
                except UnboundLocalError:
                    return None
                return got

            def overwriter(n, a, b):
                if n < 0:
                    x = n
                    y = n
                x = n + 1
                y = x * 2
                return y

            for i in range(2500):
                reader(i, None, None)
                overwriter(i, None, None)

            injected = [0]
            refs = []

            def cb(phase, info):
                if phase != "stop":
                    return
                fr = sys._getframe(1)
                if fr.f_code is reader.__code__:
                    loc = fr.f_locals
                    if "z" not in loc and "got" not in loc:
                        loc["z"] = Obj(42)
                        injected[0] += 1
                elif fr.f_code is overwriter.__code__:
                    loc = fr.f_locals
                    if "x" not in loc and "y" not in loc:
                        o1, o2 = Obj(1), Obj(2)
                        refs.append(weakref.ref(o1))
                        refs.append(weakref.ref(o2))
                        loc["x"] = o1
                        loc["y"] = o2

            gc.collect()
            gc.freeze()
            old = gc.get_threshold()
            gc.callbacks.append(cb)
            gc.set_threshold(1, 1000, 1000)
            kept = []
            try:
                for i in range(100):
                    r = reader(i, [[]], [[]])
                    if r is not None:
                        kept.append(r)
                        _ = Obj(9999)
                    overwriter(i, [[]], [[]])
            finally:
                gc.set_threshold(*old)
                gc.callbacks.remove(cb)
            gc.collect()
            alive = sum(1 for ref in refs if ref() is not None)
            print(injected[0] > 0, all(o.tag == 42 for o in kept), len(refs) > 0, alive)
        """)
        _check_modes(self, source, expected="True True True 0")


class TestR23TraceSinkReleaseOnlyExit(unittest.TestCase):
    """Opus R23-02: Trace-JIT sink.c release-only snapshot override parity."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_sunk_tuple_release_only_order_peer_drain(self):
        source = textwrap.dedent("""\
            import weakref
            from collections import Counter

            log = []
            seen_peer_alive = []
            seen_outer_alive = []

            class Plain:
                pass

            class Track:
                def __init__(self, name):
                    self.name = name
                def __del__(self):
                    log.append(self.name)

            class Watcher:
                def __init__(self, ref, out):
                    self.ref = ref
                    self.out = out
                def __del__(self):
                    self.out.append(self.ref() is not None)

            def f_order(la, lb, lc, x_in):
                if False:
                    t = 0
                    y = 0
                y = x_in
                x_in = 0
                t = (la.pop(), lb.pop(), lc.pop())
                return 1

            def f_peer(u_in, la, lb, x_in):
                if False:
                    u = 0
                    t = 0
                    y = 0
                u = u_in
                u_in = 0
                y = x_in
                x_in = 0
                t = (la.pop(), lb.pop())
                return 1

            def f_peer_single(u_in, la, x_in):
                if False:
                    u = 0
                    t = 0
                    y = 0
                u = u_in
                u_in = 0
                y = x_in
                x_in = 0
                t = (1, la.pop(), 2)
                return 1

            def f_drain(la, lb, x_in):
                if False:
                    t = 0
                    y = 0
                y = x_in
                x_in = 0
                t = (la.pop(), lb.pop())
                return 1

            def run_order(la, lb, lc, lx):
                s = 0
                for _ in range(len(la)):
                    s += f_order(la, lb, lc, lx.pop())
                return s

            def run_peer(lu, la, lb, lx):
                s = 0
                for _ in range(len(la)):
                    s += f_peer(lu.pop(), la, lb, lx.pop())
                return s

            def run_peer_single(lu, la, lx):
                s = 0
                for _ in range(len(la)):
                    s += f_peer_single(lu.pop(), la, lx.pop())
                return s

            def run_drain(la, lb, lx):
                s = 0
                for _ in range(len(la)):
                    s += f_drain(la, lb, lx.pop())
                return s

            N = 2500
            def make(name):
                return [Track(name) if i < 50 else Plain() for i in range(N)]

            r1 = run_order(make("a"), make("b"), make("c"), make("x"))
            c1 = Counter(tuple(log[i:i + 4]) for i in range(0, len(log), 4))
            log.clear()

            r2 = run_peer(make("u"), make("a"), make("b"), make("x"))
            c2 = Counter(tuple(log[i:i + 4]) for i in range(0, len(log), 4))
            log.clear()

            r2s = run_peer_single(make("u"), make("a"), make("x"))
            c2s = Counter(tuple(log[i:i + 3]) for i in range(0, len(log), 3))
            log.clear()

            # Both directions: Watcher in slot 0 watching slot 1, AND Watcher in
            # slot 1 watching slot 0, PLUS outer y watching slot 0!
            la, lb, lx = [], [], []
            for i in range(N):
                if i < 25:
                    b = Plain()
                    a = Watcher(weakref.ref(b), seen_peer_alive)
                    x = Watcher(weakref.ref(a), seen_outer_alive)
                    la.append(a); lb.append(b); lx.append(x)
                    del a, b, x
                elif i < 50:
                    a = Plain()
                    b = Watcher(weakref.ref(a), seen_peer_alive)
                    x = Watcher(weakref.ref(a), seen_outer_alive)
                    la.append(a); lb.append(b); lx.append(x)
                    del a, b, x
                else:
                    la.append(Plain()); lb.append(Plain()); lx.append(Plain())
            r3 = run_drain(la, lb, lx)

            print("order:", r1, sorted(c1.items()))
            print("peer:", r2, sorted(c2.items()))
            print("peer1:", r2s, sorted(c2s.items()))
            print("drain_peer:", r3, sorted(Counter(seen_peer_alive).items()))
            print("drain_outer:", sorted(Counter(seen_outer_alive).items()))
        """)
        expected = "\n".join([
            "order: 2500 [(('x', 'c', 'b', 'a'), 50)]",
            "peer: 2500 [(('x', 'b', 'a', 'u'), 50)]",
            "peer1: 2500 [(('x', 'a', 'u'), 50)]",
            "drain_peer: 2500 [(False, 50)]",
            "drain_outer: [(True, 50)]",
        ])
        _check_modes(self, source, expected=expected)


class TestR23ObjectsSemantics(unittest.TestCase):
    """Opus R23-03, R23-04, R23-05, and R23-06."""

    def test_binary_after_first_sq_fallback_in_process(self):
        class B(list):
            pass

        class A(list):
            def __add__(self, other):
                self.__class__ = B
                return NotImplemented
            def __mul__(self, other):
                self.__class__ = B
                return NotImplemented
            def __iadd__(self, other):
                return NotImplemented
            def __imul__(self, other):
                return NotImplemented

        def do_add(x, y):
            return x + y

        def do_mul(x, n):
            return x * n

        def do_iadd(x, y):
            x += y
            return x

        def do_imul(x, n):
            x *= n
            return x

        for _ in range(1500):
            self.assertEqual(do_add(A([1, 2]), A([3])), [1, 2, 3])
            self.assertEqual(do_mul(A([1, 2]), 3), [1, 2, 1, 2, 1, 2])
            self.assertEqual(do_iadd(A([1, 2]), [3]), [1, 2, 3])
            self.assertEqual(do_imul(A([1, 2]), 3), [1, 2, 1, 2, 1, 2])

    def test_seq_call_item_swapped_type_in_process(self):
        calls = []

        class D2(deque):
            def __getitem__(self, i):
                calls.append(("get", i))
                return "D2.__getitem__"
            def __setitem__(self, i, v):
                calls.append(("set", i, v))
            def __delitem__(self, i):
                calls.append(("del", i))

        class D(deque):
            def __len__(self):
                self.__class__ = D2
                return 3

        g = D([10, 20, 30])
        self.assertEqual(g[-1], 30)
        a = D([10, 20, 30])
        a[-1] = 99
        self.assertEqual(list(a), [10, 20, 99])
        b = D([10, 20, 30])
        del b[-1]
        self.assertEqual(list(b), [10, 20])
        self.assertEqual(calls, [])

    def test_dict_fromkeys_no_length_hint_in_process(self):
        log = []

        class Base:
            def __iter__(self):
                log.append("iter")
                return iter(("a", "b"))

        class LenRaises(Base):
            def __len__(self):
                log.append("len")
                raise RuntimeError("len")

        class HintRaises(Base):
            def __length_hint__(self):
                log.append("hint")
                raise ValueError("hint")

        class HintNegative(Base):
            def __length_hint__(self):
                log.append("hint")
                return -5

        class HintWrongType(Base):
            def __length_hint__(self):
                log.append("hint")
                return "2"

        class LenOk(Base):
            def __len__(self):
                log.append("len")
                return 2

        types = [dict]
        if hasattr(builtins, "frozendict"):
            types.append(builtins.frozendict)

        for tp in types:
            for cls in (LenRaises, HintRaises, HintNegative, HintWrongType, LenOk):
                log.clear()
                self.assertEqual(dict(tp.fromkeys(cls(), 0)), {"a": 0, "b": 0})
                self.assertEqual(log, ["iter"])

    def test_property_reinit_invalidation_and_no_uaf_in_process(self):
        class C:
            @property
            def p(self):
                return "old"

        prop = C.__dict__["p"]

        def new(self):
            return "new"

        def read(o):
            return o.p

        def read_loop(o, n):
            r = None
            for _ in range(n):
                r = o.p
            return r

        c = C()
        for _ in range(3000):
            self.assertEqual(read(c), "old")
        self.assertEqual(read_loop(c, 3000), "old")

        # Intentionally do NOT hold a reference to old fget so old is freed
        # immediately on prop.__init__(new); specialized caches must not UAF.
        prop.__init__(new)
        gc.collect()
        self.assertEqual(getattr(c, "p"), "new")
        self.assertEqual(read(c), "new")
        self.assertEqual(read_loop(c, 50), "new")

        # Clearing fget with prop.__init__(None) must raise AttributeError.
        prop.__init__(None)
        gc.collect()
        with self.assertRaises(AttributeError):
            read(c)
        with self.assertRaises(AttributeError):
            read_loop(c, 5)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_property_reinit_all_modes(self):
        source = textwrap.dedent("""\
            import gc

            class C:
                @property
                def p(self):
                    return "old"

            prop = C.__dict__["p"]

            def new(self):
                return "new"

            def read(o):
                return o.p

            def read_loop(o, n):
                r = None
                for _ in range(n):
                    r = o.p
                return r

            c = C()
            for _ in range(5000):
                read(c)
            read_loop(c, 5000)

            prop.__init__(new)
            gc.collect()
            print("read:", read(c), "loop:", read_loop(c, 10), "getattr:", getattr(c, "p"))
        """)
        _check_modes(self, source, expected="read: new loop: new getattr: new")


if __name__ == "__main__":
    unittest.main()
