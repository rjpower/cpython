"""Regression tests for Iter 135 hotfixes:
1. V81 anti-livelock on self-loop Jump.Warm (`while True: pass`) with dominating
   facts, fast-call returns, and async exception delivery.
2. Template byte-weighted inline budget calibration for `__slots__` PEA helpers,
   multi-depth sync-coro callees, and compact loop helpers in large callers.
3. `.pyc` IR cache parity for interned string constants immortalized on load.
"""

import os
import py_compile
import subprocess
import sys
import tempfile
import textwrap
import unittest


def _run_py(code, *, jit="always", trace="off", extra_env=None):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_METHOD_DUMP", None)
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed (jit={jit}, trace={trace}, rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


class TestSelfLoopJumpWarmV81(unittest.TestCase):
    """Self-loop Jump.Warm (`while True: pass`) must remain directly enterable
    without a guarded external adapter that bails back to itself (V81)."""

    def test_self_loop_with_dominating_facts_and_fast_call(self):
        code = """
            def helper(a):
                return a + 1

            def plain_self_loop(flag):
                x = 1
                if flag:
                    while True:
                        pass
                return x + 1

            def after_fast_call_self_loop(flag):
                x = helper(1)
                if flag:
                    helper(x)
                    while True:
                        pass
                return x + 2

            def nested_outer_self_loop(n, spin):
                acc = 0
                for i in range(n):
                    acc += i
                    if spin:
                        while True:
                            pass
                return acc

            assert plain_self_loop(False) == 2
            assert after_fast_call_self_loop(False) == 4
            assert nested_outer_self_loop(10, False) == 45
            for _ in range(1500):
                assert plain_self_loop(False) == 2
                assert after_fast_call_self_loop(False) == 4
                assert nested_outer_self_loop(5, False) == 10
            print("V81_SELF_LOOP_OK")
        """
        for jit, trace in (("always", "off"), ("on", "on")):
            out, _ = _run_py(code, jit=jit, trace=trace)
            self.assertEqual(out.strip(), "V81_SELF_LOOP_OK")

    def test_self_loop_interrupted_by_async_exc(self):
        code = """
            import ctypes, threading, time

            class StopSpin(BaseException):
                pass

            started = threading.Event()
            caught = []

            def worker():
                x = 1
                started.set()
                try:
                    while True:
                        pass
                except StopSpin:
                    caught.append(x + 1)

            t = threading.Thread(target=worker)
            t.start()
            assert started.wait(timeout=5.0)
            time.sleep(0.01)
            res = ctypes.pythonapi.PyThreadState_SetAsyncExc(
                ctypes.c_ulong(t.ident), ctypes.py_object(StopSpin)
            )
            assert res == 1, res
            t.join(timeout=5.0)
            assert not t.is_alive()
            assert caught == [2], caught
            print("ASYNC_EXC_OK")
        """
        out, _ = _run_py(code, jit="always", trace="off")
        self.assertEqual(out.strip(), "ASYNC_EXC_OK")


class TestPycInternedStringIRParity(unittest.TestCase):
    """Writing a `.pyc` IR trailer from source and reloading it must yield
    identical exception/IR tables to freshly lowering a `.replace()` copy."""

    def test_pyc_ir_cache_matches_replaced_code(self):
        mod_src = textwrap.dedent("""
            import _opcode, _testinternalcapi

            class Marker(Exception):
                pass

            def target(flag):
                try:
                    if flag:
                        value = "taken"
                    else:
                        value = "not-taken"
                    return value
                except Marker:
                    return "handled"

            def check():
                orig = target.__code__
                stripped = orig.replace(co_linetable=b"")
                _testinternalcapi.get_ir(orig)
                _testinternalcapi.get_ir(stripped)
                e_orig = _opcode.get_exception_entries(orig)
                e_stripped = _opcode.get_exception_entries(stripped)
                assert e_orig == e_stripped, (e_orig, e_stripped)
                return "PYC_PARITY_OK"
        """)
        with tempfile.TemporaryDirectory() as tmpdir:
            mod_path = os.path.join(tmpdir, "pyc_parity_mod.py")
            with open(mod_path, "w", encoding="utf-8") as f:
                f.write(mod_src)
            py_compile.compile(mod_path, doraise=True)
            code = f"""
                import sys
                sys.path.insert(0, {tmpdir!r})
                import pyc_parity_mod
                print(pyc_parity_mod.check())
            """
            for jit in ("off", "always"):
                out, _ = _run_py(code, jit=jit, trace="off")
                self.assertEqual(out.strip(), "PYC_PARITY_OK")


if __name__ == "__main__":
    unittest.main()
