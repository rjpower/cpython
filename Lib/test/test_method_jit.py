"""Tests for the M8 direct-lowering SSA method JIT (PYTHON_JIT_TIER=method)."""

import gc
import subprocess
import sys
import textwrap
import unittest
from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


def run_m8(code, *, jit="always", tier="method", trace="off", extra_args=()):
    env = {"PYTHON_JIT": jit, "PYTHON_JIT_TIER": tier, "PYTHON_TRACE": trace,
           "__isolated": False}
    res = script_helper.assert_python_ok(*extra_args, "-c", textwrap.dedent(code), **env)
    return res.out.decode().strip()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitTierSelection(unittest.TestCase):

    def test_cli_and_env_tier_selection(self):
        probe = "import sys; print(sys._jit.is_enabled())"
        for args, env in [
            (["-X", "jit=always", "-X", "jit_tier=method"], {"__isolated": False}),
            (["-X", "jit=always", "-X", "jit_tier=cnp"], {"__isolated": False}),
            ([], {"PYTHON_JIT": "always", "PYTHON_JIT_TIER": "method", "__isolated": False}),
            ([], {"PYTHON_JIT": "always", "PYTHON_JIT_TIER": "cnp", "__isolated": False}),
        ]:
            res = script_helper.assert_python_ok(*args, "-c", probe, **env)
            self.assertEqual(res.out.decode().strip(), "True")

    def test_invalid_tier_rejected(self):
        proc = subprocess.run(
            [sys.executable, "-X", "jit_tier=bogus", "-c", "pass"],
            capture_output=True, text=True,
        )
        self.assertNotEqual(proc.returncode, 0)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitExecution(unittest.TestCase):

    def test_arithmetic_overflow_and_errors(self):
        out = run_m8("""
            def int_ops(a, b):
                return (a + b, a - b, a * b, a // b, a % b, -a, a << 2, a >> 1)

            def float_ops(a, b):
                return (a + b, a - b, a * b, a / b)

            def overflow_add():
                x = 1
                for _ in range(128):
                    x += x
                return x

            def overflow_sub_neg():
                lo = -(1 << 50)
                return (lo - 1, -lo, (1 << 50) * (1 << 50))

            for _ in range(5):
                assert int_ops(17, 5) == (22, 12, 85, 3, 2, -17, 68, 8)
                assert float_ops(6.0, 2.0) == (8.0, 4.0, 12.0, 3.0)
                assert overflow_add() == 1 << 128
                assert overflow_sub_neg() == (-(1 << 50) - 1, 1 << 50, 1 << 100)

            nan = float("nan")
            nan_res = float_ops(nan, 1.0)
            assert all(v != v for v in nan_res)

            try:
                int_ops(1, 0)
                assert False
            except ZeroDivisionError:
                pass

            try:
                float_ops(1.0, 0.0)
                assert False
            except ZeroDivisionError:
                pass

            def bad_shift(a, b):
                return a << b
            for _ in range(5):
                assert bad_shift(1, 3) == 8
            try:
                bad_shift(1, -1)
                assert False
            except ValueError:
                pass

            print("OK")
        """)
        self.assertEqual(out, "OK")

    def test_branches_loops_and_containers(self):
        out = run_m8("""
            def classify(n):
                lo = mid = hi = 0
                i = 0
                while i < n:
                    if i < 5:
                        lo += 1
                    elif i < 15:
                        mid += 1
                    else:
                        hi += 1
                    i += 1
                return lo, mid, hi

            def container_ops(seq):
                d = {"a": 1, "b": 2}
                lst = [x * 2 for x in seq]
                lst[0] = 99
                a, b, c = (lst[0], lst[1], d["b"])
                d["c"] = a + b + c
                return lst, d, (a, b, c)

            for _ in range(5):
                assert classify(25) == (5, 10, 10)
                lst, d, tup = container_ops([10, 20, 30])
                assert lst == [99, 40, 60]
                assert d == {"a": 1, "b": 2, "c": 141}
                assert tup == (99, 40, 2)
            print("OK")
        """)
        self.assertEqual(out, "OK")

    def test_guard_misses_deopt_and_polymorphism(self):
        out = run_m8("""
            G = 10

            class CustomAdd:
                def __init__(self, v):
                    self.v = v
                def __add__(self, other):
                    return self.v + other

            def add_any(x, y):
                return x + y + G

            # Warm as int, then deopt to float, str/custom, and mutate global
            for _ in range(10):
                assert add_any(2, 3) == 15
            for _ in range(10):
                assert add_any(2.5, 1.5) == 14.0
            G = 100
            assert add_any(1, 2) == 103
            assert add_any(CustomAdd(5), 7) == 112

            # Shape change and polymorphic attribute/method access
            class A:
                def __init__(self, x):
                    self.x = x
                def val(self):
                    return self.x * 2

            class B:
                def __init__(self, x):
                    self.pad = 0
                    self.x = x
                def val(self):
                    return self.x * 3

            def read_and_call(objs):
                total = 0
                for o in objs:
                    total += o.x + o.val()
                return total

            as_only = [A(i) for i in range(10)]
            for _ in range(5):
                assert read_and_call(as_only) == 135

            mixed = [A(i) if i % 2 == 0 else B(i) for i in range(10)]
            for _ in range(5):
                assert read_and_call(mixed) == sum(
                    i * 3 if i % 2 == 0 else i * 4 for i in range(10)
                )

            # Mutate shape dynamically (delete and re-add attribute)
            a = A(7)
            assert read_and_call([a]) == 21
            a.extra = 99
            del a.x
            try:
                read_and_call([a])
                assert False
            except AttributeError:
                pass
            a.x = 11
            assert read_and_call([a]) == 33

            # Delete global -> NameError
            del G
            try:
                add_any(1, 2)
                assert False
            except NameError:
                pass

            print("OK")
        """)
        self.assertEqual(out, "OK")

    def test_exceptions_tracebacks_and_lasti(self):
        script = """
            import traceback

            def inner(mode):
                if mode == "div":
                    return 1 // 0
                if mode == "key":
                    return {}["missing"]
                if mode == "idx":
                    return [1, 2][5]
                if mode == "attr":
                    return (1).nonexistent
                if mode == "name":
                    return no_such_global_xyz
                return 42

            def middle(mode):
                cleaned = False
                try:
                    return inner(mode)
                except KeyError:
                    return "caught-key"
                finally:
                    cleaned = True

            def capture(mode):
                try:
                    return ("ok", middle(mode))
                except Exception as exc:
                    tb = exc.__traceback__
                    frames = []
                    while tb is not None:
                        frames.append((tb.tb_frame.f_code.co_name,
                                       tb.tb_lineno, tb.tb_lasti))
                        tb = tb.tb_next
                    return (type(exc).__name__, frames)

            for _ in range(5):
                assert capture("ok") == ("ok", 42)
                assert capture("key") == ("ok", "caught-key")

            results = [capture(m) for m in ("div", "idx", "attr", "name")]
            print(repr(results))
        """
        ref = run_m8(script, jit="off", tier="cnp")
        got = run_m8(script, jit="always", tier="method")
        self.assertEqual(got, ref)

    def test_refcount_and_gc_balance(self):
        out = run_m8("""
            import gc, weakref

            destroyed = 0

            class Tracked:
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    global destroyed
                    destroyed += 1

            def work(n, fail_at=-1):
                acc = Tracked(0)
                for i in range(n):
                    tmp = Tracked(i)
                    if i == fail_at:
                        raise RuntimeError("boom")
                    acc = Tracked(acc.v + tmp.v)
                return acc.v

            for _ in range(10):
                assert work(20) == 190
            for _ in range(10):
                try:
                    work(20, fail_at=7)
                    assert False
                except RuntimeError:
                    pass

            # Also exercise weakrefs across guard misses
            refs = []
            def make_and_drop(x):
                obj = Tracked(x)
                refs.append(weakref.ref(obj))
                return obj.v + x

            for _ in range(5):
                assert make_and_drop(5) == 10
            assert make_and_drop(2.5) == 5.0

            gc.collect()
            alive = sum(1 for r in refs if r() is not None)
            assert alive == 0, f"leaked {alive} Tracked objects"
            # 10*(1+20*2) + 10*(1+7*2+1) + 6 = 410 + 160 + 6 = 576
            assert destroyed == 576, f"destroyed={destroyed}"
            print("OK")
        """)
        self.assertEqual(out, "OK")

    def test_deep_recursion(self):
        out = run_m8("""
            import sys

            def recurse(n):
                if n <= 0:
                    return 0
                return 1 + recurse(n - 1)

            old = sys.getrecursionlimit()
            sys.setrecursionlimit(2500)
            try:
                assert recurse(1500) == 1500
                try:
                    recurse(3000)
                    assert False
                except RecursionError:
                    pass
            finally:
                sys.setrecursionlimit(old)
            print("OK")
        """)
        self.assertEqual(out, "OK")

    def test_osr_into_loop_trace(self):
        out = run_m8("""
            import _testinternalcapi as t

            def hot_loop(n):
                s = 0
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            for _ in range(20):
                assert hot_loop(500) == 124750

            unit = t.jit_unit(hot_loop.__code__)
            assert unit is not None and unit["published"]
            entries = t.trace_entries(hot_loop.__code__)
            assert len(entries) == 1, entries
            word, state, aborts, threshold, linked, has_trace, count = entries[0]
            assert state == 2 and linked and has_trace, entries
            exits = sum(t.trace_installed_exits(hot_loop.__code__, word) or [0])
            assert exits >= 1, exits
            print("OK")
        """, jit="on", tier="method", trace="on")
        self.assertEqual(out, "OK")

    def test_code_density_and_eh_frame(self):
        probe = """
            import _testinternalcapi as t

            def loop_sum(n):
                s = 0
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            def fib(n):
                if n < 2:
                    return n
                return fib(n - 1) + fib(n - 2)

            class Pt:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y
                def dist2(self):
                    return self.x * self.x + self.y * self.y

            for _ in range(5):
                assert loop_sum(50) == 1225
                assert fib(12) == 144
                p = Pt(3, 4)
                assert p.dist2() == 25

            out = {}
            for fn in (loop_sum, fib, Pt.dist2):
                u = t.jit_unit(fn.__code__)
                assert u is not None and len(u["eh_frame"]) > 0
                out[fn.__name__] = (u["nwords"], u["hot_bytes"], u["cold_bytes"])
            print(repr(out))
        """
        cnp = eval(run_m8(probe, jit="always", tier="cnp", trace="off"))
        m8 = eval(run_m8(probe, jit="always", tier="method", trace="off"))
        for name in ("loop_sum", "fib", "dist2"):
            cnp_nw, cnp_hot, _ = cnp[name]
            m8_nw, m8_hot, _ = m8[name]
            self.assertEqual(cnp_nw, m8_nw)
            self.assertLess(m8_hot, cnp_hot,
                            f"{name}: M8 hot_bytes ({m8_hot}) not smaller than cnp ({cnp_hot})")

    def test_val_same_immortal_and_inline_values(self):
        out = run_m8("""
            import builtins, pickle

            def is_branch(a, b):
                if a is b:
                    return 1
                return 0

            def is_not_branch(a, b):
                if a is not b:
                    return 1
                return 0

            def is_value(a, b):
                return a is b

            def check_all(fn):
                # Immortal builtin loaded from module dict vs local / closure
                ref = builtins.all
                assert is_branch(fn, ref) == 1
                assert is_not_branch(fn, ref) == 0
                assert is_value(fn, ref) is True
                assert is_branch(fn, builtins.any) == 0
                assert is_value(fn, builtins.any) is False

            for _ in range(5):
                check_all(all)
                assert pickle.loads(pickle.dumps(all)) is all
                # Inline ints: bit 0 is significant (must NOT be masked out)
                assert is_branch(4, 5) == 0
                assert is_not_branch(4, 5) == 1
                assert is_value(4, 5) is False
                assert is_branch(5, 5) == 1
                assert is_value(5, 5) is True
                assert is_branch(0, 1) == 0
                assert is_branch(-2, -1) == 0
                assert is_branch(-1, -1) == 1
                # Inline floats: LSB is significant
                f0 = 1.0
                f1 = float.fromhex("0x1.0000000000001p+0")
                assert is_branch(f0, f1) == 0
                assert is_value(f0, f1) is False
                assert is_branch(f0, 1.0) == 1
                assert is_value(f0, 1.0) is True
                # Immortal singletons
                assert is_branch(None, None) == 1
                assert is_branch(None, True) == 0
                assert is_branch(True, False) == 0
                assert is_branch(True, True) == 1
                # Pointer vs inline int
                assert is_branch(None, 0) == 0
                assert is_value(all, 1) is False
            print("OK")
        """)
        self.assertEqual(out, "OK")

    def test_c_stack_unwind_under_m8(self):
        out = run_m8("""
            import operator, _testinternalcapi as t

            def build(n, fn):
                if n == 0:
                    return fn()
                return operator.call(build, n - 1, fn)

            for name in ("manual_frame_pointer_unwind", "gnu_backtrace_unwind"):
                fn = getattr(t, name, None)
                if fn is None:
                    continue
                try:
                    stack = build(10, fn)
                except RuntimeError:
                    continue
                labels = t.classify_stack_addresses(stack)
                assert labels.count("python") >= 10, (name, labels.count("python"))
            print("OK")
        """)
        self.assertEqual(out, "OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitObservability(unittest.TestCase):

    def _run_dump(self, code, *, extra_args=(), env_extra=None):
        env = {"PYTHON_JIT": "always", "PYTHON_JIT_TIER": "method",
               "PYTHON_TRACE": "off", "__isolated": False}
        if env_extra:
            env.update(env_extra)
        return script_helper.assert_python_ok(
            *extra_args, "-c", textwrap.dedent(code), **env
        )

    def test_method_dump_summary_and_filter(self):
        script = """
            def m8_obs_target(n):
                s = 0
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            def m8_obs_other(x):
                return x + 1

            assert m8_obs_target(10) == 45
            assert m8_obs_other(5) == 6
        """
        for args, env_extra in [
            (["-X", "method_dump=summary"], {"PYTHON_METHOD_FILTER": "m8_obs_target"}),
            ([], {"PYTHON_METHOD_DUMP": "summary", "PYTHON_METHOD_FILTER": "m8_obs_target"}),
            (["-X", "method_dump=summary", "-X", "method_filter=m8_obs_target"], {}),
        ]:
            res = self._run_dump(script, extra_args=args, env_extra=env_extra)
            err = res.err.decode()
            self.assertIn("[m8] m8_obs_target ", err)
            self.assertIn("words=", err)
            self.assertIn("lowered=", err)
            self.assertIn("blocks=", err)
            self.assertIn("hot=", err)
            self.assertIn("cold=", err)
            self.assertIn("miss_copies=", err)
            self.assertIn("sites=1", err)
            self.assertNotIn("[m8] m8_obs_other ", err)
            self.assertNotIn("  B0 ", err)

    def test_method_dump_cfg_ir_all(self):
        script = """
            def m8_dump_loop(n):
                s = 0
                i = 0
                while i < n:
                    s += i
                    i += 1
                return s

            assert m8_dump_loop(10) == 45
        """
        res_cfg = self._run_dump(
            script, extra_args=["-X", "method_dump=cfg"],
            env_extra={"PYTHON_METHOD_FILTER": "m8_dump_loop"},
        )
        err_cfg = res_cfg.err.decode()
        self.assertIn("[m8] m8_dump_loop ", err_cfg)
        self.assertIn("  B0 [hot]", err_cfg)
        self.assertIn("jump_warm(", err_cfg)
        self.assertNotIn("    %0 = ", err_cfg)
        self.assertNotIn("code=[", err_cfg)

        res_ir = self._run_dump(
            script, extra_args=["-X", "method_dump=ir"],
            env_extra={"PYTHON_METHOD_FILTER": "m8_dump_loop"},
        )
        err_ir = res_ir.err.decode()
        self.assertIn("  B0 [hot]", err_ir)
        self.assertIn("    %0 = ", err_ir)
        self.assertNotIn("code=[", err_ir)

        res_all = self._run_dump(
            script, extra_args=["-X", "method_dump=all"],
            env_extra={"PYTHON_METHOD_FILTER": "m8_dump_loop"},
        )
        err_all = res_all.err.decode()
        self.assertIn("  code=[", err_all)
        self.assertIn("frame_size=", err_all)
        self.assertIn("max_tpl_slots=", err_all)
        self.assertIn("  B0 [hot]", err_all)
        self.assertIn("    %0 = ", err_all)

    def test_invalid_method_dump_rejected(self):
        proc = subprocess.run(
            [sys.executable, "-X", "method_dump=bogus", "-c", "pass"],
            capture_output=True, text=True,
        )
        self.assertNotEqual(proc.returncode, 0)
        res = script_helper.assert_python_failure(
            "-c", "pass", PYTHON_METHOD_DUMP="bogus", __isolated=False,
        )
        self.assertIn(b"PYTHON_METHOD_DUMP", res.err)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitInlinedHotPaths(unittest.TestCase):

    def test_inline_take_call_args_and_retire_fixed(self):
        out = run_m8("""
            class Box:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z

                def combine(self, a, b, c):
                    return self.x + self.y + self.z + a + b + c

            def dist2(x, y, z):
                return x * x + y * y + z * z

            def many_args(a, b, c, d, e, f, g, h):
                return a + b + c + d + e + f + g + h

            def recurse_chunks(n):
                if n <= 0:
                    return 0
                return 1 + recurse_chunks(n - 1)

            def call_site_respec(obj, x):
                return obj.m(x)

            class HasMethod:
                def m(self, x):
                    return x + 10

            class HasFuncAttr:
                def __init__(self):
                    self.m = lambda x: x + 20

            closed = []
            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    closed.append(self.tag)

            def retire_with_finalizer(tag):
                t = Tracked(tag)
                return t.tag + 1

            for i in range(600):
                assert dist2(1.5, 2.5, 3.5) == 20.75
                b = Box(1, 2, 3)
                assert b.combine(4, 5, i) == 15 + i
                bm = b.combine
                assert bm(4, 5, i) == 15 + i
                assert many_args(1, 2, 3, 4, 5, 6, 7, i) == 28 + i
                assert retire_with_finalizer(i) == i + 1

            assert len(closed) == 600
            # Cross datastack chunk boundaries on small-frame RetireFixed
            assert recurse_chunks(400) == 400

            # Re-specialize Call.Exact site between self_present=1 and self_present=0
            hm = HasMethod()
            hf = HasFuncAttr()
            for _ in range(300):
                assert call_site_respec(hm, 5) == 15
            for _ in range(300):
                assert call_site_respec(hf, 5) == 25
            assert call_site_respec(hm, 7) == 17

            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_poly_shape_and_poly_method(self):
        script = """
            class C0:
                def __init__(self, v):
                    self.v = v
                def f(self, x):
                    return self.v + x

            class C1:
                def __init__(self, v):
                    self.a = 0
                    self.v = v
                def f(self, x):
                    return self.v * 2 + x

            class C2:
                def __init__(self, v):
                    self.a = 0
                    self.b = 0
                    self.v = v
                def f(self, x):
                    return self.v * 3 + x

            class C3:
                def __init__(self, v):
                    self.a = 0
                    self.b = 0
                    self.c = 0
                    self.v = v
                def f(self, x):
                    return self.v * 4 + x

            class C4:
                def __init__(self, v):
                    self.v = v
                def f(self, x):
                    return self.v * 5 + x

            def m8_poly_probe(objs):
                total = 0
                for o in objs:
                    total += o.v + o.f(1)
                return total

            objs = [C0(1), C1(2), C2(3), C3(4)]
            for _ in range(300):
                assert m8_poly_probe(objs) == (1 + 2) + (2 + 5) + (3 + 10) + (4 + 17)

            # Shadowing an instance method on a PolyMethod site must miss cleanly
            shadow = C1(10)
            shadow.f = lambda x: 1000 + x
            assert m8_poly_probe([shadow]) == 10 + 1001

            # Shape change and 5th type miss
            c0 = C0(5)
            c0.extra = 99
            assert m8_poly_probe([c0, C4(6)]) == (5 + 6) + (6 + 31)
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=cfg", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_JIT_TIER="method", PYTHON_TRACE="off",
            PYTHON_METHOD_FILTER="m8_poly_probe", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[m8] m8_poly_probe ", err)
        self.assertNotIn("cases(fb.PolyShape", err)
        self.assertNotIn("cases(fb.PolyMethod", err)

    def test_ebb_merge_float_and_list_index(self):
        out = run_m8("""
            def m8_vec_step(v1, v2, dx, dy, dz, b1m, b2m):
                v1[0] -= dx * b2m
                v1[1] -= dy * b2m
                v1[2] -= dz * b2m
                v2[0] += dx * b1m
                v2[1] += dy * b1m
                v2[2] += dz * b1m
                return v1[-1] + v2[-1]

            v1 = [10.0, 20.0, 30.0]
            v2 = [1.0, 2.0, 3.0]
            for _ in range(300):
                s = m8_vec_step(v1, v2, 0.5, 1.0, 1.5, 0.2, 0.1)
            assert abs(v1[0] - (10.0 - 300 * 0.05)) < 1e-9
            assert abs(v2[2] - (3.0 + 300 * 0.3)) < 1e-9
            assert abs(s - (v1[2] + v2[2])) < 1e-9

            # Out-of-bounds and non-list miss
            try:
                m8_vec_step([1.0], v2, 1.0, 1.0, 1.0, 1.0, 1.0)
                assert False
            except IndexError:
                pass
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()
