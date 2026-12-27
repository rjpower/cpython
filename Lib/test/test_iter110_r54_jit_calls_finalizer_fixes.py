"""Regression tests for Iter 110 Track 110A (Round-54 Calls, Finalizer OOM,
_functools UAF, and JIT Soundness/Hardening fixes).

Covers:
1. Python/register_ops/calls.rop (R54 Opus Bug 6 + R52 Bug 7 parity):
   - Spent call arguments and temporary callable are retired (and their
     finalizers / weakref callbacks drained) BEFORE frame.EndPoll runs
     signal handlers / pending calls, across Call, CallKw, and CallEx.
   - Destination local assignment and old-dst retirement remain AFTER EndPoll
     so poll exceptions leave dst untouched (preserving R52 Bug 7).
2. Python/assemble.c (R54 Opus Bug 5 = Neon BUG-04):
   - Freshly assembled code objects are pre-lowered at compile time so
     aliased finalizers (C.__del__ = fn), never-before-called helpers invoked
     from __del__, and weakref callbacks run cleanly on first invocation under
     _testcapi.set_nomemory(0).
3. Modules/_functoolsmodule.c (Opus Hardening #7 = Neon Bonus):
   - bounded_lru_cache_get_value_lock_held formats TypeError before closing
     corrupted link_val (no use-after-close on heap-type instances or inline
     scalars).
4. Python/jit/ hardening & soundness:
   - x86_64 & aarch64 tail-tuple2 fast-call return reloads disturbed pinned
     locals.
   - Method JIT LICM covered_by_mv2d validates exact expected constants
     (ndim, itemsize, flags, readonly) before skipping preheader guards.
   - Method JIT RC pass rejects cold blocks in mj_reg_can_enter_block.
   - Trace JIT flush preserves complete_slot dirty fixup under MEM_ZERO.
   - Trace JIT exit passes entry=0 for _PyJIT_SNAP_AT exceptions.
"""

import array
import ctypes
import functools
import gc
import signal
import sys
import _thread
import threading
import unittest
import weakref
from test.support import script_helper

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


HAS_SIGUSR1 = hasattr(signal, "SIGUSR1")


