"""Regression tests for Track 128A (Round 72 Opus Bugs 1 & 2, Neon R72-N01 & R72-N02,
and Python/gc_verify.c mark() hardening).

Covers:
  - Bug 1 (Opus Bug 1 / Neon R72-N01): materialize_lazy_attr_errors_in_vec()
    and materialize_lazy_attr_errors_in_list() in Python/gc.c collect
    strong-referenced lazy AttributeError pointers into a raw C gc_objvec
    without allocating Python objects (e.g. PyList_New) while holding raw
    un-refcounted heap pointers, preventing PyRefTracer_CREATE UAF/type
    confusion during gc.get_objects() and gc.get_referrers().
  - Bug 2 (Opus Bug 2): sqlite3.Cursor and sqlite3.Statement omit
    Py_tp_finalize (matching upstream CPython: no Cursor.__del__, live
    cursors/statements during cyclic GC __del__ finalization, and no
    Cursor-subclass + evicted-Statement assert abort) while preserving
    deferred sqlite3_reset() / sqlite3_finalize() via _PyFinalizerQueue
    so window/aggregate finalize() callbacks never run synchronously inside
    Py_DECREF under the JIT.
  - Bug 3 (Neon R72-N02): _PyFrame_MaterializeLazyTB() and
    _PyExc_AfterForkChild() in Objects/exceptions.c hold a strong reference
    to bexc across _PyException_MaterializeLazyTB() and re-validate slot
    ownership before fallback _PyException_DetachLazyTB(), preventing UAF
    and OOB slot access when re-entrancy drops the last external ref + OOM.
  - Hardening note: Python/gc_verify.c mark() rejects pointers into object
    heap pages (t->pages) that are not live object starts.
"""

import ctypes
import gc
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import textwrap
import threading
import unittest

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


_REFTRACER_HELPER_C = r"""
#include <stddef.h>

typedef int (*PyRefTracer)(void *obj, int event, void *data);
extern int PyRefTracer_SetTracer(PyRefTracer tracer, void *data);
extern void *PyObject_CallNoArgs(void *callable);
extern void Py_DecRef(void *o);

static void *g_py_cb = NULL;
static int g_armed = 0;
static int g_skip = 0;
static int g_in_cb = 0;
static int g_create_hits = 0;
static void *g_match_type = NULL;

static int
my_tracer(void *obj, int event, void *data)
{
    if (event != 0) {
        return 0;
    }
    if (g_match_type != NULL) {
        /* PyObject layout: ob_refcnt (8 bytes), ob_type (8 bytes) on 64-bit */
        void *tp = *((void **)((char *)obj + sizeof(void *)));
        if (tp != g_match_type) {
            return 0;
        }
    }
    g_create_hits++;
    if (!g_armed || g_in_cb) {
        return 0;
    }
    if (g_skip > 0) {
        g_skip--;
        return 0;
    }
    g_armed = 0;
    g_in_cb = 1;
    if (g_py_cb != NULL) {
        void *res = PyObject_CallNoArgs(g_py_cb);
        if (res != NULL) {
            Py_DecRef(res);
        }
    }
    g_in_cb = 0;
    return 0;
}

int
install_tracer(void *py_cb, int skip_creates, void *match_type)
{
    g_py_cb = py_cb;
    g_skip = skip_creates;
    g_match_type = match_type;
    g_create_hits = 0;
    g_armed = 1;
    g_in_cb = 0;
    return PyRefTracer_SetTracer(my_tracer, NULL);
}

int
uninstall_tracer(void)
{
    int hits = g_create_hits;
    g_armed = 0;
    g_py_cb = NULL;
    g_match_type = NULL;
    PyRefTracer_SetTracer(NULL, NULL);
    return hits;
}
"""


def _find_cc():
    for cc in ("clang-21", "clang", "gcc", "cc"):
        path = shutil.which(cc)
        if path:
            return path
    return None


