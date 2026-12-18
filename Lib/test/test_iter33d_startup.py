"""Tests for Track 33D: lean cold FAST lowering and pre-lowered frozen bootstrap IR."""

import codecs
import genericpath
import importlib
import os
import posixpath
import stat
import subprocess
import sys
import threading
import unittest

try:
    import _interpreters
except ImportError:
    _interpreters = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _run_python(args, extra_env=None):
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable] + args,
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestStartupModes(unittest.TestCase):
    def test_cold_startup_flags(self):
        cases = [
            ["-c", "pass"],
            ["-S", "-c", "pass"],
            ["-I", "-c", "pass"],
            ["-X", "frozen_modules=off", "-c", "pass"],
            ["-X", "frozen_modules=on", "-c", "pass"],
            ["-X", "jit=off", "-c", "pass"],
            ["-X", "jit=on", "-c", "pass"],
            ["-X", "jit=always", "-c", "pass"],
            ["-X", "jit=on", "-X", "trace=on", "-c", "pass"],
            ["-c", "import argparse, typing, json, re; print('ok')"],
        ]
        for args in cases:
            with self.subTest(args=args):
                proc = _run_python(args)
                self.assertEqual(
                    proc.returncode, 0,
                    f"args={args} failed: stdout={proc.stdout!r} stderr={proc.stderr!r}",
                )

    def test_regcfg_verify_fallback_on_frozen_startup(self):
        proc = _run_python(
            ["-c", "import os, site, codecs, posixpath, stat, linecache; print('verified')"],
            extra_env={"PYTHONREGCFGVERIFY": "1"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("verified", proc.stdout)

    def test_importlib_reload_frozen_modules(self):
        # Reload frozen stdlib modules in a fresh subprocess so we don't perturb
        # the test runner process state.
        code = (
            "import importlib, stat, genericpath, posixpath, codecs\n"
            "for mod in (stat, genericpath, posixpath, codecs):\n"
            "    reloaded = importlib.reload(mod)\n"
            "    assert reloaded is mod\n"
            "assert posixpath.join('/a', 'b', 'c') == '/a/b/c'\n"
            "assert stat.S_ISREG(stat.S_IFREG | 0o644)\n"
            "assert codecs.encode('hello', 'utf-8') == b'hello'\n"
            "print('reloaded-ok')\n"
        )
        proc = _run_python(["-c", code])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("reloaded-ok", proc.stdout)


class TestFrozenObservation(unittest.TestCase):
    def test_settrace_on_frozen_bootstrap_modules(self):
        events = []

        def tracer(frame, event, arg):
            fn = frame.f_code.co_filename
            if fn.startswith("<frozen "):
                events.append((fn, frame.f_code.co_name, event, frame.f_lineno))
            return tracer

        sys.settrace(tracer)
        try:
            joined = posixpath.join("/usr", "local", "bin")
            norm = posixpath.normpath("/a/b/../c//d")
            common = genericpath._commonprefix(["/abc/def", "/abc/deg"])
            mode = stat.filemode(stat.S_IFREG | 0o644)
            enc_fn = codecs.getencoder("utf-8")
            enc, _ = enc_fn("pyjit")
        finally:
            sys.settrace(None)

        self.assertEqual(joined, "/usr/local/bin")
        self.assertEqual(norm, "/a/c/d")
        self.assertEqual(common, "/abc/de")
        self.assertEqual(mode, "-rw-r--r--")
        self.assertEqual(enc, b"pyjit")

        seen_files = {e[0] for e in events}
        seen_kinds = {e[2] for e in events}
        self.assertIn("<frozen posixpath>", seen_files)
        self.assertIn("<frozen genericpath>", seen_files)
        self.assertIn("<frozen codecs>", seen_files)
        self.assertIn("call", seen_kinds)
        self.assertIn("line", seen_kinds)
        self.assertIn("return", seen_kinds)
        # Every recorded line event must have a positive line number.
        for fn, name, ev, lineno in events:
            if ev == "line":
                self.assertGreater(lineno, 0, f"bad lineno for {fn}:{name}")

    def test_sys_monitoring_on_frozen_bootstrap_modules(self):
        tool_id = sys.monitoring.DEBUGGER_ID
        if sys.monitoring.get_tool(tool_id) is not None:
            self.skipTest("DEBUGGER_ID monitoring tool already in use")

        seen_lines = []
        seen_starts = []

        def on_line(code, line_number):
            if code.co_filename.startswith("<frozen "):
                seen_lines.append((code.co_filename, code.co_name, line_number))

        def on_start(code, offset):
            if code.co_filename.startswith("<frozen "):
                seen_starts.append((code.co_filename, code.co_name, offset))

        sys.monitoring.use_tool_id(tool_id, "test_iter33d")
        try:
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.LINE, on_line
            )
            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, on_start
            )
            sys.monitoring.set_events(
                tool_id,
                sys.monitoring.events.LINE | sys.monitoring.events.PY_START,
            )
            self.assertEqual(posixpath.join("/x", "y"), "/x/y")
            self.assertEqual(genericpath._commonprefix(["foo", "foobar"]), "foo")
            self.assertEqual(stat.filemode(stat.S_IFDIR | 0o755), "drwxr-xr-x")
        finally:
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.LINE, None)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.PY_START, None)
            sys.monitoring.free_tool_id(tool_id)

        self.assertTrue(any(f == "<frozen posixpath>" for f, _, _ in seen_starts))
        self.assertTrue(any(f == "<frozen posixpath>" for f, _, _ in seen_lines))
        self.assertTrue(all(ln > 0 for _, _, ln in seen_lines))

    def test_frozen_exception_traceback_accuracy(self):
        try:
            posixpath.join(b"bytes", "str")
        except TypeError as exc:
            tb = exc.__traceback__
            frames = []
            while tb is not None:
                frames.append((tb.tb_frame.f_code.co_filename, tb.tb_lineno))
                tb = tb.tb_next
            self.assertTrue(
                any(fn == "<frozen posixpath>" and ln > 0 for fn, ln in frames),
                f"unexpected traceback frames: {frames}",
            )
        else:
            self.fail("expected TypeError from posixpath.join(bytes, str)")