@unittest.skipUnless(HAS_SIGUSR1, "requires SIGUSR1")
class CallEndPollRetireOrderTests(unittest.TestCase):
    def _run_with_sigusr1(self, handler, fn):
        old_handler = signal.getsignal(signal.SIGUSR1)
        try:
            signal.signal(signal.SIGUSR1, handler)
            return fn()
        finally:
            signal.signal(signal.SIGUSR1, old_handler)

    def test_spent_arg_freed_before_signal_handler_positional(self):
        # R54 Opus Bug 6: _thread.interrupt_main(Sig()) must free temporary
        # Sig() before the signal handler executes, across interpreter and JIT.
        wr = None
        seen = []

        class Sig:
            def __index__(self):
                nonlocal wr
                wr = weakref.ref(self)
                return int(signal.SIGUSR1)

        def handler(signum, frame):
            seen.append(wr() is None)

        def f():
            _thread.interrupt_main(Sig())

        def run():
            for _ in range(120):
                f()

        self._run_with_sigusr1(handler, run)
        self.assertEqual(len(seen), 120)
        self.assertTrue(all(seen), f"temporary arg still alive during handler: {seen[:10]}")

    def test_spent_arg_and_callable_freed_while_dst_preserved_on_poll_exc(self):
        # Combined R54 Opus Bug 6 + R52 Opus Bug 7 invariant:
        # 1. Temp arg and temp callable are retired BEFORE EndPoll.
        # 2. Signal handler sees pre-call dst ('old').
        # 3. If signal handler raises, dst stays 'old'.
        wr_arg = None
        wr_fn = None
        seen = []

        class PollBoom(Exception):
            pass

        class Sig:
            def __index__(self):
                nonlocal wr_arg
                wr_arg = weakref.ref(self)
                return int(signal.SIGUSR1)

        class CallableWrap:
            def __call__(self, sig):
                nonlocal wr_fn
                wr_fn = weakref.ref(self)
                return _thread.interrupt_main(sig)

        def handler(signum, frame):
            # Inside native _thread.interrupt_main's EndPoll, the caller frame
            # is either f() (when called directly) or CallableWrap.__call__().
            seen.append((wr_arg() is None, frame.f_locals.get("x", "<other>")))
            raise PollBoom()

        def f():
            x = "old"
            try:
                x = _thread.interrupt_main(Sig())
            except PollBoom:
                return x
            return "not_raised"

        def run():
            results = []
            for _ in range(80):
                results.append(f())
            return results

        results = self._run_with_sigusr1(handler, run)
        self.assertEqual(set(results), {"old"})
        self.assertEqual(len(seen), 80)
        self.assertTrue(all(dead and val == "old" for dead, val in seen), seen[:5])

    def test_spent_arg_freed_before_signal_handler_callex(self):
        # Exercise CallEx native path (*args unpacking)
        wr = None
        seen = []

        class Sig:
            def __index__(self):
                nonlocal wr
                wr = weakref.ref(self)
                return int(signal.SIGUSR1)

        def handler(signum, frame):
            seen.append(wr() is None)

        def f():
            args = [Sig()]
            # Clear local reference via inline list temp in CallEx
            del args
            _thread.interrupt_main(*[Sig()])

        def run():
            for _ in range(80):
                f()

        self._run_with_sigusr1(handler, run)
        self.assertEqual(len(seen), 80)
        self.assertTrue(all(seen), seen[:10])

    def test_spent_arg_freed_before_signal_handler_poll_switched(self):
        # Exercise ^PollSwitched path when signal handler enables f_trace.
        # Run in a subprocess so sys.settrace() does not leave global
        # monitoring state active for subsequent OOM tests in this process.
        code = """
import signal, sys, _thread, weakref

wr = None
seen = []
traced = []

class Sig:
    def __index__(self):
        global wr
        wr = weakref.ref(self)
        return int(signal.SIGUSR1)

def tracer(frame, event, arg):
    if frame.f_code.co_name == "f":
        traced.append(event)
    return tracer

def handler(signum, frame):
    seen.append((wr() is None, frame.f_locals.get("x")))
    frame.f_trace = tracer
    sys.settrace(tracer)

signal.signal(signal.SIGUSR1, handler)

def f():
    x = "old"
    x = _thread.interrupt_main(Sig())
    y = 1 if x is None else 0
    return y

try:
    res = f()
finally:
    sys.settrace(None)

assert res == 1, res
assert seen == [(True, "old")], seen
assert "line" in traced, traced
"""
        script_helper.assert_python_ok("-c", code)

    def test_spent_temp_callable_freed_before_signal_handler(self):
        # Verify temporary callable object (not just temporary arg) is retired
        # before EndPoll runs the signal handler.
        wr_fn = None
        wr_arg = None
        seen = []

        class Sig:
            def __index__(self):
                nonlocal wr_arg
                wr_arg = weakref.ref(self)
                return int(signal.SIGUSR1)

        class NativeHelper:
            def trigger(self, sig):
                return _thread.interrupt_main(sig)

        def handler(signum, frame):
            seen.append((wr_fn() is None, wr_arg() is None))

        # Bind a temporary C bound-method-like callable: builtin_function_or_method
        # created fresh per call via getattr on a fresh object.
        def make_fn():
            nonlocal wr_fn
            # _thread.interrupt_main is immortal, so wrap via functools.partial
            # (a C callable type!) to test a mortal temporary native callable.
            p = functools.partial(_thread.interrupt_main)
            wr_fn = weakref.ref(p)
            return p

        def f():
            make_fn()(Sig())

        def run():
            for _ in range(80):
                f()

        self._run_with_sigusr1(handler, run)
        self.assertEqual(len(seen), 80)
        self.assertTrue(
            all(fn_dead and arg_dead for fn_dead, arg_dead in seen),
            seen[:10],
        )

    def test_async_exc_poll_preserves_dst(self):
        # Direct R52 Bug 7 regression guard
        class E(Exception):
            pass

        set_exc = ctypes.pythonapi.PyThreadState_SetAsyncExc
        tid = ctypes.c_ulong(threading.get_ident())
        exc = ctypes.py_object(E)

        def g():
            x = "old"
            try:
                x = set_exc(tid, exc)
            except E:
                return x
            return "not raised"

        seen = {g() for _ in range(200)}
        self.assertEqual(seen, {"old"})


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class FinalizerPreLoweringOOMTests(unittest.TestCase):
    def test_aliased_del_runs_under_oom(self):
        # R54 Opus Bug 5: freshly compiled aliased __del__ runs under OOM
        ns = {}
        exec(
            """
import _testcapi
tok = iter([None])
def close(self):
    next(tok)
class C:
    pass
C.__del__ = close
c = C()
_testcapi.set_nomemory(0)
try:
    del c
finally:
    _testcapi.remove_mem_hooks()
remaining = tok.__length_hint__()
""",
            ns,
        )
        self.assertEqual(ns["remaining"], 0)

    def test_aliased_del_and_uncalled_helper_run_under_oom(self):
        # R54 Neon BUG-04: aliased __del__ and never-before-called helper
        # invoked from __del__ both execute 100/100 under set_nomemory(0).
        ns = {}
        exec(
            """
import _testcapi as t
N = 100
flags_alias = [0] * N
flags_helper = [0] * N

def my_fin(self):
    flags_alias[self.i] = 1

class A:
    def __init__(self, i):
        self.i = i
    __del__ = my_fin

def helper(i):
    flags_helper[i] = 1

class B:
    def __init__(self, i):
        self.i = i
    def __del__(self):
        helper(self.i)

objs_a = [A(i) for i in range(N)]
objs_b = [B(i) for i in range(N)]
t.set_nomemory(0)
try:
    objs_a.clear()
    objs_b.clear()
except MemoryError:
    pass
finally:
    t.remove_mem_hooks()
""",
            ns,
        )
        self.assertEqual(sum(ns["flags_alias"]), 100)
        self.assertEqual(sum(ns["flags_helper"]), 100)

    def test_weakref_callback_never_called_runs_under_oom(self):
        # Weakref callbacks (function + lambda) never called before OOM
        ns = {}
        exec(
            """
import _testcapi, weakref
N = 50
cb_count = [0]
lam_count = [0]

class Target:
    pass

def on_dead(ref):
    cb_count[0] += 1

on_dead_lam = lambda _r: lam_count.__setitem__(0, lam_count[0] + 1)

objs1 = [Target() for _ in range(N)]
refs1 = [weakref.ref(o, on_dead) for o in objs1]
objs2 = [Target() for _ in range(N)]
refs2 = [weakref.ref(o, on_dead_lam) for o in objs2]

_testcapi.set_nomemory(0)
try:
    objs1.clear()
    objs2.clear()
except MemoryError:
    pass
finally:
    _testcapi.remove_mem_hooks()
""",
            ns,
        )
        self.assertEqual(ns["cb_count"][0], 50)
        self.assertEqual(ns["lam_count"][0], 50)

    def test_exec_compiled_aliased_del_and_helper_under_oom(self):
        ns = {}
        exec(
            """
done = [0, 0]
def sub_helper():
    done[1] += 1
def aliased_finalizer(self):
    done[0] += 1
    sub_helper()
class X:
    pass
X.__del__ = aliased_finalizer
""",
            ns,
        )
        x = ns["X"]()
        _testcapi.set_nomemory(0)
        try:
            del x
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(ns["done"], [1, 1])