def _run_python(code, *, timeout=60):
    return subprocess.run(
        [sys.executable, "-P", "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        timeout=timeout,
    )


class _RefTracerMixin:
    @classmethod
    def _build_reftracer_helper(cls):
        cc = _find_cc()
        if cc is None:
            raise unittest.SkipTest("C compiler not available")
        cls._tmpdir = tempfile.TemporaryDirectory()
        c_path = os.path.join(cls._tmpdir.name, "r72_reftracer_helper.c")
        so_path = os.path.join(cls._tmpdir.name, "r72_reftracer_helper.so")
        with open(c_path, "w", encoding="utf-8") as f:
            f.write(_REFTRACER_HELPER_C)
        res = subprocess.run(
            [cc, "-shared", "-fPIC", "-O2", c_path, "-o", so_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            cls._tmpdir.cleanup()
            raise unittest.SkipTest(f"Failed to build helper: {res.stderr}")
        lib = ctypes.PyDLL(so_path)
        lib.install_tracer.argtypes = [ctypes.py_object, ctypes.c_int, ctypes.c_void_p]
        lib.install_tracer.restype = ctypes.c_int
        lib.uninstall_tracer.argtypes = []
        lib.uninstall_tracer.restype = ctypes.c_int
        cls._rt_lib = lib
        cls._rt_so_path = so_path

    @classmethod
    def _cleanup_reftracer_helper(cls):
        if hasattr(cls, "_tmpdir"):
            cls._tmpdir.cleanup()


class TestR72Bug1GCLazyAttrErrorRefTracer(unittest.TestCase, _RefTracerMixin):
    """Opus Bug 1 / Neon R72-N01: gc.get_objects() & gc.get_referrers() must not
    allocate Python objects (firing PyRefTracer_CREATE) while holding raw GC pointers."""

    @classmethod
    def setUpClass(cls):
        cls._build_reftracer_helper()

    @classmethod
    def tearDownClass(cls):
        cls._cleanup_reftracer_helper()

    def test_gc_get_objects_reftracer_no_list_alloc_mid_scan_and_no_uaf(self):
        class C:
            pass

        class S96:
            __slots__ = ("a", "b", "c", "d", "e", "f", "g", "h", "i", "j")

        c = C()
        victims = []
        for _ in range(150):
            try:
                c.missing_attr_r72
            except AttributeError as e:
                victims.append(e)

        reuse = []
        fired = False

        def on_list_create():
            nonlocal fired
            fired = True
            victims.clear()
            reuse.extend(S96() for _ in range(500))

        # Match only list creations: hit 0 is `result = PyList_New(0)` in
        # _PyGC_GetObjects(); there must NOT be a second list creation inside
        # materialize_lazy_attr_errors_in_vec().
        gc_was_enabled = gc.isenabled()
        gc.disable()
        try:
            self._rt_lib.install_tracer(on_list_create, 1, id(list))
            try:
                objs = gc.get_objects()
            finally:
                list_creates = self._rt_lib.uninstall_tracer()
        finally:
            if gc_was_enabled:
                gc.enable()

        self.assertFalse(fired)
        self.assertEqual(list_creates, 1)
        self.assertEqual(len(victims), 150)
        self.assertGreater(len(objs), 0)
        # All victims should now be materialized cleanly.
        for e in victims:
            self.assertIn("missing_attr_r72", str(e))
        del objs

    def test_gc_get_objects_reftracer_drop_on_materialize_alloc_no_uaf(self):
        # Fire on the VERY FIRST object creation after result list (during
        # _PyException_MaterializeLazy after vec has been released) and reallocate
        # S96 into freed slots; must not crash or trigger type confusion.
        class Foo:
            pass

        class S96:
            __slots__ = ("a", "b", "c", "d", "e", "f", "g", "h", "i", "j")

        def make_lazy():
            try:
                Foo().missing_xyz
            except AttributeError as e:
                return e

        gc.collect()
        lazy_errs = [make_lazy() for _ in range(200)]
        reuse = []
        fired = False

        def on_create():
            nonlocal fired
            fired = True
            lazy_errs.clear()
            reuse.extend(S96() for _ in range(1000))

        self._rt_lib.install_tracer(on_create, 1, None)
        try:
            objs = gc.get_objects()
        finally:
            self._rt_lib.uninstall_tracer()

        self.assertIsInstance(objs, list)
        self.assertGreater(len(objs), 0)
        del objs

    def test_gc_get_referrers_reftracer_no_uaf(self):
        class Foo:
            pass

        class S96:
            __slots__ = ("a", "b", "c", "d", "e", "f", "g", "h", "i", "j")

        foo = Foo()
        victims = []
        for _ in range(150):
            try:
                foo.missing_ref_r72
            except AttributeError as e:
                victims.append(e)

        reuse = []
        fired = False

        def on_list_create():
            nonlocal fired
            fired = True
            victims.clear()
            reuse.extend(S96() for _ in range(500))

        gc_was_enabled = gc.isenabled()
        gc.disable()
        try:
            self._rt_lib.install_tracer(on_list_create, 1, id(list))
            try:
                refs = gc.get_referrers(foo)
            finally:
                list_creates = self._rt_lib.uninstall_tracer()
        finally:
            if gc_was_enabled:
                gc.enable()

        self.assertFalse(fired)
        self.assertEqual(list_creates, 1)
        self.assertEqual(len(victims), 150)
        self.assertIsInstance(refs, list)
        # Also test dropping victims on the first object allocation during
        # materialization (skip=2: result list + args tuple).
        fired2 = False

        def on_any_create():
            nonlocal fired2
            fired2 = True
            victims.clear()
            reuse.extend(S96() for _ in range(500))

        for _ in range(100):
            try:
                foo.missing_ref2_r72
            except AttributeError as e:
                victims.append(e)

        self._rt_lib.install_tracer(on_any_create, 2, None)
        try:
            refs2 = gc.get_referrers(Foo)
        finally:
            self._rt_lib.uninstall_tracer()

        self.assertIsInstance(refs2, list)
        del refs, refs2

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_gc_lazy_attr_error_oom_resilience(self):
        class Marker:
            pass

        m = Marker()
        for k in range(25):
            errs = []
            for _ in range(5):
                try:
                    m.nope_oom
                except AttributeError as e:
                    errs.append(e)
            _testcapi.set_nomemory(k, 1)
            try:
                gc.get_referrers(Marker)
            except MemoryError:
                pass
            finally:
                _testcapi.set_nomemory(1000000, 0)
            for e in errs:
                self.assertIn("nope_oom", str(e))


class TestR72Bug2SqliteCursorStatementLifecycle(unittest.TestCase):
    """Opus Bug 2: sqlite3.Cursor and sqlite3.Statement have no tp_finalize / __del__,
    stay alive during cyclic GC __del__ finalization, and still defer sqlite3_reset /
    sqlite3_finalize safely across JIT loops."""

    def test_bug2a_subcursor_del_evicted_statement_gc_cycle(self):
        gc_was_enabled = gc.isenabled()
        gc.disable()
        try:
            conn = sqlite3.connect(":memory:", cached_statements=1)
            self.addCleanup(conn.close)

            res = []

            class MyCursor(sqlite3.Cursor):
                def __del__(self):
                    res.append(self.fetchall())

            for i in range(10):
                sql = f"values ({i}),({i + 1})"
                # Populate cache first so Statement is older in GC heap than MyCursor.
                conn.execute(sql).fetchall()
                c = conn.cursor(MyCursor)
                c.execute(sql)
                c.me = c
                conn.execute("select 99").fetchall()  # evict Statement from cache
                del c

            gc.collect()
            self.assertEqual(len(res), 10)
            self.assertEqual(sorted(res), [[(i,), (i + 1,)] for i in range(10)])
        finally:
            if gc_was_enabled:
                gc.enable()

    def test_bug2b_cursor_and_statement_have_no_del(self):
        self.assertFalse(hasattr(sqlite3.Cursor, "__del__"))
        conn = sqlite3.connect(":memory:")
        self.addCleanup(conn.close)
        cur = conn.execute("values (1),(2),(3)")
        self.assertFalse(hasattr(cur, "__del__"))
        # Inspect the internal Statement type via gc.get_referents(cur).
        for ref in gc.get_referents(cur):
            if type(ref).__name__ == "Statement":
                self.assertFalse(hasattr(type(ref), "__del__"))
        self.assertEqual(cur.fetchall(), [(1,), (2,), (3,)])

    def test_bug2c_plain_cursor_alive_during_sibling_gc_del(self):
        gc_was_enabled = gc.isenabled()
        gc.disable()
        try:
            conn = sqlite3.connect(":memory:")
            self.addCleanup(conn.close)
            seen = []

            class Sibling:
                def __init__(self, cur):
                    self.cur = cur
                    self.me = self

                def __del__(self):
                    seen.append(self.cur.fetchall())

            cur = conn.execute("values (1),(2),(3)")
            s = Sibling(cur)
            del cur, s
            gc.collect()
            self.assertEqual(seen, [[(1,), (2,), (3,)]])
        finally:
            if gc_was_enabled:
                gc.enable()

    def test_sqlite_window_and_aggregate_deferred_in_jit_loop(self):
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

        class Agg:
            hook = None

            def __init__(self):
                self.n = 0

            def step(self, x):
                self.n += x

            def finalize(self):
                if Agg.hook is not None:
                    h = Agg.hook
                    Agg.hook = None
                    h()
                return self.n

        for cached in (0, 128):
            with self.subTest(cached_statements=cached):
                con = sqlite3.connect(":memory:", cached_statements=cached)
                self.addCleanup(con.close)
                con.create_window_function("w", 1, Win)
                con.create_aggregate("agg", 1, Agg)
                con.execute("create table t(x)")
                con.executemany("insert into t values(?)", [(i,) for i in range(10)])
                win_sql = (
                    "select w(x) over (order by x rows between 1 preceding and 1 following) from t"
                )
                agg_sql = "select x, agg(x) from t group by x"

                class Obj:
                    pass

                def hot_cse(o, lst):
                    s = 0
                    for i in range(len(lst)):
                        a = o.y
                        lst[i] = None
                        b = o.y
                        s += b - a
                    return s

                def hot_uaf(o, lst):
                    s = 0
                    for i in range(len(lst)):
                        a = o.y
                        lst[i] = None
                        b = o.y
                        s += a + b
                    return s

                oa = Obj()
                oa.y = 10
                for _ in range(300):
                    self.assertEqual(hot_cse(oa, [object() for _ in range(30)]), 0)
                    self.assertEqual(hot_uaf(oa, [object() for _ in range(30)]), 600)

                # Window function CSE mutation check.
                c = con.execute(win_sql)
                next(c)
                lst = [object() for _ in range(20)]
                lst[10] = c
                del c
                Win.hook = lambda: setattr(oa, "y", 999)
                self.assertEqual(hot_cse(oa, lst), 989)

                # Window function UAF / AttributeError check (both cached and uncached).
                oa.y = 10
                c2 = con.execute(win_sql)
                next(c2)
                lst2 = [object() for _ in range(100)]
                lst2[50] = c2
                del c2

                def evil():
                    del oa.y
                    oa.z = "reallocated"
                    lst2.clear()
                    gc.collect()

                Win.hook = evil
                with self.assertRaises(AttributeError):
                    hot_uaf(oa, lst2)

                # Aggregate function query completes cleanly with cached & uncached stmts.
                agg_events = []
                Agg.hook = lambda: agg_events.append("agg_finalize")
                rows = con.execute(agg_sql).fetchall()
                self.assertEqual(len(rows), 10)
                self.assertTrue(agg_events)

    def test_sqlite_zombie_connection_deferred_stmt_finalize_in_jit_loop(self):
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

        con = sqlite3.connect(":memory:", cached_statements=0)
        con.create_window_function("w", 1, Win)
        con.execute("create table t(x)")
        con.executemany("insert into t values(?)", [(i,) for i in range(5)])
        sql = "select w(x) over (order by x rows between 1 preceding and 1 following) from t"
        cur = con.execute(sql)
        next(cur)
        # Close connection while statement is still active (sqlite3_close_v2 zombie).
        con.close()
        del con

        def drop_in_loop(lst):
            for i in range(len(lst)):
                lst[i] = None

        for _ in range(200):
            drop_in_loop([object() for _ in range(20)])

        lst = [object() for _ in range(20)]
        lst[10] = cur
        del cur
        drop_in_loop(lst)
        gc.collect()
        self.assertIn("win_finalize", events)

    def test_sqlite_cached_stmt_not_reset_under_reused_cursor(self):
        con = sqlite3.connect(":memory:", cached_statements=8)
        self.addCleanup(con.close)
        sql = "values (1),(2),(3)"
        holder = []

        class ReuseInDel:
            def __del__(self):
                c2 = con.execute(sql)
                self.first = next(c2)
                holder.append((self.first, c2))

        c1 = con.execute(sql)
        self.assertEqual(c1.fetchall(), [(1,), (2,), (3,)])
        pair = [ReuseInDel(), c1]
        del c1, pair
        gc.collect()
        self.assertEqual(len(holder), 1)
        first, c2 = holder.pop()
        self.assertEqual(first, (1,))
        self.assertEqual(c2.fetchall(), [(2,), (3,)])

    def test_sqlite_unclosed_cursor_window_shutdown(self):
        proc = _run_python("""
            import os, sqlite3

            ns = {"_write": os.write}
            exec(
                "class Win:\\n"
                "    def __init__(self): self.n = 0\\n"
                "    def step(self, x): self.n += x\\n"
                "    def inverse(self, x): self.n -= x\\n"
                "    def value(self): return self.n\\n"
                "    def finalize(self):\\n"
                "        _write(1, b'WIN_SHUTDOWN_OK\\\\n')\\n"
                "        return self.n\\n",
                ns,
            )

            con = sqlite3.connect(":memory:", cached_statements=0)
            con.create_window_function("w", 1, ns["Win"])
            con.execute("create table t(x)")
            con.executemany("insert into t values(?)", [(i,) for i in range(5)])
            cur = con.execute(
                "select w(x) over (order by x rows between 1 preceding and 1 following) from t"
            )
            next(cur)
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("WIN_SHUTDOWN_OK", proc.stdout)


class TestR72Bug3LazyTBMaterAndAfterFork(unittest.TestCase, _RefTracerMixin):
    """Neon R72-N02: _PyFrame_MaterializeLazyTB() and _PyExc_AfterForkChild() must
    hold a strong reference to bexc across _PyException_MaterializeLazyTB() and
    re-validate slot ownership before fallback _PyException_DetachLazyTB()."""

    @classmethod
    def setUpClass(cls):
        cls._build_reftracer_helper()

    @classmethod
    def tearDownClass(cls):
        cls._cleanup_reftracer_helper()

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_frame_materialize_lazy_tb_reftracer_drop_and_oom(self):
        class HugeExc(Exception):
            __slots__ = tuple(f"s{i}" for i in range(80000))

        holder = []
        fired = False

        def on_create():
            nonlocal fired
            fired = True
            holder.clear()
            _testcapi.set_nomemory(0, 1)

        def make_and_return():
            try:
                raise HugeExc()
            except HugeExc as e:
                holder.append(e)
                del e
            self._rt_lib.install_tracer(on_create, 0, None)
            return

        try:
            make_and_return()
        finally:
            self._rt_lib.uninstall_tracer()
            _testcapi.set_nomemory(1000000, 0)

        self.assertTrue(fired)
        self.assertEqual(holder, [])

    @unittest.skipIf(
        _testcapi is None or not hasattr(os, "fork"),
        "requires _testcapi and os.fork",
    )
    def test_afterfork_child_lazy_tb_reftracer_drop_and_oom(self):
        # Run in a clean single-threaded subprocess so test-runner atfork
        # hooks (e.g. logging) do not interact with set_nomemory(0, 1).
        proc = _run_python(f"""
            import ctypes, os, _testcapi

            lib = ctypes.PyDLL({self._rt_so_path!r})
            lib.install_tracer.argtypes = [ctypes.py_object, ctypes.c_int, ctypes.c_void_p]
            lib.install_tracer.restype = ctypes.c_int
            lib.uninstall_tracer.argtypes = []
            lib.uninstall_tracer.restype = ctypes.c_int

            class HugeExc(Exception):
                __slots__ = tuple(f"s{{i}}" for i in range(80000))

            holder = []

            def on_create():
                holder.clear()
                _testcapi.set_nomemory(0, 1)

            try:
                raise HugeExc()
            except HugeExc as e:
                holder.append(e)
                del e

            lib.install_tracer(on_create, 0, None)
            try:
                pid = os.fork()
            finally:
                lib.uninstall_tracer()
                _testcapi.set_nomemory(1000000, 0)

            if pid == 0:
                os._exit(0)
            _, status = os.waitpid(pid, 0)
            assert not os.WIFSIGNALED(status), f"child signaled: {{os.WTERMSIG(status)}}"
            assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, f"status={{status}}"
            print("FORK_OK")
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "FORK_OK")

    @unittest.skipIf(_testcapi is None, "requires _testcapi")
    def test_frame_materialize_lazy_tb_oom_pure_python(self):
        for k in range(10):
            holder = []

            def f():
                try:
                    raise ValueError("oom_lazy_tb")
                except ValueError as e:
                    holder.append(e)
                _testcapi.set_nomemory(k, 1)
                return

            try:
                f()
            finally:
                _testcapi.set_nomemory(1000000, 0)
            self.assertEqual(len(holder), 1)
            # Accessing __traceback__ after OOM detach must never crash.
            _ = holder[0].__traceback__


class TestR72GCVerifyHardening(unittest.TestCase):
    """Hardening note: Python/gc_verify.c mark() rejects pointers into freed
    blocks inside object heap pages instead of treating them as external objects."""

    @unittest.skipIf(
        _testinternalcapi is None or not hasattr(_testinternalcapi, "gc_verify"),
        "requires _testinternalcapi.gc_verify",
    )
    def test_gc_verify_clean_after_freelists_sqlite_and_lazy_exceptions(self):
        class Box:
            pass

        # Churn tuples, dicts, floats, lists, instances, lazy AttributeErrors,
        # lazy TBs, and sqlite3 cursors/statements to populate freelists and
        # freed mimalloc blocks across object heap pages.
        con = sqlite3.connect(":memory:", cached_statements=2)
        self.addCleanup(con.close)
        for i in range(50):
            b = Box()
            try:
                b.nope
            except AttributeError:
                pass
            c = con.execute(f"values ({i}),({i + 1})")
            next(c)
            del c
            _ = [(j, {j: float(j)}) for j in range(10)]
        gc.collect()
        holes = _testinternalcapi.gc_verify()
        self.assertEqual(holes, [], f"unexpected gc_verify holes: {holes!r}")


if __name__ == "__main__":
    unittest.main()