class TestSubinterpreters(unittest.TestCase):
    @unittest.skipIf(_interpreters is None, "_interpreters unavailable")
    def test_subinterpreters_share_static_frozen_ir(self):
        script = (
            "import os, posixpath, genericpath, stat, codecs, site, linecache\n"
            "assert posixpath.join('/a', 'b') == '/a/b'\n"
            "assert posixpath.normpath('/a/./b/../c') == '/a/c'\n"
            "assert genericpath._commonprefix(['xyz1', 'xyz2']) == 'xyz'\n"
            "assert stat.filemode(stat.S_IFREG | 0o644) == '-rw-r--r--'\n"
            "assert codecs.decode(b'abc', 'utf-8') == 'abc'\n"
        )
        errors = []

        def worker():
            interp_id = _interpreters.create()
            try:
                exc = _interpreters.run_string(interp_id, script)
                if exc is not None:
                    errors.append(exc)
            finally:
                _interpreters.destroy(interp_id)

        threads = [threading.Thread(target=worker) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])


class TestLeanFastLoweringAndUpgrade(unittest.TestCase):
    def test_call_roles_variants_and_fast_to_opt_upgrade(self):
        # Exercises all call_roles fast paths:
        # 1. Function with no PUSH_NULL (only bound method calls)
        # 2. Single-region function with PUSH_NULL (plain calls, CALL_KW, CALL_FUNCTION_EX)
        # 3. Multi-block function with try/except and branching calls
        # 4. Warmup past _PyJIT_OPT_UPGRADE_WARMUP (128) under jit=on
        ns = {}
        exec(
            """
def helper(a, b, *, c=10):
    return a * 100 + b * 10 + c

def no_push_null_fn(s):
    return s.strip().upper().replace("A", "B")

def single_region_calls(x, y):
    r1 = helper(x, y)
    r2 = helper(x, y, c=3)
    args = (x, y)
    r3 = helper(*args)
    kw = {"c": 7}
    r4 = helper(*args, **kw)
    return r1 + r2 + r3 + r4

def multi_block_calls(flag, x, y):
    try:
        if flag:
            v = helper(x, y, c=5)
        else:
            v = helper(y, x)
    except ValueError:
        v = -1
    return v
""",
            ns,
        )
        no_push_null_fn = ns["no_push_null_fn"]
        single_region_calls = ns["single_region_calls"]
        multi_block_calls = ns["multi_block_calls"]

        for i in range(300):
            self.assertEqual(no_push_null_fn("  abc  "), "BBC")
            expected = (i * 100 + 20 + 10) + (i * 100 + 20 + 3) + (i * 100 + 20 + 10) + (i * 100 + 20 + 7)
            self.assertEqual(single_region_calls(i, 2), expected)
            self.assertEqual(multi_block_calls(i & 1, i, 2),
                             (i * 100 + 25) if (i & 1) else (200 + i * 10 + 10))

    def test_fast_lower_module_and_class_discard_slot_and_exceptions(self):
        # Non-CO_OPTIMIZED (<module> and <class>) code objects always take FAST
        # lowering (skipping calculate_stackdepth and pre-reserving discard slot).
        ns = {}
        exec(
            """
results = []
class Box:
    base = 7
    def compute(self, x, *args, **kwargs):
        total = self.base + x + sum(args) + sum(kwargs.values())
        return total

b = Box()
# Discarded call results exercise the pre-reserved discard slot.
b.compute(1, 2, 3, k=4)
results.append(b.compute(1, 2, 3, k=4))
try:
    1 / 0
except ZeroDivisionError as err:
    results.append(type(err).__name__)
finally:
    results.append("finally")
""",
            ns,
        )
        self.assertEqual(ns["results"], [17, "ZeroDivisionError", "finally"])

    def test_fast_to_opt_upgrade_subprocess_jit_on_and_always(self):
        code = (
            "ns = {}\n"
            "exec('def add_chain(a, b): return (a + b) * 2 + (a - b)\\n', ns)\n"
            "fn = ns['add_chain']\n"
            "total = 0\n"
            "for i in range(400):\n"
            "    total += fn(i, i + 1)\n"
            "assert total == sum((2*i + 1)*2 - 1 for i in range(400))\n"
            "print('upgrade-ok')\n"
        )
        for flags in (["-X", "jit=on"], ["-X", "jit=always"], ["-X", "jit=on", "-X", "trace=on"]):
            with self.subTest(flags=flags):
                proc = _run_python(flags + ["-c", code])
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertIn("upgrade-ok", proc.stdout)


if __name__ == "__main__":
    unittest.main()
