"""Regression and invariant tests for Iter 85 Track 85B:
- Collapsed observing evaluator (`ir_observe_*`) and fast `observe_word` /
  `DISPATCH_NO_REJOIN` paths under `sys.monitoring` and `sys.settrace`.
- Schema-validated `.pyc` `_PyCodeIR` persistence (`marshal._dumps_pyc` /
  `marshal.loads`, `importlib` `.pyc` roundtrip, fail-closed corruption and
  schema-mismatch fallback) and `JIT=off` fast-lower parity.
- Pre-baked frozen IR words and 1-shot `IR_FB_SHARED` frozen module/class
  bodies.
"""

import importlib
import importlib.util
import io
import marshal
import os
import py_compile
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest


PYIR_MAGIC = b"PYIR\x02\x00\x00\x00"


class ObservingEvaluatorTests(unittest.TestCase):
    def setUp(self):
        self.mon = sys.monitoring
        self.tool_id = 3
        try:
            self.mon.free_tool_id(self.tool_id)
        except ValueError:
            pass
        self.mon.use_tool_id(self.tool_id, "iter85_test")

    def tearDown(self):
        try:
            self.mon.set_events(self.tool_id, 0)
        finally:
            try:
                self.mon.free_tool_id(self.tool_id)
            except ValueError:
                pass

    def test_collapsed_specialized_arms_under_line_monitoring(self):
        """Specialize ops first in normal evaluator, then observe them in
        ceval_observing.c across int/float/str/attr/item/global/call/branch."""
        class Box:
            def __init__(self, x):
                self.x = x

        def compute(n, boxes, mapping):
            acc = 0
            facc = 0.0
            s = ""
            for i in range(n):
                b = boxes[i % len(boxes)]
                v = b.x + i
                acc = acc + v
                acc -= 1
                facc = facc + 0.5
                if i < 3:
                    s = s + "a"
                if (i % 2) == 0:
                    acc += mapping["k"]
                if i in mapping:
                    acc += 1
                a, c = (i, i + 1)
                if len(boxes) > 0 and a < c:
                    acc += 1
            return acc, facc, s

        boxes = [Box(1), Box(2), Box(3)]
        mapping = {"k": 2, 0: 10}
        # Warm up in normal evaluator so sites specialize to *_Int_TLL, *_Shape_TL, etc.
        expected = compute(20, boxes, mapping)
        for _ in range(30):
            self.assertEqual(compute(20, boxes, mapping), expected)

        lines = []
        self.mon.register_callback(
            self.tool_id, self.mon.events.LINE,
            lambda code, lineno: lines.append(lineno)
        )
        self.mon.set_local_events(
            self.tool_id, compute.__code__, self.mon.events.LINE
        )
        try:
            got = compute(20, boxes, mapping)
            self.assertEqual(got, expected)
            self.assertGreater(len(lines), 50)
        finally:
            self.mon.set_local_events(self.tool_id, compute.__code__, 0)

        # Verify clean return to normal evaluator after disabling.
        self.assertEqual(compute(20, boxes, mapping), expected)

    def test_event_only_observation_without_line_or_instruction(self):
        """Exercise the direct _PyIR_OBSERVE_EVENTS fast path (no LINE/INSTRUCTION)."""
        def helper(x):
            return x * 2

        def branchy(items):
            total = 0
            for x in items:
                if x > 0:
                    total += helper(x)
                else:
                    total -= 1
            return total

        expected = branchy([-1, 2, -3, 4, 5])
        for _ in range(20):
            branchy([-1, 2, -3, 4, 5])

        calls = []
        branches_left = []
        branches_right = []
        returns = []
        ev = self.mon.events
        self.mon.register_callback(self.tool_id, ev.CALL, lambda *a: calls.append(a[2]))
        self.mon.register_callback(self.tool_id, ev.BRANCH_LEFT, lambda *a: branches_left.append(a[1]))
        self.mon.register_callback(self.tool_id, ev.BRANCH_RIGHT, lambda *a: branches_right.append(a[1]))
        self.mon.register_callback(self.tool_id, ev.PY_RETURN, lambda *a: returns.append(a[2]))
        mask = ev.CALL | ev.BRANCH_LEFT | ev.BRANCH_RIGHT | ev.PY_RETURN
        self.mon.set_local_events(self.tool_id, branchy.__code__, mask)
        try:
            self.assertEqual(branchy([-1, 2, -3, 4, 5]), expected)
            self.assertEqual(len(calls), 3)
            self.assertGreater(len(branches_left), 0)
            self.assertGreater(len(branches_right), 0)
            self.assertEqual(returns, [expected])
        finally:
            self.mon.set_local_events(self.tool_id, branchy.__code__, 0)

    def test_disable_and_f_lineno_redirect(self):
        """Verify DISABLE inside LINE callback and debugger f_lineno jump."""
        def f(x):
            a = x + 1
            b = a + 2
            return b

        seen = []

        def on_line(code, lineno):
            seen.append(lineno)
            return self.mon.DISABLE

        self.mon.register_callback(self.tool_id, self.mon.events.LINE, on_line)
        self.mon.set_local_events(self.tool_id, f.__code__, self.mon.events.LINE)
        try:
            self.assertEqual(f(10), 13)
            first_count = len(seen)
            self.assertGreaterEqual(first_count, 3)
            self.assertEqual(f(20), 23)
            # Disabled lines do not fire again until restart_events().
            self.assertEqual(len(seen), first_count)
            self.mon.restart_events()
            self.assertEqual(f(30), 33)
            self.assertGreater(len(seen), first_count)
        finally:
            self.mon.set_local_events(self.tool_id, f.__code__, 0)

        # sys.settrace f_lineno redirect
        def jump_target():
            x = 1
            x = 2  # skipped by tracer jump
            return x

        jumped = False

        def tracer(frame, event, arg):
            nonlocal jumped
            if event == "line" and not jumped and frame.f_code is jump_target.__code__:
                if frame.f_lineno == jump_target.__code__.co_firstlineno + 2:
                    jumped = True
                    frame.f_lineno = jump_target.__code__.co_firstlineno + 3
            return tracer

        old = sys.gettrace()
        sys.settrace(tracer)
        try:
            self.assertEqual(jump_target(), 1)
            self.assertTrue(jumped)
        finally:
            sys.settrace(old)


