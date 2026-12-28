import ctypes
import gc
import operator
import os
import pickle
import select
import sqlite3
import sys
import unittest
import weakref

from test import support
from test.support import script_helper


class Iter127R71SqliteMemoryCtypesModulesFixesTest(unittest.TestCase):
    # Opus Bug 2a: sqlite3.Cursor dealloc must defer stmt_reset() so a window
    # function's finalize() does not run synchronously inside Py_DECREF and
    # defeat Method JIT own.DrainFence / CSE.
    def test_sqlite_cursor_dealloc_jit_cse(self):
        class Win:
            hook = None

            def __init__(self):
                self.n = 0

            def step(self, x):
                self.n += x

            def inverse(self, x):
                self.n -= x

            def value(self):
                return self.n

            def finalize(self):
                if Win.hook is not None:
                    h = Win.hook
                    Win.hook = None
                    h()
                return self.n

        con = sqlite3.connect(":memory:")
        self.addCleanup(con.close)
        con.create_window_function("w", 1, Win)
        con.execute("create table t(x)")
        con.executemany("insert into t values(?)", [(i,) for i in range(10)])
        sql = "select w(x) over (order by x rows between 1 preceding and 1 following) from t"

        def mk_cur():
            c = con.execute(sql)
            next(c)
            return c

        class Obj:
            pass

        def hot_loop_list_cse(o, lst):
            s = 0
            for i in range(len(lst)):
                a = o.y
                lst[i] = None
                b = o.y
                s += b - a
            return s

        oa = Obj()
        oa.y = 10
        for _ in range(500):
            self.assertEqual(hot_loop_list_cse(oa, [object() for _ in range(50)]), 0)

        lst = [object() for _ in range(20)]
        lst[10] = mk_cur()
        Win.hook = lambda: setattr(oa, "y", 999)
        self.assertEqual(hot_loop_list_cse(oa, lst), 989)

    # Opus Bug 2b: window function finalize() deleting attributes & clearing
    # the list inside a JIT-compiled loop must raise AttributeError, not SIGSEGV.
    def test_sqlite_cursor_dealloc_jit_uaf(self):
        class Win:
            hook = None

            def __init__(self):
                self.n = 0

            def step(self, x):
                self.n += x

            def inverse(self, x):
                self.n -= x

            def value(self):
                return self.n

            def finalize(self):
                if Win.hook is not None:
                    h = Win.hook
                    Win.hook = None
                    h()
                return self.n

        con = sqlite3.connect(":memory:")
        self.addCleanup(con.close)
        con.create_window_function("w", 1, Win)
        con.execute("create table t(x)")
        con.executemany("insert into t values(?)", [(i,) for i in range(10)])
        sql = "select w(x) over (order by x rows between 1 preceding and 1 following) from t"

        def mk_cur():
            c = con.execute(sql)
            next(c)
            return c

        class Obj:
            pass

        def hot_loop_list_uaf(o, lst):
            s = 0
            for i in range(len(lst)):
                a = o.y
                lst[i] = None
                b = o.y
                s += a + b
            return s

        oa = Obj()
        oa.y = 10
        for _ in range(500):
            self.assertEqual(hot_loop_list_uaf(oa, [object() for _ in range(50)]), 1000)

        lst = [object() for _ in range(200)]
        lst[150] = mk_cur()

        def evil_hook():
            del oa.y
            oa.z = "reallocated"
            lst.clear()
            gc.collect()

        Win.hook = evil_hook
        with self.assertRaises(AttributeError):
            hot_loop_list_uaf(oa, lst)

    # Opus Bug 2 resurrection path: a Cursor subclass rescued during its
    # __del__, re-executed, and dropped a second time hits cursor_clear()
    # directly from cursor_dealloc(); stmt_reset() must still be deferred.
    def test_sqlite_resurrected_cursor_dealloc_jit_uaf(self):
        rescued = []

        class Win:
            hook = None

            def __init__(self):
                self.n = 0

            def step(self, x):
                self.n += x

            def inverse(self, x):
                self.n -= x

            def value(self):
                return self.n

            def finalize(self):
                if Win.hook is not None:
                    h = Win.hook
                    Win.hook = None
                    h()
                return self.n

        class RescuingCursor(sqlite3.Cursor):
            def __del__(self):
                rescued.append(self)

        con = sqlite3.connect(":memory:")
        self.addCleanup(con.close)
        con.create_window_function("w", 1, Win)
        con.execute("create table t(x)")
        con.executemany("insert into t values(?)", [(i,) for i in range(10)])
        sql = "select w(x) over (order by x rows between 1 preceding and 1 following) from t"

        cur = con.cursor(RescuingCursor)
        cur.execute(sql)
        next(cur)
        del cur
        gc.collect()
        self.assertEqual(len(rescued), 1)
        self.assertIsNotNone(rescued[0])

        # Re-execute on the already-finalized cursor subclass so the second
        # drop bypasses __del__ and enters cursor_clear() from cursor_dealloc().
        resurrected = rescued.pop()
        resurrected.execute(sql)
        next(resurrected)

        class Obj:
            pass

        def hot_loop(o, lst):
            s = 0
            for i in range(len(lst)):
                a = o.y
                lst[i] = None
                b = o.y
                s += a + b
            return s

        oa = Obj()
        oa.y = 10
        for _ in range(500):
            self.assertEqual(hot_loop(oa, [object() for _ in range(50)]), 1000)

        lst = [object() for _ in range(200)]
        lst[150] = resurrected
        del resurrected

        def evil_hook():
            del oa.y
            oa.z = "reallocated"
            lst.clear()
            gc.collect()

        Win.hook = evil_hook
        with self.assertRaises(AttributeError):
            hot_loop(oa, lst)

    # Opus Bug 2 Statement sibling & Cursor subclass with __del__.
    def test_sqlite_statement_and_cursor_subclass_finalization(self):
        events = []

        class Win:
            def __init__(self):
                self.n = 0

            def step(self, x):
                self.n += x

            def inverse(self, x):
                self.n -= x

            def value(self):
                return self.n

            def finalize(self):
                events.append("win_finalize")
                return self.n

        class SubCursor(sqlite3.Cursor):
            def __del__(self):
                events.append("subcursor_del")

        con = sqlite3.connect(":memory:", cached_statements=0)
        self.addCleanup(con.close)
        con.create_window_function("w", 1, Win)
        con.execute("create table t(x)")
        con.executemany("insert into t values(?)", [(i,) for i in range(5)])
        sql = "select w(x) over (order by x rows between 1 preceding and 1 following) from t"

        c1 = con.cursor(SubCursor)
        c1.execute(sql)
        next(c1)
        # Second cursor forces creation of a distinct uncached Statement.
        c2 = con.execute(sql)
        next(c2)
        del c2
        del c1
        gc.collect()
        self.assertIn("subcursor_del", events)
        self.assertGreaterEqual(events.count("win_finalize"), 2)

    # Opus Bug 4: memoryiter_next_value() must return PYGEN_RETURN (exhaustion)
    # on a NULL-buffer memoryview with nonzero length, not PYGEN_ERROR without
    # an exception.
    def test_memoryiter_null_buf(self):
        a = (ctypes.c_ubyte * 4).from_address(0)
        m = memoryview(a).cast("B")
        self.assertEqual(len(m), 4)
        self.assertEqual(list(m), [])
        for _ in m:
            self.fail("NULL-buffer memoryview iterator must be empty")
        with self.assertRaises(StopIteration):
            next(iter(m))

    # Opus Bug 7: operator.methodcaller must snapshot keyword arguments at
    # construction time (matching upstream's vectorcall snapshot).
    def test_methodcaller_snapshot_kwds(self):
        class A:
            def f(self, *args, **kw):
                return args, kw

        mc = operator.methodcaller("f", 10, x=1)
        self.assertEqual(mc(A()), ((10,), {"x": 1}))

        mutated = False
        for r in gc.get_referents(mc):
            if isinstance(r, dict):
                r["x"] = 2
                r["y"] = 3
                mutated = True
        self.assertTrue(mutated)
        self.assertEqual(mc(A()), ((10,), {"x": 1}))

        # Verify pickle/repr compatibility on a fresh instance.
        mc2 = operator.methodcaller("f", 1, x=2)
        self.assertEqual(repr(mc2), "operator.methodcaller('f', 1, x=2)")
        for proto in range(pickle.HIGHEST_PROTOCOL + 1):
            roundtripped = pickle.loads(pickle.dumps(mc2, proto))
            self.assertEqual(roundtripped(A()), ((1,), {"x": 2}))

        # Cyclic GC still collects methodcaller cleanly.
        class Holder:
            pass

        h = Holder()
        wr = weakref.ref(h)
        h.mc = operator.methodcaller("f", h, k=h)
        del h
        gc.collect()
        self.assertIsNone(wr())

    # Opus Bug 8: reversed() must require sq_length (_PyValue_SequenceSize),
    # rejecting C types that only define mp_length + sq_item.
    def test_reversed_mp_length_only_non_sequence(self):
        class Slot(ctypes.Structure):
            _fields_ = [("slot", ctypes.c_int), ("pfunc", ctypes.c_void_p)]

        class Spec(ctypes.Structure):
            _fields_ = [
                ("name", ctypes.c_char_p),
                ("basicsize", ctypes.c_int),
                ("itemsize", ctypes.c_int),
                ("flags", ctypes.c_uint),
                ("slots", ctypes.POINTER(Slot)),
            ]

        length_cb = ctypes.PYFUNCTYPE(ctypes.c_ssize_t, ctypes.py_object)(lambda o: 3)
        item_cb = ctypes.PYFUNCTYPE(
            ctypes.py_object, ctypes.py_object, ctypes.c_ssize_t
        )(lambda o, i: i)
        slots = (Slot * 3)(
            Slot(4, ctypes.cast(length_cb, ctypes.c_void_p).value),   # Py_mp_length
            Slot(44, ctypes.cast(item_cb, ctypes.c_void_p).value),    # Py_sq_item
            Slot(0, None),
        )
        spec = Spec(b"m.X", 0, 0, 0, slots)

        from_spec = ctypes.pythonapi.PyType_FromSpec
        from_spec.restype = ctypes.py_object
        from_spec.argtypes = [ctypes.POINTER(Spec)]
        cls = from_spec(ctypes.byref(spec))
        with self.assertRaisesRegex(TypeError, r"is not a sequence"):
            reversed(cls())

    # Neon R71-N04: _ctypes keepref_prune_forked_locked() must match frames by
    # monotonic tstate->id, not raw PyThreadState * address (which child
    # threads deterministically recycle after fork).
    @support.requires_fork()
    def test_ctypes_fork_tstate_reuse_prunes_keepref(self):
        code = """
import _thread
import ctypes
import gc
import os
import threading

PyThreadState_Get = ctypes.pythonapi.PyThreadState_Get
PyThreadState_Get.restype = ctypes.c_void_p

Arr = ctypes.py_object * 200
arr = Arr()
arr[198] = 1
ready = threading.Event()
go = threading.Event()
t1_ts = [0]

class PauseKey:
    def __hash__(self):
        return hash("c7")
    def __eq__(self, other):
        if other == "c7":
            t1_ts[0] = PyThreadState_Get()
            ready.set()
            go.wait(5.0)
        return False

arr._objects[PauseKey()] = 123

def worker():
    arr[199] = "from_worker"

t = threading.Thread(target=worker, daemon=True)
t.start()
assert ready.wait(5.0)

pid = os.fork()
if pid == 0:
    done = _thread.allocate_lock()
    matched = [False]
    def child_worker():
        global arr
        try:
            ts2 = PyThreadState_Get()
            if ts2 == t1_ts[0]:
                matched[0] = True
                arr = None
                gc.collect()
                gc.collect()
                buf = (ctypes.c_char * 64)()
                ctypes.memmove(ctypes.addressof(buf), ctypes.addressof(buf), 64)
        finally:
            done.release()
    for _ in range(16):
        done.acquire()
        _thread.start_new_thread(child_worker, ())
        done.acquire()
        done.release()
        if matched[0]:
            break
    os._exit(0)
else:
    _, st = os.waitpid(pid, 0)
    go.set()
    t.join(5.0)
    assert os.WIFEXITED(st) and os.WEXITSTATUS(st) == 0, f"bad status: {st}"
"""
        script_helper.assert_python_ok("-c", code)

    # Opus latent note: select.select() seq2set() clears local o after transfer
    # to fd2obj so subsequent error exits cannot double-decref a prior item.
    def test_select_seq2set_error_cleanup(self):
        rfd, wfd = os.pipe()
        self.addCleanup(os.close, rfd)
        self.addCleanup(os.close, wfd)

        class GoodFD:
            def fileno(self):
                return rfd

        class BadFD:
            def fileno(self):
                raise RuntimeError("boom")

        with self.assertRaisesRegex(RuntimeError, "boom"):
            select.select([GoodFD(), BadFD()], [], [], 0)


if __name__ == "__main__":
    unittest.main()
