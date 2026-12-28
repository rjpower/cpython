"""Regression tests for Iter 122 Track 122B (Round-66 Opus Bugs 3, 4, 5, 6).

Covers:
1. Objects/weakrefobject.c (R66 Opus Bug 3 — CRITICAL):
   - Legacy / shared-GIL subinterpreters share the main interpreter's
     out-of-line managed weakref table so deallocating a shared heap object
     in a subinterpreter clears main/peer weakrefs and fires callbacks
     instead of leaving dangling pointers (UAF / SIGSEGV).
   - Isolated per-interpreter-GIL subinterpreters keep their own table.
2. Python/finalizer_queue.c (R66 Opus Bug 4 — HIGH):
   - run_finalize() (from_dealloc) and DYING_CALL_MARKER skip finalization /
     deferred tp_del if an object was rescued while waiting in the queue
     (Py_REFCNT > 1 or immortal), leaving _PyGC_FINALIZED unset so __del__
     runs once when the rescued object actually dies.
3. Objects/frame_jump.c + Objects/frameobject.c (R66 Opus Bug 5 — MEDIUM):
   - f_lineno jumps on generators/coroutines suspended in yield from / await
     (FRAME_SUSPENDED_YIELD_FROM) are accepted, unwind the delegated
     sub-iterator cleanly, and transition gi_frame_state to FRAME_SUSPENDED
     on commit (restoring FRAME_SUSPENDED_YIELD_FROM on failure).
4. Objects/longobject.c (R66 Opus Bug 6 — LOW-MEDIUM + hardening):
   - Remainder-only (%) on two large heap ints routes through pure-C l_mod()
     instead of l_divmod() -> _pylong.int_divmod(), matching upstream (never
     importing _pylong or calling subclass bit_length()).
   - _PyLong_SpanTrueDivide resets have_q = 0 after abandoning q so overflow
     cleanup never double-abandons q.
"""

import gc
import sys
import unittest
import warnings
import weakref

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testsinglephase
except ImportError:
    _testsinglephase = None