class FunctoolsCorruptedLruCacheTests(unittest.TestCase):
    def _find_cache_dict(self, lru_fn):
        for ref in gc.get_referents(lru_fn):
            if type(ref) is dict:
                return ref
        self.fail("could not find internal lru_cache dict")

    def test_corrupted_bounded_lru_entry_heap_type_no_uaf(self):
        # Opus Hardening #7 / Neon Bonus: closing link_val before formatting
        # PyValue_TYPE(link_val)->tp_name caused use-after-close when link_val
        # held the last reference to an object (and its heap type).
        @functools.lru_cache(maxsize=8)
        def f(x):
            return x + 1

        self.assertEqual(f(1), 2)
        cache_dict = self._find_cache_dict(f)
        self.assertEqual(len(cache_dict), 1)
        key = next(iter(cache_dict))

        # Corrupt with a freshly created heap-type instance whose only ref is
        # in cache_dict (and once evicted or closed, its type can also die).
        def make_ephemeral():
            class EphemeralCorruptValue:
                pass
            return EphemeralCorruptValue()

        cache_dict[key] = make_ephemeral()
        # Keep only the dict's reference, then trigger lookup
        with self.assertRaisesRegex(
            TypeError,
            r"corrupted lru_cache entry: expected _lru_list_elem, got EphemeralCorruptValue",
        ):
            f(1)

        # Also test inline scalar (int) corruption
        cache_dict[key] = 12345
        with self.assertRaisesRegex(
            TypeError,
            r"corrupted lru_cache entry: expected _lru_list_elem, got int",
        ):
            f(1)


