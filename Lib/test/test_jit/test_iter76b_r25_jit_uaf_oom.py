"""Regression tests for Round-25 JIT compiler UAF, leak, and OOM fixes."""

import gc
import itertools
import os
import subprocess
import sys
import tempfile
import unittest
import warnings

try:
    import _testcapi
except ImportError:
    _testcapi = None


class TestRound25JitCompilerFixes(unittest.TestCase):
    def test_trace_logged_dynamic_type_gc_before_compile(self):
        """Trace recorder/compiler must not dereference freed heap PyTypeObject*."""
        child = r"""
import gc

def loop_dict(pool, collect):
    n = 0
    d = pool.pop()
    while True:
        d["k"] = n
        d = None
        collect()
        n += 1
        if not pool:
            break
        d = pool.pop()
    return n

def loop_isinstance(pool, collect):
    n = 0
    x = pool.pop()
    while True:
        if isinstance(x, dict):
            n += 1
        x = None
        collect()
        if not pool:
            break
        x = pool.pop()
    return n

gc.collect()
gc.freeze()
pool1 = [type("D%d" % i, (dict,), {})() for i in range(600)]
pool2 = [type("E%d" % i, (dict,), {})() for i in range(600)]
print(loop_dict(pool1, gc.collect), loop_isinstance(pool2, gc.collect))
"""
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ, PYTHON_TRACE="always", PYTHON_TRACE_LOG=tmp)
            proc = subprocess.run(
                [sys.executable, "-X", "jit=always", "-c", child],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(proc.stdout.strip(), "600 600")
            self.assertGreater(len(os.listdir(tmp)), 0)

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_pea_deferred_tuple_and_list_oom_in_live_inlined_callee(self):
        """Deferred tuple/list OOM inside a live inlined callee must not leak callee frame."""
        def helper(z):
            u = (z, z)
            return u[0] + 1

        def f_tuple(x, y, z):
            t = (x, y)
            s = helper(z)
            return t[0] + t[1] + s

        def f_list(x, y, z):
            lst = [x, y]
            s = helper(z)
            return lst[0] + lst[1] + s

        for _ in range(5000):
            self.assertEqual(f_tuple(10, 20, 1), 32)
            self.assertEqual(f_list(10, 20, 1), 32)

        for fn in (f_tuple, f_list):
            before = sys.getrefcount(helper)
            ooms = 0
            for rep in range(10):
                for k in range(8):
                    hold = [(i, rep) for i in range(3000)]
                    _testcapi.set_nomemory(k, k + 1)
                    try:
                        fn(10, 20, 1.5)
                    except MemoryError:
                        ooms += 1
                    finally:
                        _testcapi.remove_mem_hooks()
                    del hold
            after = sys.getrefcount(helper)
            self.assertEqual(after, before, (fn.__name__, before, after, ooms))

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_trace_build_tuple_oom_propagates_memory_error(self):
        """Trace-JIT Build.Tuple OOM must raise MemoryError rather than resume with exc set."""
        def f(out, n, x):
            i = 0
            while i < n:
                out[i] = (x, i)
                i += 1
            return i

        n = 2000
        keep = []
        for _ in range(20):
            out = [None] * n
            f(out, n, 1.5)
            keep.append(out)
        out = [None] * n
        gc.collect()
        _testcapi.set_nomemory(500, 501)
        raised = False
        try:
            f(out, n, 1.5)
        except MemoryError:
            raised = True
        finally:
            _testcapi.remove_mem_hooks()
        self.assertTrue(raised)
        del keep

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_trace_inlined_varargs_tuple_oom_propagates_memory_error(self):
        """Trace-JIT inlined *args tuple OOM must raise MemoryError cleanly."""
        def helper(out, i, *args):
            out[i] = args
            return 1

        def f(out, n, x):
            i = 0
            while i < n:
                i += helper(out, i, x, i)
            return i

        n = 2000
        keep = []
        for _ in range(20):
            out = [None] * n
            f(out, n, 1.5)
            keep.append(out)
        out = [None] * n
        gc.collect()
        _testcapi.set_nomemory(500, 501)
        raised = False
        try:
            f(out, n, 1.5)
        except MemoryError:
            raised = True
        finally:
            _testcapi.remove_mem_hooks()
        self.assertTrue(raised)
        del keep

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_materialize_coro_oom_raises_memory_error(self):
        """Sync-inlined coroutine materialization OOM must raise MemoryError, not Py_FatalError."""
        class Once:
            def __await__(self):
                yield 1

        async def helper(x, gate):
            if gate is not None:
                await gate
            return x + 1

        hold = []

        async def driver(plan, arm):
            s = 0
            for src, a, b, gate in plan:
                hold.extend(src)
                arm(a, b)
                s += await helper(1, gate)
            return s

        def run(plan):
            c = driver(plan, _testcapi.set_nomemory)
            try:
                c.send(None)
            except (StopIteration, MemoryError):
                pass
            finally:
                _testcapi.remove_mem_hooks()
            c.close()

        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            warm = [(itertools.starmap(helper, ()), 1 << 30, 0, None)] * 400
            for _ in range(20):
                run(warm)
            for k in range(6):
                fill = itertools.starmap(helper, itertools.repeat((0, None), 20000))
                run(warm[:50] + [(fill, k, k + 1, Once())])
                for h in hold:
                    h.close()
                hold.clear()

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_pea_oom_traceback_flocals_consistency(self):
        """PEA deferred materialization OOM must never expose post-alloc local writes with missing virtual local."""
        class P:
            __slots__ = ("x", "y")

            def __init__(self, x, y):
                self.x = x
                self.y = y

        def sink(o):
            return o.x

        def f_new_local(hit):
            p = P(1, 2)
            made = 1
            if hit:
                return sink(p)
            return p.x + p.y

        def f_overwrite_local(hit):
            made = 0
            p = P(1, 2)
            made = 1
            if hit:
                return sink(p)
            return p.x + p.y + made

        def f_guard_miss(x):
            p = P(1, 2)
            made = 1
            return p.x + x + made

        for _ in range(10000):
            self.assertEqual(f_new_local(False), 3)
            self.assertEqual(f_overwrite_local(False), 4)
            self.assertEqual(f_guard_miss(5), 7)

        for fn, arg in (
            (f_new_local, True),
            (f_overwrite_local, True),
            (f_guard_miss, 1.5),
        ):
            for k in range(20):
                _testcapi.set_nomemory(k, 1)
                try:
                    fn(arg)
                except MemoryError as exc:
                    _testcapi.remove_mem_hooks()
                    tb = exc.__traceback__
                    while tb.tb_next is not None:
                        tb = tb.tb_next
                    locs = dict(tb.tb_frame.f_locals)
                    if locs.get("made") == 1:
                        self.assertIn("p", locs, (fn.__name__, k, locs))
                else:
                    _testcapi.remove_mem_hooks()


if __name__ == "__main__":
    unittest.main()