@unittest.skipIf(
    _testcapi is None or _testsinglephase is None,
    "requires _testcapi and _testsinglephase",
)
class TestCrossSubinterpManagedWeakref(unittest.TestCase):
    def _cleanup_singlephase_attrs(self, *names):
        E = _testsinglephase.error
        for name in names:
            if hasattr(E, name):
                delattr(E, name)

    def test_bug6a_weakref_subinterp_dealloc_no_uaf(self):
        class C:
            pass

        E = _testsinglephase.error
        try:
            E.iter122_obj = C()
            r = weakref.ref(E.iter122_obj)
            rc = _testcapi.run_in_subinterp(
                "import _testsinglephase\n"
                "del _testsinglephase.error.iter122_obj\n"
            )
            self.assertEqual(rc, 0)
            objs = [C() for _ in range(10000)]
            got = r()
            self.assertIsNone(got)
            self.assertFalse(any(got is o for o in objs))
        finally:
            self._cleanup_singlephase_attrs("iter122_obj")

    def test_bug6b_weakref_subinterp_callback_fires(self):
        class C:
            pass

        called = []
        E = _testsinglephase.error
        try:
            E.iter122_obj = C()
            r = weakref.ref(E.iter122_obj, lambda ref: called.append("dead"))
            rc = _testcapi.run_in_subinterp(
                "import _testsinglephase\n"
                "del _testsinglephase.error.iter122_obj\n"
            )
            self.assertEqual(rc, 0)
            objs = [C() for _ in range(10000)]
            got = r()
            self.assertIsNone(got)
            self.assertEqual(called, ["dead"])
            del objs
        finally:
            self._cleanup_singlephase_attrs("iter122_obj")

    def test_dual_interpreter_weakrefs_same_object(self):
        class C:
            pass

        main_cb = []
        E = _testsinglephase.error
        try:
            E.iter122_obj = C()
            E.iter122_sub_cb = []
            r_main_basic = weakref.ref(E.iter122_obj)
            r_main_cb = weakref.ref(E.iter122_obj, lambda _: main_cb.append("main"))
            E.iter122_main_basic = r_main_basic

            # Subinterpreter creates both a basic weakref (must share/reuse
            # the same basic ref on the unified list) and a callback weakref,
            # then drops the shared object.
            rc = _testcapi.run_in_subinterp(
                "import weakref, _testsinglephase\n"
                "E = _testsinglephase.error\n"
                "r_sub_basic = weakref.ref(E.iter122_obj)\n"
                "assert r_sub_basic is E.iter122_main_basic\n"
                "r_sub_cb = weakref.ref(E.iter122_obj, "
                "lambda _: E.iter122_sub_cb.append('sub'))\n"
                "assert weakref.getweakrefcount(E.iter122_obj) == 3\n"
                "del E.iter122_obj\n"
                "assert r_sub_basic() is None\n"
                "assert r_sub_cb() is None\n"
            )
            self.assertEqual(rc, 0)
            self.assertIsNone(r_main_basic())
            self.assertIsNone(r_main_cb())
            self.assertEqual(main_cb, ["main"])
            self.assertEqual(E.iter122_sub_cb, ["sub"])
        finally:
            self._cleanup_singlephase_attrs(
                "iter122_obj", "iter122_sub_cb", "iter122_main_basic"
            )

    def test_subinterp_creates_weakref_exits_then_main_frees_object(self):
        class C:
            pass

        E = _testsinglephase.error
        try:
            obj = C()
            E.iter122_obj = obj
            E.iter122_cb_log = []
            rc = _testcapi.run_in_subinterp(
                "import weakref, _testsinglephase\n"
                "E = _testsinglephase.error\n"
                "E.iter122_wr = weakref.ref(E.iter122_obj, "
                "lambda _: E.iter122_cb_log.append('fired'))\n"
            )
            self.assertEqual(rc, 0)
            wr = E.iter122_wr
            self.assertIs(wr(), obj)
            del E.iter122_obj
            del obj
            gc.collect()
            spray = [C() for _ in range(5000)]
            self.assertIsNone(wr())
            self.assertEqual(E.iter122_cb_log, ["fired"])
            del spray
        finally:
            self._cleanup_singlephase_attrs(
                "iter122_obj", "iter122_wr", "iter122_cb_log"
            )

    def test_isolated_own_gil_subinterp_weakrefs_work(self):
        import concurrent.interpreters as interpreters

        interp = interpreters.create()
        try:
            interp.exec(
                "import weakref, gc\n"
                "class D: pass\n"
                "log = []\n"
                "d = D()\n"
                "r1 = weakref.ref(d)\n"
                "r2 = weakref.ref(d, lambda _: log.append('ok'))\n"
                "assert r1() is d and weakref.getweakrefcount(d) == 2\n"
                "del d\n"
                "gc.collect()\n"
                "assert r1() is None and r2() is None and log == ['ok']\n"
            )
        finally:
            interp.close()


class TestFinalizerQueueRescuedPeer(unittest.TestCase):
    def test_bug3_noncyclic_peer_rescued_via_weakref(self):
        log = []
        saved = []

        class R:
            def __init__(self, name):
                self.name = name
                self.closed = False
                self.peer = None

            def __del__(self):
                log.append(self.name)
                self.closed = True
                other = self.peer()
                if other is not None:
                    saved.append(other)

        a, b = R("a"), R("b")
        a.peer = weakref.ref(b)
        b.peer = weakref.ref(a)
        box = [a, b]
        del a, b
        del box

        self.assertEqual(len(log), 1)
        self.assertEqual(len(saved), 1)
        self.assertEqual([o.closed for o in saved], [False])

        saved.clear()
        self.assertEqual(len(log), 2)
        self.assertEqual(set(log), {"a", "b"})

    def test_chain_rescue_multiple_noncyclic_peers(self):
        log = []
        saved = []

        class Node:
            def __init__(self, name):
                self.name = name
                self.finalized = False
                self.peers = ()

            def __del__(self):
                log.append(self.name)
                self.finalized = True
                for ref in self.peers:
                    obj = ref()
                    if obj is not None:
                        saved.append(obj)

        n1, n2, n3 = Node("n1"), Node("n2"), Node("n3")
        r1, r2, r3 = weakref.ref(n1), weakref.ref(n2), weakref.ref(n3)
        n1.peers = (r2, r3)
        n2.peers = (r1, r3)
        n3.peers = (r1, r2)
        box = [n1, n2, n3]
        del n1, n2, n3
        del box

        self.assertEqual(len(log), 1)
        self.assertEqual(len(saved), 2)
        self.assertTrue(all(not o.finalized for o in saved))

        # Clearing saved releases both remaining peers; the first one finalized
        # rescues the last surviving peer once more before final release.
        saved.clear()
        self.assertEqual(len(log), 2)
        self.assertEqual(len(saved), 1)
        self.assertFalse(saved[0].finalized)

        saved.clear()
        self.assertEqual(len(log), 3)
        self.assertEqual(saved, [])
        self.assertEqual(set(log), {"n1", "n2", "n3"})

    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "with_tp_del"),
        "requires _testcapi.with_tp_del",
    )
    def test_legacy_tp_del_peer_rescued_via_gc_objects(self):
        log = []
        saved = []

        @_testcapi.with_tp_del
        class LegacyPeer:
            def __init__(self, name):
                self.name = name
                self.closed = False

            def __tp_del__(self):
                log.append(self.name)
                self.closed = True
                for obj in gc.get_objects():
                    if (
                        isinstance(obj, LegacyPeer)
                        and obj is not self
                        and not obj.closed
                    ):
                        saved.append(obj)

        a, b = LegacyPeer("a"), LegacyPeer("b")
        box = [a, b]
        del a, b
        del box

        self.assertEqual(len(log), 1)
        self.assertEqual(len(saved), 1)
        self.assertEqual([o.closed for o in saved], [False])

        saved.clear()
        self.assertEqual(len(log), 2)
        self.assertEqual(set(log), {"a", "b"})

    def test_cyclic_gc_still_finalizes_cycle(self):
        log = []

        class Cyc:
            def __init__(self, name):
                self.name = name
                self.other = None

            def __del__(self):
                log.append(self.name)

        a, b = Cyc("a"), Cyc("b")
        a.other = b
        b.other = a
        del a, b
        gc.collect()
        self.assertEqual(set(log), {"a", "b"})


