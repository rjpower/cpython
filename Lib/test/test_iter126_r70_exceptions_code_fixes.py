"""Regression tests for Round-70 Opus Bugs 1, 5, 6, and 7 (Iter 126B)."""

import ctypes
import gc
import os
import subprocess
import sys
import textwrap
import types
import unittest


def _run_python(code, *, env=None):
    cmd = [sys.executable, "-P", "-W", "ignore::DeprecationWarning", "-c", code]
    proc = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=30,
        env=env,
    )
    return proc


class Iter126BR70ExceptionsCodeTests(unittest.TestCase):
    def test_bug1a_lazy_tb_daemon_shutdown(self):
        code = textwrap.dedent("""
            import threading

            ready = threading.Event()
            never = threading.Event()

            def worker():
                try:
                    object().missing_attr
                except AttributeError as e:
                    ready.set()
                    never.wait()

            t = threading.Thread(target=worker, daemon=True)
            t.start()
            ready.wait()
            print("main exiting cleanly")
        """)
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr!r}")
        self.assertEqual(proc.stdout.strip(), "main exiting cleanly")
        self.assertEqual(proc.stderr, "")

    def test_bug1a_multiple_daemon_threads_in_except(self):
        code = textwrap.dedent("""
            import threading

            n = 4
            barrier = threading.Barrier(n + 1)
            never = threading.Event()

            def worker(idx):
                try:
                    if idx % 2 == 0:
                        object().missing_attr
                    else:
                        raise ValueError(f"boom-{idx}")
                except Exception as e:
                    barrier.wait()
                    never.wait()

            for i in range(n):
                threading.Thread(target=worker, args=(i,), daemon=True).start()
            barrier.wait()
            print("all daemons parked")
        """)
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr!r}")
        self.assertEqual(proc.stdout.strip(), "all daemons parked")
        self.assertEqual(proc.stderr, "")

    @unittest.skipUnless(hasattr(os, "fork"), "requires os.fork")
    def test_bug1b_lazy_tb_fork_child_exit(self):
        code = textwrap.dedent("""
            import os, sys, threading

            ready = threading.Event()
            done = threading.Event()

            def worker():
                try:
                    object().missing_attr
                except AttributeError as e:
                    ready.set()
                    done.wait()

            t = threading.Thread(target=worker)
            t.start()
            ready.wait()

            pid = os.fork()
            if pid == 0:
                sys.exit(0)

            _, st = os.waitpid(pid, 0)
            done.set()
            t.join()
            print("child_exit:", os.waitstatus_to_exitcode(st))
        """)
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr!r}")
        self.assertEqual(proc.stdout.strip(), "child_exit: 0")

    @unittest.skipUnless(hasattr(os, "fork"), "requires os.fork")
    def test_bug1b_fork_child_catches_many_exceptions_and_reads_parent_exc(self):
        code = textwrap.dedent("""
            import os, sys, threading, types

            ready = threading.Event()
            done = threading.Event()
            shared = {}

            def worker():
                try:
                    object().missing_attr
                except AttributeError as e:
                    shared["parent_exc"] = e
                    ready.set()
                    done.wait()

            t = threading.Thread(target=worker)
            t.start()
            ready.wait()

            # Also test forking while the forking thread itself is in an except block.
            try:
                object().fork_thread_missing
            except AttributeError as main_exc:
                pid = os.fork()
                if pid == 0:
                    # 1. Parent thread's exception traceback must be materialized and valid.
                    pe = shared["parent_exc"]
                    assert isinstance(pe.__traceback__, types.TracebackType), pe.__traceback__
                    assert pe.__traceback__.tb_frame.f_code.co_name == "worker"
                    # 2. Forking thread's own exception traceback must still be valid.
                    assert isinstance(main_exc.__traceback__, types.TracebackType)
                    # 3. Catch 24+ exceptions in the child (exceeding lazy_tb table size).
                    caught = []
                    for i in range(24):
                        try:
                            if i % 3 == 0:
                                object().missing_after_fork
                            elif i % 3 == 1:
                                {}[i]
                            else:
                                raise RuntimeError(f"child-{i}")
                        except Exception as ce:
                            caught.append(ce)
                    for ce in caught:
                        assert isinstance(ce.__traceback__, types.TracebackType)
                    sys.exit(0)

            _, st = os.waitpid(pid, 0)
            done.set()
            t.join()
            rc = os.waitstatus_to_exitcode(st)
            assert rc == 0, f"child exited with {rc}"
            print("OK")
        """)
        proc = _run_python(code)
        self.assertEqual(proc.returncode, 0, f"stderr={proc.stderr!r}")
        self.assertEqual(proc.stdout.strip(), "OK")

    def test_bug5_lazy_attrerr_tpname_mismatch(self):
        class Cls:
            pass

        tp_name_offset = 3 * ctypes.sizeof(ctypes.c_void_p)
        tp_name_slot = ctypes.c_char_p.from_address(id(Cls) + tp_name_offset)
        orig = tp_name_slot.value
        if orig != b"Cls":
            self.skipTest(f"unexpected tp_name offset layout: {orig!r}")

        keep = ctypes.create_string_buffer(b"mod.Cls")
        tp_name_slot.value = keep.value
        saved_exc = None
        try:
            try:
                Cls().missing
            except AttributeError as e:
                saved_exc = e
        finally:
            # Restore tp_name BEFORE accessing saved_exc.args to verify
            # snapshot semantics as well as tp_name fidelity.
            tp_name_slot.value = orig

        self.assertIsNotNone(saved_exc)
        self.assertEqual(
            saved_exc.args[0],
            "'mod.Cls' object has no attribute 'missing'",
        )

    def test_bug5_standard_heaptype_rename_snapshot_ascii_and_unicode(self):
        class OrigAscii:
            pass

        try:
            OrigAscii().missing
        except AttributeError as e:
            OrigAscii.__name__ = "RenamedAscii"
            self.assertEqual(
                e.args[0],
                "'OrigAscii' object has no attribute 'missing'",
            )

        UniCls = type("ÜnicodeCls", (), {})
        try:
            UniCls().missing
        except AttributeError as e:
            UniCls.__name__ = "RenamedUni"
            self.assertEqual(
                e.args[0],
                "'ÜnicodeCls' object has no attribute 'missing'",
            )

    def test_bug6_code_replace_valueerror_before_systemerror(self):
        def f():
            pass

        with self.assertRaisesRegex(ValueError, "co_nlocals != len\\(co_varnames\\)"):
            f.__code__.replace(co_varnames=(1,))

        with self.assertRaisesRegex(ValueError, "co_code is malformed"):
            f.__code__.replace(co_varnames=(1,), co_nlocals=1, co_code=b"\0")

        with self.assertRaisesRegex(ValueError, "co_varnames is too small"):
            f.__code__.replace(co_varnames=(1,), co_nlocals=1, co_argcount=5)

        with self.assertRaisesRegex(ValueError, "co_nlocals != len\\(co_varnames\\)"):
            f.__code__.replace(co_cellvars=(1,), co_nlocals=5)

        with self.assertRaisesRegex(ValueError, "co_nlocals != len\\(co_varnames\\)"):
            f.__code__.replace(co_freevars=(1,), co_nlocals=5)

        with self.assertRaisesRegex(SystemError, "non-string found in code slot"):
            f.__code__.replace(co_varnames=(1,), co_nlocals=1)

    def test_bug7_gc_get_referents_lazy_exception(self):
        try:
            object().missing
        except AttributeError as e:
            refs = gc.get_referents(e)
            self.assertTrue(
                any(isinstance(r, types.TracebackType) for r in refs),
                f"missing TracebackType in {refs!r}",
            )
            self.assertTrue(
                any(
                    isinstance(r, tuple)
                    and r == ("'object' object has no attribute 'missing'",)
                    for r in refs
                ),
                f"missing args tuple in {refs!r}",
            )
            self.assertIn("missing", refs)

        try:
            raise ValueError("hello")
        except ValueError as ve:
            refs = gc.get_referents(ve)
            self.assertTrue(
                any(isinstance(r, types.TracebackType) for r in refs),
                f"missing TracebackType in {refs!r}",
            )
            self.assertTrue(
                any(isinstance(r, tuple) and r == ("hello",) for r in refs),
                f"missing args tuple in {refs!r}",
            )

        # Multi-argument gc.get_referents() with multiple lazy exceptions.
        sentinel = object()
        e1 = e2 = None
        try:
            object().first_missing
        except AttributeError as exc1:
            e1 = exc1
            try:
                object().second_missing
            except AttributeError as exc2:
                e2 = exc2
                refs = gc.get_referents(e1, e2, [sentinel])
                tbs = [r for r in refs if isinstance(r, types.TracebackType)]
                tuples = [r for r in refs if isinstance(r, tuple)]
                self.assertGreaterEqual(len(tbs), 2)
                self.assertIn(("'object' object has no attribute 'first_missing'",), tuples)
                self.assertIn(("'object' object has no attribute 'second_missing'",), tuples)
                self.assertIn(sentinel, refs)


if __name__ == "__main__":
    unittest.main()