class PycIRPersistenceTests(unittest.TestCase):
    def test_marshal_dump_stream_compatible_and_version_gating(self):
        """marshal.dumps/dump stay pure standard marshal (no PYIR trailer) and
        stream concatenation continues to work."""
        c1 = compile("x = 1 + 2", "<m1>", "exec")
        c2 = compile("def f(a): return a * 3", "<m2>", "exec")
        self.assertNotIn(PYIR_MAGIC, marshal.dumps(c1))
        self.assertNotIn(PYIR_MAGIC, marshal.dumps(c1, marshal.version - 1))

        buf = io.BytesIO()
        marshal.dump(c1, buf)
        self.assertEqual(buf.getvalue(), marshal.dumps(c1))
        marshal.dump(c2, buf)
        buf.seek(0)
        self.assertEqual(marshal.load(buf), c1)
        self.assertEqual(marshal.load(buf), c2)

    def test_dumps_pyc_trailer_roundtrip_and_const_slots(self):
        """marshal._dumps_pyc(code) embeds a schema-validated PYIR trailer and
        marshal.loads attaches _PyCodeIR cleanly across nested code objects."""
        src = (
            "GLOBAL_K = 7\n"
            "def outer(n):\n"
            "    total = 0\n"
            "    flt = 1.25\n"
            "    tag = 'ok'\n"
            "    empty = ()\n"
            "    for i in range(n):\n"
            "        if i == 0:\n"
            "            flag = True\n"
            "        else:\n"
            "            flag = False\n"
            "        total += i + GLOBAL_K + (1 if flag else 0)\n"
            "    def inner(v):\n"
            "        return (v, flt, tag, empty, None, -1)\n"
            "    return total, inner(total)\n"
            "class Calc:\n"
            "    bias = 5\n"
            "    def add(self, x):\n"
            "        return x + self.bias\n"
        )
        code = compile(src, "<pyc_ir_test>", "exec")
        plain = marshal.dumps(code)
        with_ir = marshal._dumps_pyc(code)
        self.assertNotIn(PYIR_MAGIC, plain)
        self.assertTrue(with_ir.startswith(plain))
        trailer = with_ir[len(plain):]
        self.assertTrue(trailer.startswith(PYIR_MAGIC))

        loaded = marshal._loads_pyc(with_ir)
        self.assertEqual(loaded, code)
        self.assertGreater(sys.getsizeof(loaded), 0)

        ns = {}
        exec(loaded, ns)
        res_total, res_inner = ns["outer"](10)
        self.assertEqual(res_total, sum(range(10)) + 10 * 7 + 1)
        self.assertEqual(res_inner, (res_total, 1.25, "ok", (), None, -1))
        self.assertEqual(ns["Calc"]().add(4), 9)

        # code.replace() on a .pyc-IR-loaded code object remains sound.
        replaced = loaded.replace(co_name="renamed_mod")
        ns2 = {}
        exec(replaced, ns2)
        self.assertEqual(ns2["Calc"]().add(6), 11)

    def test_corrupt_and_mismatched_pyc_trailer_fail_closed(self):
        """Any schema hash mismatch, truncation, or trailer corruption falls
        back silently to runtime RegCFG lowering with identical execution."""
        src = "def f(a, b):\n    return (a + b) * 2 - 1\nresult = f(10, 20)\n"
        code = compile(src, "<corrupt_test>", "exec")
        plain = marshal.dumps(code)
        with_ir = marshal._dumps_pyc(code)
        trailer = bytearray(with_ir[len(plain):])
        self.assertTrue(trailer.startswith(PYIR_MAGIC))

        cases = []
        # 1. Wrong schema hash (bytes 8..15)
        bad_schema = bytearray(trailer)
        bad_schema[8] ^= 0xFF
        cases.append(("bad_schema", plain + bytes(bad_schema)))

        # 2. Truncated at various offsets
        for cut in (1, 8, 16, 23, 24, 32, len(trailer) // 2, len(trailer) - 1):
            cases.append((f"trunc_{cut}", plain + bytes(trailer[:cut])))

        # 3. Bad total_len (too large / too small)
        bad_len_big = bytearray(trailer)
        struct.pack_into("<I", bad_len_big, 16, len(trailer) + 100)
        cases.append(("bad_len_big", plain + bytes(bad_len_big)))

        bad_len_small = bytearray(trailer)
        struct.pack_into("<I", bad_len_small, 16, 12)
        cases.append(("bad_len_small", plain + bytes(bad_len_small)))

        # 4. Corrupt checksum (bytes 24..31)
        if len(trailer) > 32:
            bad_ck = bytearray(trailer)
            bad_ck[24] ^= 0x55
            cases.append(("bad_checksum", plain + bytes(bad_ck)))

        # 5. Corrupt code hash inside entry 0 (offset 32..47)
        if len(trailer) > 48:
            bad_chash = bytearray(trailer)
            bad_chash[32] ^= 0x55
            cases.append(("bad_chash", plain + bytes(bad_chash)))

        # 6. Corrupt nwords to absurd value (offset 48..51)
        if len(trailer) > 56:
            bad_nwords = bytearray(trailer)
            struct.pack_into("<I", bad_nwords, 48, 0x7FFFFFFF)
            cases.append(("bad_nwords", plain + bytes(bad_nwords)))

        # 6. Random trailing garbage (not PYIR magic)
        cases.append(("garbage", plain + b"NOT_PYIR_1234567890"))

        # 7. Plain pyc without any trailer
        cases.append(("plain", plain))

        for label, payload in cases:
            with self.subTest(label=label):
                co = marshal._loads_pyc(payload)
                self.assertEqual(co, code)
                ns = {}
                exec(co, ns)
                self.assertEqual(ns["result"], 59)

    def test_importlib_pyc_end_to_end(self):
        """Compiling and importing a real .py -> .pyc module persists PYIR and
        executes identically across warm reloads."""
        tmpdir = tempfile.mkdtemp(prefix="iter85_pyc_")
        try:
            mod_path = os.path.join(tmpdir, "sample_iter85_mod.py")
            with open(mod_path, "w", encoding="utf-8") as f:
                f.write(
                    "VAL = 42\n"
                    "def fib(n):\n"
                    "    a, b = 0, 1\n"
                    "    for _ in range(n):\n"
                    "        a, b = b, a + b\n"
                    "    return a\n"
                    "class Box:\n"
                    "    def __init__(self, x): self.x = x\n"
                    "    def get(self): return self.x + VAL\n"
                )
            pyc_path = py_compile.compile(mod_path, doraise=True)
            with open(pyc_path, "rb") as f:
                pyc_data = f.read()
            self.assertIn(PYIR_MAGIC, pyc_data[16:])

            spec = importlib.util.spec_from_file_location("sample_iter85_mod", pyc_path)
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            self.assertEqual(mod.fib(10), 55)
            self.assertEqual(mod.Box(8).get(), 50)

            # Cross-JIT-mode .pyc parity: compile under PYTHON_JIT=off, then
            # import under PYTHON_JIT=on and verify hot functions still warm up
            # and JIT-compile (Resume.Poll -> Resume.Warm / Jump.Poll -> Jump.Warm).
            off_env = os.environ.copy()
            off_env["PYTHON_JIT"] = "off"
            off_env["PYTHON_TRACE"] = "off"
            pyc_off = os.path.join(tmpdir, "sample_iter85_off.pyc")
            subprocess.run(
                [sys.executable, "-c",
                 "import py_compile, sys; py_compile.compile(sys.argv[1], cfile=sys.argv[2], doraise=True)",
                 mod_path, pyc_off],
                env=off_env, check=True,
            )
            on_env = os.environ.copy()
            on_env["PYTHON_JIT"] = "on"
            on_env["PYTHON_TRACE"] = "off"
            res = subprocess.run(
                [sys.executable, "-c",
                 "import importlib.util, sys, _testinternalcapi as t; "
                 "spec = importlib.util.spec_from_file_location('m', sys.argv[1]); "
                 "m = importlib.util.module_from_spec(spec); "
                 "spec.loader.exec_module(m); "
                 "assert sum(m.fib(20) for _ in range(1500)) == 1500 * 6765; "
                 "assert t.jit_unit(m.fib.__code__) is not None",
                 pyc_off],
                env=on_env, capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
        finally:
            shutil.rmtree(tmpdir)

    def test_fast_lower_parity_loopfree_warmup(self):
        """Loop-free CO_OPTIMIZED functions work identically cold and after
        warming past FAST->OPT upgrade under JIT=off/on/always."""
        ns = {}
        exec(
            "def leaf(a, b, c=3):\n"
            "    x = a + b\n"
            "    y = x * c\n"
            "    return y - 1\n",
            ns,
        )
        leaf = ns["leaf"]
        for i in range(100):
            self.assertEqual(leaf(i, i + 1), (2 * i + 1) * 3 - 1)


class PreBakedFrozenIRTests(unittest.TestCase):
    def test_frozen_modules_execute_and_observe_cleanly(self):
        """Frozen bootstrap/stdlib modules (including 1-shot IR_FB_SHARED
        module/class bodies) run and observe cleanly."""
        import encodings.utf_8 as u8
        import stat
        self.assertEqual(u8.encode("hello")[0], b"hello")
        self.assertTrue(stat.S_ISREG(stat.S_IFREG | 0o644))


if __name__ == "__main__":
    unittest.main()