class TestYieldFromFLinenoJump(unittest.TestCase):
    def _jump_suspended(self, obj, target_line):
        err = [None]
        frame_attr = "gi_frame" if hasattr(obj, "gi_frame") else "cr_frame"

        def tracer(frame, event, arg):
            if event == "line" and frame.f_code.co_name == "driver":
                sys.settrace(None)
                try:
                    getattr(obj, frame_attr).f_lineno = target_line
                except Exception as e:
                    err[0] = e
            return tracer

        def driver():
            pass

        sys.settrace(tracer)
        try:
            driver()
        finally:
            sys.settrace(None)
        if err[0] is not None:
            raise err[0]

    def test_bug5_frame_jump_out_of_yield_from(self):
        def sub():
            yield 1
            yield 2

        def g(out):
            out.append("a")
            yield from sub()
            out.append("b")
            yield 99

        out = []
        gen = g(out)
        self.assertEqual(next(gen), 1)
        target = g.__code__.co_firstlineno + 3
        self._jump_suspended(gen, target)
        self.assertIsNone(gen.gi_yieldfrom)
        self.assertEqual(next(gen), 99)
        self.assertEqual(out, ["a", "b"])

    def test_yield_from_jump_closes_subgen_finally_and_supports_close_throw(self):
        events = []

        def sub():
            try:
                yield 1
                yield 2
            finally:
                events.append("sub_finally")

        def g():
            events.append("start")
            yield from sub()
            events.append("after")
            yield 99

        gen = g()
        self.assertEqual(next(gen), 1)
        self.assertIsNotNone(gen.gi_yieldfrom)
        self._jump_suspended(gen, g.__code__.co_firstlineno + 3)
        self.assertEqual(events, ["start", "sub_finally"])
        self.assertIsNone(gen.gi_yieldfrom)
        # close() after jumping out of yield from must work cleanly.
        gen.close()
        self.assertEqual(events, ["start", "sub_finally"])

        # Also test throw() after jumping out of yield from.
        events.clear()
        gen2 = g()
        self.assertEqual(next(gen2), 1)
        self._jump_suspended(gen2, g.__code__.co_firstlineno + 3)
        with self.assertRaises(KeyError):
            gen2.throw(KeyError("boom"))

    def test_yield_from_jump_backward_replays_delegation(self):
        calls = []

        def sub(tag):
            calls.append(f"enter_{tag}")
            try:
                yield f"{tag}_1"
                yield f"{tag}_2"
            finally:
                calls.append(f"exit_{tag}")

        def g():
            n = 0
            n += 1
            yield from sub(n)
            yield "done"

        gen = g()
        self.assertEqual(next(gen), "1_1")
        # Jump back to `n += 1`
        self._jump_suspended(gen, g.__code__.co_firstlineno + 2)
        self.assertEqual(next(gen), "2_1")
        self.assertEqual(next(gen), "2_2")
        self.assertEqual(next(gen), "done")
        self.assertEqual(calls, ["enter_1", "exit_1", "enter_2", "exit_2"])

    def test_yield_from_jump_inside_for_loop_preserves_outer_iterator(self):
        def sub(x):
            yield x * 10
            yield x * 10 + 1

        def g(out):
            for i in [1, 2, 3]:
                yield from sub(i)
                out.append(i)
            yield 999

        out = []
        gen = g(out)
        self.assertEqual(next(gen), 10)
        # Jump to `out.append(i)` inside the for loop.
        self._jump_suspended(gen, g.__code__.co_firstlineno + 3)
        self.assertEqual(next(gen), 20)
        self.assertEqual(out, [1])
        self.assertEqual(next(gen), 21)
        self.assertEqual(next(gen), 30)
        self.assertEqual(next(gen), 31)
        self.assertEqual(next(gen), 999)
        self.assertEqual(out, [1, 2, 3])

    def test_yield_from_jump_warning_error_preserves_yieldfrom_state(self):
        def sub():
            yield 1
            yield 2

        def g():
            yield from sub()
            unbound_local = 42
            yield unbound_local

        gen = g()
        self.assertEqual(next(gen), 1)
        yf_before = gen.gi_yieldfrom
        self.assertIsNotNone(yf_before)
        with warnings.catch_warnings():
            warnings.simplefilter("error", RuntimeWarning)
            with self.assertRaises(RuntimeWarning):
                self._jump_suspended(gen, g.__code__.co_firstlineno + 3)
        # Failed jump must leave FRAME_SUSPENDED_YIELD_FROM intact!
        self.assertIs(gen.gi_yieldfrom, yf_before)
        self.assertEqual(next(gen), 2)
        self.assertEqual(next(gen), 42)

    def test_await_coroutine_jump_out_of_delegation(self):
        class Awaitable:
            def __await__(self):
                yield "w1"
                yield "w2"
                return "done"

        async def coro(out):
            out.append("a")
            await Awaitable()
            out.append("b")
            return 77

        out = []
        c = coro(out)
        self.assertEqual(c.send(None), "w1")
        self.assertIsNotNone(c.cr_await)
        self._jump_suspended(c, coro.__code__.co_firstlineno + 3)
        self.assertIsNone(c.cr_await)
        with self.assertRaises(StopIteration) as cm:
            c.send(None)
        self.assertEqual(cm.exception.value, 77)
        self.assertEqual(out, ["a", "b"])


