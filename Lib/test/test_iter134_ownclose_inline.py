"""Regression tests for path-precise own.Close effects and L1i-aware
byte-weighted inline budgets in the Method JIT."""

import os
import subprocess
import sys
import textwrap
import unittest
from test import support
from test.support import import_helper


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


class TestOwnCloseEffects(unittest.TestCase):
    """Path-precise own.Close effects: safe leaf types and non-last owners
    preserve dominating facts, while containers/finalizers/weakrefs remain
    strict heap barriers."""

    def test_safe_leaf_str_preserves_globals_and_shape_ir(self):
        """Closing a proven exact str across Add.Text upgrades to SAFE_DEALLOC
        and folds dominating global-valid and instance shape guards."""
        code = """
            GLOBAL_VAL = 7

            class Box:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def str_between_globals(s, b):
                x1 = GLOBAL_VAL + b.x
                s = s + "a"
                x2 = GLOBAL_VAL + b.y
                return s, x1 + x2

            b = Box(3, 5)
            out = None
            for _ in range(1500):
                out = str_between_globals("hi", b)
            assert out == ("hia", 22), out
            print("OK")
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        out_jit, err_jit = _run_py(
            code,
            jit="always",
            trace="off",
            extra_env={"PYTHON_METHOD_DUMP": "ir"},
        )
        self.assertEqual(out_off.strip(), "OK")
        self.assertEqual(out_jit.strip(), "OK")

        # Inspect the final specialized IR dump of str_between_globals.
        marker = "[method-jit] str_between_globals "
        idx = err_jit.rfind(marker)
        if idx < 0:
            idx = out_jit.rfind(marker)
            dump = out_jit[idx:]
        else:
            dump = err_jit[idx:]
        self.assertGreaterEqual(idx, 0, "missing IR dump for str_between_globals")
        next_idx = dump.find("[method-jit] ", len(marker))
        if next_idx > 0:
            dump = dump[:next_idx]

        # The str close in Add.Text merge block must carry SAFE_DEALLOC|UNICODE|NODRAIN (#13).
        self.assertIn("own.Close ", dump)
        self.assertIn("#13", dump)
        # Only the first GlobalRead/GetAttr checks Type.version and InlineValues.shape;
        # the second one after `s = s + "a"` must have folded them away.
        self.assertEqual(dump.count("obj.LoadField Type.version"), 1)
        self.assertEqual(dump.count("obj.LoadField InlineValues.shape"), 1)

    def test_safe_leaf_str_loop_licm(self):
        """String concatenation inside a range loop hoists ForIter.Range
        invariants and marks the str close SAFE_DEALLOC|UNICODE."""
        code = """
            GLOBAL_VAL = 11

            class Box:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def str_loop(n, b):
                s = "a"
                acc = 0
                for i in range(n):
                    acc += GLOBAL_VAL + b.x
                    s = s + "b"
                    acc += b.y
                return len(s), acc

            b = Box(2, 4)
            res = None
            for _ in range(1500):
                res = str_loop(8, b)
            assert res == (9, 8 * (11 + 2 + 4)), res
            print("OK")
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        out_jit, err_jit = _run_py(
            code,
            jit="always",
            trace="off",
            extra_env={"PYTHON_METHOD_DUMP": "ir"},
        )
        self.assertEqual(out_off.strip(), "OK")
        self.assertEqual(out_jit.strip(), "OK")

        marker = "[method-jit] str_loop "
        blob = err_jit if marker in err_jit else out_jit
        idx = blob.rfind(marker)
        self.assertGreaterEqual(idx, 0, "missing IR dump for str_loop")
        dump = blob[idx:]
        next_idx = dump.find("[method-jit] ", len(marker))
        if next_idx > 0:
            dump = dump[:next_idx]
        # ForIter.Range block must have its guards hoisted by LICM.
        self.assertIn("[w8 ForIter.Range] [gate] nins=8 guards=0", dump)

    def test_safe_leaf_types_and_non_last_owner_parity(self):
        """Closing exact str, bytes, heap int, float, range, bool, None,
        bytearray, and non-last owners matches JIT=off in hot loops."""
        code = """
            G = 13

            class Box:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def leaf_churn(n, box, shared_obj):
                s = "p"
                bs = b"q"
                big = 1 << 80
                fl = 1.25
                rn = range(1, 5)
                ba = bytearray(b"ab")
                flag = True
                nothing = None
                acc = 0
                for i in range(n):
                    a1 = G + box.x
                    s = s + "z"
                    bs = bs + b"w"
                    big = big + (1 << 70)
                    fl = fl + 0.5
                    rn = range(i, i + 4)
                    ba = bytearray(b"cd")
                    flag = (i & 1) == 0
                    nothing = None
                    # Non-last owner: shared_obj stays alive in param slot
                    alias = shared_obj
                    alias = None
                    a2 = G + box.y
                    acc += a1 + a2 + len(rn) + len(ba) + (1 if flag else 0)
                    if nothing is not None:
                        acc += 1000
                return (len(s), len(bs), big >> 70, int(fl * 2), acc)

            box = Box(4, 6)
            sentinel = object()
            res = None
            for _ in range(1500):
                res = leaf_churn(6, box, sentinel)
            print(repr(res))
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        for jit, trace in (("on", "on"), ("always", "off"), ("always", "always")):
            out, _ = _run_py(code, jit=jit, trace=trace)
            self.assertEqual(out, out_off, f"mismatch in jit={jit}, trace={trace}")

    def test_adversarial_del_and_containers_invalidate_facts(self):
        """own.Close on custom class, list, tuple, dict, and slice holding a
        __del__ finalizer that mutates globals, instance shape, and __class__
        mid-loop MUST invalidate dominating facts identically to JIT=off."""
        code = """
            G = 10

            class BoxA:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            class BoxB:
                x = 100
                y = 200

            class Mutator:
                def __init__(self, box, step):
                    self.box = box
                    self.step = step

                def __del__(self):
                    global G
                    G += 1
                    # Mutate instance attr and trigger shape transition
                    self.box.y += 3
                    if self.step == 2:
                        self.box.extra = 99
                    # Mutate __class__ (invalidates Type.version)
                    if self.step == 4:
                        self.box.__class__ = BoxB

            def run_case(kind):
                global G
                G = 10
                box = BoxA(1, 2)
                holder = None
                total = 0
                for i in range(6):
                    a = G + box.x
                    m = Mutator(box, i)
                    if kind == "direct":
                        holder = m
                    elif kind == "list":
                        holder = [m]
                    elif kind == "tuple":
                        holder = (m, i)
                    elif kind == "dict":
                        holder = {"k": m}
                    elif kind == "slice":
                        holder = slice(m, i)
                    m = None
                    # Overwriting holder triggers own.Close -> __del__
                    holder = None
                    b = G + box.y
                    total += a * 7 + b * 13
                return total, G, type(box).__name__

            def driver():
                out = []
                for kind in ("direct", "list", "tuple", "dict", "slice"):
                    r = None
                    for _ in range(300):
                        r = run_case(kind)
                    out.append((kind, r))
                return out

            print(repr(driver()))
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        for jit, trace in (("on", "on"), ("always", "off"), ("always", "always")):
            out, _ = _run_py(code, jit=jit, trace=trace)
            self.assertEqual(out, out_off, f"mismatch in jit={jit}, trace={trace}")

    def test_adversarial_weakref_callback_invalidates_facts(self):
        """own.Close triggering a weakref callback that mutates globals,
        instance shape, and __class__ mid-loop MUST invalidate facts."""
        code = """
            import weakref

            G = 5

            class BoxA:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            class BoxB:
                x = 50
                y = 75

            class Target:
                pass

            def run_weakref():
                global G
                G = 5
                box = BoxA(2, 3)
                refs = []
                total = 0
                for i in range(6):
                    a = G + box.x
                    t = Target()
                    def cb(_ref, _box=box, _i=i):
                        global G
                        G += 2
                        _box.y += 5
                        if _i == 2:
                            _box.extra = 42
                        if _i == 4:
                            _box.__class__ = BoxB
                    refs.append(weakref.ref(t, cb))
                    # Overwriting t triggers own.Close -> weakref callback
                    t = None
                    b = G + box.y
                    total += a * 11 + b * 17
                return total, G, type(box).__name__

            res = None
            for _ in range(300):
                res = run_weakref()
            print(repr(res))
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        for jit, trace in (("on", "on"), ("always", "off"), ("always", "always")):
            out, _ = _run_py(code, jit=jit, trace=trace)
            self.assertEqual(out, out_off, f"mismatch in jit={jit}, trace={trace}")

    def test_reftracer_destroy_parity_on_safe_leaf_closes(self):
        """SAFE_DEALLOC own.Close on exact str/bytes/int/float/range still
        fires PyRefTracer_DESTROY identically to JIT=off."""
        import_helper.import_module("_testcapi")
        code = """
            import _testcapi

            def leaf_destroy_loop(n):
                s = "a"
                bs = b"b"
                big = 1 << 80
                rn = range(0, 3)
                acc = 0
                for i in range(n):
                    s = s + "c"
                    bs = bs + b"d"
                    big = big + (1 << 70)
                    rn = range(i, i + 3)
                    acc += len(s) + len(bs) + len(rn)
                return acc

            # Warm up JIT before enabling the ref tracer.
            expected = leaf_destroy_loop(10)
            for _ in range(1500):
                assert leaf_destroy_loop(10) == expected

            _testcapi.toggle_reftrace_printer(True)
            try:
                assert leaf_destroy_loop(10) == expected
            finally:
                _testcapi.toggle_reftrace_printer(False)
        """
        out_off, _ = _run_py(code, jit="off", trace="off")

        def count_destroys(stdout):
            counts = {}
            for line in stdout.splitlines():
                if line.startswith("DESTROY "):
                    tp = line.split(" ", 1)[1].strip()
                    counts[tp] = counts.get(tp, 0) + 1
            return counts

        off_counts = count_destroys(out_off)
        self.assertGreaterEqual(off_counts.get("str", 0), 10)
        self.assertGreaterEqual(off_counts.get("bytes", 0), 10)
        self.assertGreaterEqual(off_counts.get("int", 0), 10)
        self.assertGreaterEqual(off_counts.get("range", 0), 10)

        for jit, trace in (("on", "off"), ("always", "off")):
            out_jit, _ = _run_py(code, jit=jit, trace=trace)
            jit_counts = count_destroys(out_jit)
            for tp in ("str", "bytes", "int", "range"):
                self.assertEqual(
                    jit_counts.get(tp, 0),
                    off_counts.get(tp, 0),
                    f"DESTROY {tp} count mismatch in jit={jit}: "
                    f"jit={jit_counts} vs off={off_counts}",
                )


class TestByteWeightedInlineBudget(unittest.TestCase):
    """Template-derived hot-byte inline budgeting caps L1i bloat on heavy
    callees in large callers while continuing to inline compact leaf helpers."""

    def test_l1i_budget_caps_heavy_callees_preserves_leaves(self):
        """A large caller calling a heavy attr/dict/call-dense callee many
        times stays near the 32 KB L1i ceiling, while compact leaf helpers
        still inline cleanly."""
        import_helper.import_module("_testinternalcapi")
        code = """
            import _testinternalcapi as t

            class Obj:
                def __init__(self, a, b, c):
                    self.a = a
                    self.b = b
                    self.c = c
                def calc(self, x):
                    return self.a + self.b + self.c + x

            def leaf_add(x, y):
                return x + y + 1

            def heavy_helper(o, d, k):
                v1 = o.calc(k)
                v2 = o.calc(v1)
                v3 = o.calc(v2)
                d["a"] = v1
                d["b"] = v2
                d["c"] = v3
                return d["a"] + d["b"] + d["c"] + o.a + o.b + o.c

            def big_caller(o, d, n):
                acc = 0
                for i in range(n):
                    x0 = o.a + i
                    x1 = o.b + x0
                    x2 = o.c + x1
                    d["k0"] = x0
                    d["k1"] = x1
                    d["k2"] = x2
                    acc += d["k0"] + d["k1"] + d["k2"]
                    y0 = o.a * 2 + i
                    y1 = o.b * 3 + y0
                    y2 = o.c * 4 + y1
                    d["m0"] = y0
                    d["m1"] = y1
                    d["m2"] = y2
                    acc += d["m0"] + d["m1"] + d["m2"]
                    z0 = o.a + o.b + i
                    z1 = o.b + o.c + z0
                    z2 = o.c + o.a + z1
                    d["n0"] = z0
                    d["n1"] = z1
                    d["n2"] = z2
                    acc += d["n0"] + d["n1"] + d["n2"]
                    w0 = o.a + 1
                    w1 = o.b + 2
                    w2 = o.c + 3
                    d["p0"] = w0
                    d["p1"] = w1
                    d["p2"] = w2
                    acc += d["p0"] + d["p1"] + d["p2"]
                    acc += leaf_add(i, 1)
                    acc += leaf_add(i, 2)
                    acc += leaf_add(i, 3)
                    acc += leaf_add(i, 4)
                    acc += heavy_helper(o, d, i)
                    acc += heavy_helper(o, d, i + 1)
                    acc += heavy_helper(o, d, i + 2)
                    acc += heavy_helper(o, d, i + 3)
                    acc += heavy_helper(o, d, i + 4)
                    acc += heavy_helper(o, d, i + 5)
                    acc += heavy_helper(o, d, i + 6)
                    acc += heavy_helper(o, d, i + 7)
                return acc

            o = Obj(1, 2, 3)
            d = {}
            res = None
            for _ in range(400):
                res = big_caller(o, d, 5)
            u = t.jit_unit(big_caller.__code__)
            hot = u["hot_bytes"] if u else -1
            print(f"{res} {hot}")
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        expected_res = out_off.strip().split()[0]

        out_jit, err_jit = _run_py(
            code,
            jit="always",
            trace="off",
            extra_env={"PYTHON_METHOD_DUMP": "ir"},
        )
        res_jit, hot_str = out_jit.strip().splitlines()[-1].split()
        hot_bytes = int(hot_str)
        self.assertEqual(res_jit, expected_res)
        # Without byte-weighted L1i ceiling, big_caller bloats to ~98 KB hot.
        # With L1i ceiling, hot bytes must remain strictly bounded (< 42 KB).
        self.assertGreater(hot_bytes, 0)
        self.assertLess(hot_bytes, 42000, f"hot_bytes={hot_bytes} exceeded L1i cap")

        # Verify leaf_add was inlined into big_caller while heavy_helper was not.
        marker = "[method-jit] big_caller "
        blob = err_jit if marker in err_jit else out_jit
        idx = blob.rfind(marker)
        self.assertGreaterEqual(idx, 0)
        dump = blob[idx:]
        next_idx = dump.find("[method-jit] ", len(marker))
        if next_idx > 0:
            dump = dump[:next_idx]
        self.assertIn("leaf_add:w", dump, "compact leaf helper should still inline")
        self.assertNotIn("heavy_helper:w", dump, "heavy callee should not bloat large caller")

    def test_small_caller_still_inlines_leaf_and_pea_helpers(self):
        """Compact leaf and tuple-returning PEA helpers in small callers still
        inline cleanly under byte-weighted budgets."""
        code = """
            def make_pair(a, b):
                return (a + 1, b + 2)

            def small_caller(n):
                acc = 0
                for i in range(n):
                    x, y = make_pair(i, i * 2)
                    acc += x + y
                return acc

            res = None
            for _ in range(1500):
                res = small_caller(20)
            print(res)
        """
        out_off, _ = _run_py(code, jit="off", trace="off")
        out_jit, err_jit = _run_py(
            code,
            jit="always",
            trace="off",
            extra_env={"PYTHON_METHOD_DUMP": "ir"},
        )
        self.assertEqual(out_jit.strip().splitlines()[-1], out_off.strip())
        marker = "[method-jit] small_caller "
        blob = err_jit if marker in err_jit else out_jit
        idx = blob.rfind(marker)
        self.assertGreaterEqual(idx, 0)
        dump = blob[idx:]
        next_idx = dump.find("[method-jit] ", len(marker))
        if next_idx > 0:
            dump = dump[:next_idx]
        self.assertIn("make_pair:w", dump, "small PEA helper should still inline")


if __name__ == "__main__":
    unittest.main()