class JitHardeningTests(unittest.TestCase):
    def test_tail_tuple2_fast_call_disturbed_pinned_locals(self):
        # Opus JIT Hardening #3: tail-tuple2 fast-call return must reload
        # pinned locals if callee disturbed caller's frame via f_locals.
        def inner(n, disturb):
            if disturb:
                f = sys._getframe(1)
                f.f_locals["p"] = 999
            return (n + 1, n + 2)

        def mid(n, disturb):
            p = 10
            a, b = inner(n, disturb)
            return (a + p, b + p)

        def tail_forward(n, disturb):
            return inner(n, disturb)

        def outer(n, disturb):
            p = 5
            x, y = tail_forward(n, disturb)
            return x + y + p

        # Warm up fast tuple2 entries
        for i in range(150):
            self.assertEqual(mid(i, False), (i + 11, i + 12))
            self.assertEqual(outer(i, False), (i + 1) + (i + 2) + 5)

        # Trigger disturbed frame on both mid (unpack2) and outer (tail_t2)
        self.assertEqual(mid(10, True), (11 + 999, 12 + 999))

        def tail_disturb_caller(n, disturb):
            p = 7
            if disturb:
                # Disturb our own caller's frame inside inner
                return inner2(n, True)
            return inner2(n, False)

        def inner2(n, disturb):
            if disturb:
                sys._getframe(2).f_locals["p"] = 777
            return (n + 1, n + 2)

        def caller_of_tail(n, disturb):
            p = 3
            a, b = tail_disturb_caller(n, disturb)
            return a + b + p

        for i in range(150):
            self.assertEqual(caller_of_tail(i, False), (i + 1) + (i + 2) + 3)
        self.assertEqual(caller_of_tail(10, True), 11 + 12 + 777)

    def test_licm_mv2d_fguard_mismatch_preserved(self):
        # Opus JIT Hardening #4: covered_by_mv2d must verify expected constant
        # (ndim, itemsize, flags, readonly) before skipping preheader guards.
        def sum_mv(mv, n, is_2d):
            total = 0
            for i in range(n):
                if is_2d:
                    total += mv[0, i]
                else:
                    total += mv[i]
            return total

        buf2d = memoryview(bytearray(range(16))).cast("B", (2, 8))
        buf1d = memoryview(bytearray(range(16)))
        buf2d_int32 = memoryview(array.array("i", range(16))).cast("B").cast("i", (2, 8))
        buf2d_ro = memoryview(bytes(range(16))).cast("B", (2, 8))

        # Warm up 2D byte path so mv2d LICM triggers
        for _ in range(150):
            self.assertEqual(sum_mv(buf2d, 8, True), sum(range(8)))

        # Verify 1D, int32, and readonly paths still guard accurately
        self.assertEqual(sum_mv(buf1d, 8, False), sum(range(8)))
        self.assertEqual(sum_mv(buf2d_int32, 8, True), sum(range(8)))
        self.assertEqual(sum_mv(buf2d_ro, 8, True), sum(range(8)))

        # Mutating a readonly 2D memoryview must raise TypeError, not corrupt
        def write_mv(mv, n):
            for i in range(n):
                mv[0, i] = i

        for _ in range(150):
            write_mv(buf2d, 8)
        with self.assertRaises(TypeError):
            write_mv(buf2d_ro, 8)

    def test_trace_completion_flush_and_rc_cold_guards(self):
        # Exercises trace completion slot flush (state.c) + RC cold guards (rc.c)
        class Box:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

            @property
            def doubled(self):
                return self.v * 2

        def work(n):
            acc = 0
            for i in range(n):
                b = Box(i)
                acc += b.doubled
                if i == n - 1:
                    # Cold branch accessing b with different shape
                    acc += len((b, i))
            return acc

        expected = sum(i * 2 for i in range(200)) + 2
        for _ in range(30):
            self.assertEqual(work(200), expected)

    def test_trace_snap_at_exception_propagation(self):
        # Exercises trace exit with active exception on non-RAISE snapshot
        class BadIter:
            def __init__(self, fail_at):
                self.n = 0
                self.fail_at = fail_at

            def __iter__(self):
                return self

            def __next__(self):
                if self.n >= self.fail_at:
                    raise RuntimeError("iter_boom")
                v = self.n
                self.n += 1
                return v

        def pack_loop(iters):
            out = []
            for it in iters:
                out.append((*it,))
            return out

        good = [range(3) for _ in range(200)]
        self.assertEqual(len(pack_loop(good)), 200)
        with self.assertRaisesRegex(RuntimeError, "iter_boom"):
            pack_loop(good[:150] + [BadIter(2)])


if __name__ == "__main__":
    unittest.main()