class TestLargeIntModNoPylong(unittest.TestCase):
    def test_bug4_large_mod_int_subclass_no_bit_length(self):
        class I(int):
            def bit_length(self):
                raise RuntimeError("bit_length called by %")

        a = (1 << 60000) + 5
        b = (1 << 15000) - 1

        r1 = a % I(b)
        self.assertIs(type(r1), int)
        self.assertEqual(r1, 6)

        r2 = I(a) % b
        self.assertIs(type(r2), int)
        self.assertEqual(r2, 6)

        # Sign combinations (floor-mod semantics)
        self.assertEqual((-a) % I(b), b - 6)
        self.assertEqual(a % I(-b), -(b - 6))
        self.assertEqual((-a) % I(-b), -6)

    def test_bug4_large_mod_without_pylong_module(self):
        a = (1 << 60000) + 5
        b = (1 << 15000) - 1

        sentinel = object()
        saved = sys.modules.get("_pylong", sentinel)
        sys.modules["_pylong"] = None
        try:
            self.assertEqual(a % b, 6)
            self.assertEqual((-a) % b, b - 6)
            self.assertEqual(a % (-b), -(b - 6))
            self.assertEqual((-a) % (-b), -6)
        finally:
            if saved is sentinel:
                sys.modules.pop("_pylong", None)
            else:
                sys.modules["_pylong"] = saved

    def test_large_truediv_overflow_multi_digit_divisor(self):
        # Exercises _PyLong_SpanTrueDivide multi-digit divisor overflow path
        # (ensures have_q is cleared after first _PyLong_OutAbandon(&q)).
        a = (1 << 2000) + 12345
        b = (1 << 100) + 7
        with self.assertRaises(OverflowError):
            _ = a / b
        # Just below overflow threshold succeeds cleanly.
        c = (1 << 1100) + 12345
        res = c / b
        self.assertGreater(res, 0.0)


if __name__ == "__main__":
    unittest.main()
