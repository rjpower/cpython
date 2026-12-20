"""Tests for the M8 direct-lowering SSA method JIT (default method JIT)."""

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


def run_m8(code, *, jit="always", trace="off", extra_args=()):
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    res = script_helper.assert_python_ok(*extra_args, "-c", textwrap.dedent(code), **env)
    return res.out.decode().strip()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitActivation(unittest.TestCase):

    def test_cli_and_env_activation(self):
        probe = "import sys; print(sys._jit.is_enabled())"
        for args, env in [
            (["-X", "jit=always"], {"__isolated": False}),
            (["-X", "jit=on"], {"__isolated": False}),
            ([], {"PYTHON_JIT": "always", "__isolated": False}),
            ([], {"PYTHON_JIT": "on", "__isolated": False}),
        ]:
            res = script_helper.assert_python_ok(*args, "-c", probe, **env)
            self.assertEqual(res.out.decode().strip(), "True")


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
        ref = run_m8(script, jit="off")
        got = run_m8(script, jit="always")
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
        """, jit="on", trace="on")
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
        m8 = eval(run_m8(probe, jit="always", trace="off"))
        for name in ("loop_sum", "fib", "dist2"):
            m8_nw, m8_hot, m8_cold = m8[name]
            self.assertGreater(m8_nw, 0, name)
            self.assertGreater(m8_hot, 0, name)
            self.assertLess(m8_hot, m8_nw * 250,
                            f"{name}: M8 hot_bytes ({m8_hot}) unexpectedly large for {m8_nw} words")
            self.assertGreaterEqual(m8_cold, 0, name)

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
        env = {"PYTHON_JIT": "always", "PYTHON_TRACE": "off", "__isolated": False}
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
            self.assertIn("[method-jit] m8_obs_target ", err)
            self.assertIn("words=", err)
            self.assertIn("lowered=", err)
            self.assertIn("blocks=", err)
            self.assertIn("hot=", err)
            self.assertIn("cold=", err)
            self.assertIn("miss_copies=", err)
            self.assertIn("sites=1", err)
            self.assertNotIn("[method-jit] m8_obs_other ", err)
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
        self.assertIn("[method-jit] m8_dump_loop ", err_cfg)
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

    def test_method_dump_inline_channel(self):
        script = """
            def mj_inl_callee(x):
                return x + 1

            def mj_inl_caller(n):
                s = 0
                for i in range(n):
                    s += mj_inl_callee(i)
                return s

            assert mj_inl_caller(20) == 210
        """
        res = self._run_dump(
            script, extra_args=[],
            env_extra={"PYTHON_METHOD_DUMP": "inline",
                       "PYTHON_METHOD_FILTER": "mj_inl_caller"},
        )
        err = res.err.decode()
        self.assertIn("[method-jit:inline] mj_inl_caller ", err)
        self.assertIn("-> mj_inl_callee (", err)
        self.assertNotIn("  B0 [hot]", err)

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
            PYTHON_JIT="on", PYTHON_TRACE="off",
            PYTHON_METHOD_FILTER="m8_poly_probe", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit] m8_poly_probe ", err)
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

    def test_inline_pure_branching_and_nested(self):
        script = """
            class Vec:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z
                def check(self):
                    return None
                def dot(self, other):
                    other.check()
                    return self.x * other.x + self.y * other.y + self.z * other.z

            class NodeA:
                def __init__(self, flag1, flag2, flag3, d, v1, v2):
                    self.flag1 = flag1
                    self.flag2 = flag2
                    self.flag3 = flag3
                    self.d = d
                    self.v1 = v1
                    self.v2 = v2
                def is_busy(self):
                    return self.flag1 or (not self.flag2 and self.flag3)
                def pick(self):
                    if self.d == 1:
                        return self.v2
                    return self.v1

            class NodeB(NodeA):
                def __init__(self, flag1, flag2, flag3, d, v1, v2):
                    self.pad = 0
                    super().__init__(flag1, flag2, flag3, d, v1, v2)

            def m8_inline_driver(v1, v2, nodes):
                acc = 0.0
                for _ in range(5):
                    acc += v1.dot(v2)
                cnt = 0
                for n in nodes:
                    if n.is_busy():
                        cnt += n.pick()
                return acc, cnt

            v1 = Vec(1.5, 2.5, 3.5)
            v2 = Vec(2.0, 3.0, 4.0)
            nodes = [
                NodeA(True, True, False, 1, 10, 20),
                NodeB(False, False, True, 0, 30, 40),
                NodeA(False, True, True, 1, 50, 60),
                NodeB(False, False, False, 0, 70, 80),
            ]
            # Warm callees first so feedback is specialized before driver compiles
            for _ in range(300):
                a, c = m8_inline_driver(v1, v2, nodes)
                assert abs(a - 5.0 * (1.5 * 2.0 + 2.5 * 3.0 + 3.5 * 4.0)) < 1e-9
                assert c == 50

            # Guard-miss fallbacks: int dot product and extra attribute shape change
            vi = Vec(1, 2, 3)
            vj = Vec(4, 5, 6)
            a2, c2 = m8_inline_driver(vi, vj, nodes)
            assert a2 == 5 * 32 and c2 == 50

            n_mut = NodeA(True, False, False, 1, 1, 77)
            n_mut.extra = 999
            _, c3 = m8_inline_driver(v1, v2, [n_mut])
            assert c3 == 77
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=all", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off",
            PYTHON_METHOD_FILTER="m8_inline_driver", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit:inline] m8_inline_driver", err)
        self.assertIn("-> Vec.dot", err)
        self.assertIn("-> NodeA.is_busy", err)
        self.assertIn("-> NodeA.pick", err)

    def test_inline_attrwrite_commit_and_del_safety(self):
        out = run_m8("""
            import gc, weakref

            class State:
                def __init__(self, a, b, c):
                    self.a = a
                    self.b = b
                    self.c = c
                def reset_three(self):
                    self.a = False
                    self.b = False
                    self.c = True
                    return self
                def inc_and_get(self):
                    self.a += 1
                    return self.a

            class Pair:
                def __init__(self, left, right):
                    self.left = left
                    self.right = right
                def write_both(self, x, y):
                    self.left.a = x
                    self.right.a = y
                    return self.right.a

            def m8_attrwrite_driver(s, p):
                r1 = s.reset_three()
                r2 = p.write_both(10, 20)
                return r1, r2

            s = State(True, True, False)
            l = State(1, 2, 3)
            r = State(4, 5, 6)
            p = Pair(l, r)
            for _ in range(300):
                r1, r2 = m8_attrwrite_driver(s, p)
                assert r1 is s and s.a is False and s.b is False and s.c is True
                assert r2 == 20 and l.a == 10 and r.a == 20

            # Two-phase atomicity: if the 2nd write misses/raises, the 1st must
            # execute through the un-inlined fallback with exact Python order.
            class ReadOnly:
                @property
                def a(self):
                    return 0
            l.a = 111
            p_bad = Pair(l, ReadOnly())
            try:
                m8_attrwrite_driver(s, p_bad)
                assert False
            except AttributeError:
                pass
            assert l.a == 10

            # Adversarial __del__ on overwritten value before trailing read
            del_fired = []
            class Watcher:
                def __init__(self, target):
                    self.target = target
                def __del__(self):
                    del_fired.append(1)
                    self.target.a = 999

            def m8_trailing_driver(holder, val):
                return holder.swap_and_read(val)

            class Holder:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y
                def swap_and_read(self, val):
                    self.x = val
                    return self.y

            h = Holder(1, 2)
            for _ in range(300):
                assert m8_trailing_driver(h, 42) == 2

            # Now put a counted Watcher in h.x whose __del__ mutates h.y!
            class MutWatcher:
                def __init__(self, target):
                    self.target = target
                def __del__(self):
                    del_fired.append("mut")
                    self.target.y = 777
            h.x = MutWatcher(h)
            res = m8_trailing_driver(h, 123)
            assert res == 777, f"expected 777 from __del__ side effect, got {res}"
            assert "mut" in del_fired

            # Verify no refcount leak on overwritten heap objects
            class Token:
                pass
            tok = Token()
            wr = weakref.ref(tok)
            h.x = tok
            del tok
            assert m8_trailing_driver(h, 0) == 777
            gc.collect()
            assert wr() is None
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_traceback_func_version_and_recursion(self):
        script = """
            import sys, traceback

            def callee_div(a, b):
                return a / b

            def m8_tb_caller(a, b):
                return callee_div(a, b)

            for _ in range(300):
                assert m8_tb_caller(10.0, 2.0) == 5.0

            try:
                m8_tb_caller(1.0, 0.0)
                assert False
            except ZeroDivisionError as exc:
                frames = [(f.f_code.co_name, f.f_lineno)
                          for f, _ in traceback.walk_tb(exc.__traceback__)]
                print("TB:", frames[-2][0], frames[-1][0])

            # Monkey-patch callee.__code__ -> func_version guard must invalidate
            def v1(x):
                return x + 1
            def v2(x):
                return x + 100
            def m8_patch_caller(x):
                return v1(x)
            for _ in range(300):
                assert m8_patch_caller(5) == 6
            v1.__code__ = v2.__code__
            assert m8_patch_caller(5) == 105

            # Recursion limit with inlined leaf callee
            def leaf(x):
                return x + 1
            def rec(n):
                if n <= 0:
                    return leaf(0)
                return rec(n - 1) + leaf(n)
            for _ in range(300):
                assert rec(3) == 1 + 2 + 3 + 4
            old_limit = sys.getrecursionlimit()
            sys.setrecursionlimit(60)
            try:
                try:
                    rec(200)
                    assert False
                except RecursionError:
                    pass
            finally:
                sys.setrecursionlimit(old_limit)
            print("OK")
        """
        out_on = run_m8(script, jit="on")
        out_off = run_m8(script, jit="off")
        self.assertEqual(out_on, out_off)
        self.assertIn("TB: m8_tb_caller callee_div", out_on)

    def test_inline_monitoring_and_settrace(self):
        out = run_m8("""
            import sys

            def target_leaf(x):
                y = x + 1
                return y * 2

            def m8_mon_caller(x):
                return target_leaf(x)

            # Warm and compile caller with target_leaf inlined
            for _ in range(300):
                assert m8_mon_caller(10) == 22

            # 1. Local sys.monitoring event ONLY on target_leaf (caller unobserved!)
            seen = []
            tool_id = 4
            sys.monitoring.use_tool_id(tool_id, "m8_inline_test")
            try:
                def on_start(code, offset):
                    seen.append(code.co_name)
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.PY_START, on_start)
                sys.monitoring.set_local_events(
                    tool_id, target_leaf.__code__, sys.monitoring.events.PY_START)
                assert m8_mon_caller(5) == 12
                assert m8_mon_caller(6) == 14
                assert seen == ["target_leaf", "target_leaf"], f"seen={seen}"
            finally:
                sys.monitoring.set_local_events(tool_id, target_leaf.__code__, 0)
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.PY_START, None)
                sys.monitoring.free_tool_id(tool_id)

            # 2. sys.settrace must observe call & return inside target_leaf
            traced = []
            def tracer(frame, event, arg):
                if frame.f_code.co_name == "target_leaf":
                    traced.append((event, frame.f_code.co_name))
                return tracer
            sys.settrace(tracer)
            try:
                assert m8_mon_caller(7) == 16
            finally:
                sys.settrace(None)
            assert ("call", "target_leaf") in traced, f"traced={traced}"
            assert ("return", "target_leaf") in traced, f"traced={traced}"
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_bound_method_refcounts_and_aliasing(self):
        out = run_m8("""
            import gc, sys, weakref

            class Box:
                def __init__(self, val):
                    self.val = val
                def get(self, extra):
                    return self.val

            def m8_bound_alias(b, payload):
                m = b.get
                # Temporary bound method + dst aliasing + borrowed return
                m = m(payload)
                return m

            class Obj:
                pass

            o = Obj()
            b = Box(o)
            p = Obj()
            for _ in range(300):
                assert m8_bound_alias(b, p) is o

            rc_o_before = sys.getrefcount(o)
            rc_p_before = sys.getrefcount(p)
            rc_b_before = sys.getrefcount(b)
            for _ in range(500):
                res = m8_bound_alias(b, p)
                assert res is o
            del res
            assert sys.getrefcount(o) == rc_o_before
            assert sys.getrefcount(p) == rc_p_before
            assert sys.getrefcount(b) == rc_b_before

            # Temporary Box + Obj must be freed cleanly (no leaked refs)
            o2 = Obj()
            wr = weakref.ref(o2)
            b2 = Box(o2)
            assert m8_bound_alias(b2, Obj()) is o2
            del b2, o2
            gc.collect()
            assert wr() is None
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_inline_push_head_init_image_and_retire_fixed(self):
        out = run_m8("""
            import gc, weakref

            # nconst = 5 (<= 6), nlocals = 6 (<= 8): hits inline InitImage,
            # inline frame.PushHead, and inline own.RetireFixed.
            def m8_medium_callee(a, b, c):
                x = a + 100
                y = b + 200
                z = c + 300
                if x < 0:
                    raise ValueError("neg")
                return x + y + z + 400 + 500

            def m8_medium_caller(n):
                total = 0
                for i in range(n):
                    total += m8_medium_callee(i, i + 1, i + 2)
                return total

            for _ in range(50):
                assert m8_medium_caller(20) == sum(3 * i + 1503 for i in range(20))

            # Verify exception unwind and object cleanup in nlocals <= 8, nconst > 0
            class Sentinel:
                pass
            def m8_obj_frame(a, b, c, d):
                s1 = (a, "c1")
                s2 = (b, "c2")
                s3 = (c, "c3")
                s4 = (d, "c4")
                if a is None:
                    raise RuntimeError("boom")
                return s1[1] + s2[1] + s3[1] + s4[1]

            s = Sentinel()
            wr = weakref.ref(s)
            for _ in range(300):
                assert m8_obj_frame(s, s, s, s) == "c1c2c3c4"
            try:
                m8_obj_frame(None, s, s, s)
                assert False
            except RuntimeError:
                pass
            del s
            gc.collect()
            assert wr() is None
            print("OK")
        """, jit="on")
        self.assertEqual(out, "OK")

    def test_ebb_merged_word_diversion_and_gate(self):
        # Regression test: a specializable word merged into a straight-line EBB
        # whose head word has needs_gate == 0 must inherit the EBB head's body
        # gate so specialization rewrites inside the loop divert cleanly instead
        # of executing stale specialized feedback.
        out = run_m8("""
            import _testinternalcapi as t
            t.set_jit_warmup(4)

            class A:
                def __init__(self, x):
                    self.x = x

            class B:
                def __init__(self, x):
                    self.pad = 0
                    self.x = x

            class C:
                def __init__(self, x):
                    self.p1 = 0
                    self.p2 = 0
                    self.x = x

            def ebb_loop(objs, trigger):
                s = 0
                i = 0
                n = len(objs)
                while i < n:
                    # Non-specializable local move / constant ops before
                    # specializable GetAttr and Add inside the same merged EBB.
                    cur = objs[i]
                    step = 1
                    val = cur.x
                    if trigger is not None and i == 5:
                        # Re-enter ebb_loop recursively with a different shape so
                        # cur.x specializes/rewrites while the outer loop frame is
                        # live in the compiled unit!
                        s += ebb_loop(trigger, None)
                    s += val
                    i += step
                return s

            # Compile with monomorphic A (GetAttr.Shape)
            as_list = [A(i) for i in range(20)]
            bs_list = [B(i * 10) for i in range(40)]
            cs_list = [C(i * 100) for i in range(40)]
            for _ in range(10):
                assert ebb_loop(as_list, None) == sum(range(20))

            # Trigger re-specialization inside recursive call while outer frame
            # continues in the same unit across EBB boundary.
            expected = sum(range(20)) + sum(i * 10 for i in range(40))
            assert ebb_loop(as_list, bs_list) == expected
            expected2 = sum(i * 10 for i in range(40)) + sum(i * 100 for i in range(40))
            assert ebb_loop(bs_list, cs_list) == expected2
            # Mix all three shapes in one pass
            mixed = [A(1), B(2), C(3)] * 10
            assert ebb_loop(mixed, None) == 60
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_code_budget_recovers_after_reclaim(self):
        # Verify jit_code_budget tracks live compiled bytes and lowers warmup
        # back to base once dead units are reclaimed.  Keep the budget well
        # above the driver <module> unit (~16 KB) so reclaiming the generated
        # f{i} units deterministically drops live bytes back under budget
        # regardless of per-compiler code-size differences.
        res = script_helper.assert_python_ok(
            "-S", "-c", textwrap.dedent("""
                import _testinternalcapi as t
                body = "\\n".join(f"        s += j + {k}" for k in range(12))
                t.set_jit_warmup(2)
                w_start = t.jit_stats()["warmup"]
                nss = []
                for i in range(40):
                    ns = {}
                    exec(f"def f{i}(n):\\n    s = {i}\\n    for j in range(n):\\n{body}\\n    return s\\n", ns)
                    fn = ns[f"f{i}"]
                    for _ in range(10):
                        fn(5)
                    nss.append(ns)
                    if t.jit_stats()["warmup"] >= 5000:
                        break
                w_over = t.jit_stats()["warmup"]
                for d in nss:
                    d.clear()
                del nss, fn, ns, d
                t.trace_reclaim()
                w_after = t.jit_stats()["warmup"]
                print(w_start, w_over, w_after)
            """),
            PYTHON_JIT="on", PYTHON_TRACE="off",
            PYTHON_JIT_WARMUP="10000", PYTHON_JIT_WARMUP_OVER="5000",
            PYTHON_JIT_CODE_BUDGET="65536", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "2 5000 2")

    def test_interpreter_rejoin_after_unlowered_words(self):
        # After an unlowered word (e.g. Build.List with >16 items or
        # Binary.Generic) runs in the interpreter, execution rejoins the
        # compiled method-JIT unit at the next compiled word without bouncing
        # on adjacent unlowered words.
        out = run_m8("""
            import sys, _testinternalcapi as t

            def after_unlowered(a, b, c):
                # 18-element list exceeds the inline span cap (16) -> unlowered.
                big1 = [a, b, c, a, b, c, a, b, c, a, b, c, a, b, c, a, b, c]
                # Adjacent unlowered 18-element list -> must not ping-pong.
                big2 = [c, b, a, c, b, a, c, b, a, c, b, a, c, b, a, c, b, a]
                active = sys._jit.is_active()
                return len(big1) + len(big2), active

            # Compile with jit=always
            assert after_unlowered(1, 2, 3) == (36, True)
            u = t.jit_unit(after_unlowered.__code__)
            assert u is not None and u["published"]
            gap_lists = [w for w, (arm, how) in u["plans"].items()
                         if arm == "Build.List" and how == "gap"]
            assert len(gap_lists) == 2, u["plans"]

            s0 = t.jit_stats()["exits"]
            for _ in range(50):
                n, active = after_unlowered(1, 2, 3)
                assert n == 36 and active is True
            s1 = t.jit_stats()["exits"]
            rejoins = s1["rejoin"] - s0["rejoin"]
            interps = s1["interpret"] - s0["interpret"]
            # Two adjacent unlowered Build.List words cause 2 exits and 1 rejoin
            # after the second word (no bounce between the first and second).
            assert rejoins >= 50, (rejoins, interps)
            assert interps <= 110, (rejoins, interps)
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_lowered_trap_ops_and_refcounts(self):
        # Verify Build.Tuple/List/Set/Map, Function.Make, BuildSlice.Generic,
        # BuildText.Join, CellStore.Set, CellDelete.Unbind, GetAttr.Generic,
        # GetItem.Generic, CallEx.*, and Awaitable.Await compile natively and
        # preserve exceptions, custom dunders, and refcount/GC balance.
        out = run_m8("""
            import asyncio, gc, sys, weakref, _testinternalcapi as t

            destroyed = 0
            class Tracked:
                def __init__(self, v):
                    self.v = v
                def __hash__(self):
                    return hash(self.v)
                def __eq__(self, other):
                    return isinstance(other, Tracked) and self.v == other.v
                def __del__(self):
                    global destroyed
                    destroyed += 1

            class CustomAttrItem:
                def __getattr__(self, name):
                    if name == "dyn":
                        return 42
                    raise AttributeError(name)
                def __getitem__(self, key):
                    if key == "bad":
                        raise KeyError(key)
                    return key * 10

            def exercise_containers_and_cells(a, b, fn, args, kw):
                # Empty and small containers, plus local aliasing
                e_l = []
                e_d = {}
                lst = [a, b]
                lst = [lst, a]
                tup = (a, b)
                tup = (tup, b)
                st = {a, b}
                mp = {a: b, b: a}
                sl = slice(a, b, 1)
                txt = f"{a}-{b}"
                cell_val = a
                def make_inner(d=b):
                    return cell_val + d
                cell_val = b
                got = make_inner()
                del cell_val
                called = fn(*args, **kw)
                return (e_l, e_d, lst, tup, st, mp, sl, txt, got, called)

            def exercise_generic_attr_item(obj, k):
                return obj.dyn + obj[k]

            async def inner_coro(x):
                return x + 1

            async def exercise_await(x):
                return await inner_coro(x)

            def target_py(*args, **kw):
                return sum(args) + kw.get("k", 0)

            # Check GetAttr.Generic and GetItem.Generic compile on first call
            # (before specialization) and stay compiled across custom dunders.
            assert exercise_generic_attr_item(CustomAttrItem(), 3) == 72
            u_ai = t.jit_unit(exercise_generic_attr_item.__code__)
            assert u_ai is not None and u_ai["published"]
            ai_compiled = {arm for arm, how in u_ai["plans"].values() if how == "compiled"}
            assert "GetAttr.Generic" in ai_compiled, u_ai["plans"]
            assert "GetItem.Generic" in ai_compiled, u_ai["plans"]

            # Exercise multiple distinct receiver types on GetAttr/GetItem
            other_types = [
                type(f"Dyn{i}", (CustomAttrItem,), {}) for i in range(6)
            ]
            for _ in range(5):
                res = exercise_containers_and_cells(1, 2, target_py, (3, 4), {"k": 5})
                assert res[0] == [] and res[1] == {}
                assert res[2] == [[1, 2], 1]
                assert res[3] == ((1, 2), 2)
                assert res[4] == {1, 2}
                assert res[5] == {1: 2, 2: 1}
                assert res[6] == slice(1, 2, 1)
                assert res[7] == "1-2"
                assert res[8] == 4
                assert res[9] == 12
                # Exercise CallEx.NonPy path with a C builtin
                res2 = exercise_containers_and_cells(1, 2, max, (3, 9), {})
                assert res2[9] == 9
                for cls in other_types:
                    assert exercise_generic_attr_item(cls(), 3) == 72
                assert asyncio.run(exercise_await(41)) == 42

            # Verify target ops compiled (no gaps)
            u = t.jit_unit(exercise_containers_and_cells.__code__)
            assert u is not None and u["published"]
            compiled_arms = {arm for arm, how in u["plans"].values() if how == "compiled"}
            for expected in ("Build.Tuple", "Build.List", "Build.Set", "Build.Map",
                             "Function.Make", "BuildText.Join",
                             "CellStore.Set", "CellDelete.Unbind"):
                assert expected in compiled_arms, (expected, u["plans"])
            assert any(arm.startswith("CallEx.") for arm in compiled_arms), u["plans"]

            u_aw = t.jit_unit(exercise_await.__code__)
            assert u_aw is not None and u_aw["published"]
            aw_compiled = {arm for arm, how in u_aw["plans"].values() if how == "compiled"}
            assert "Awaitable.Await" in aw_compiled, u_aw["plans"]

            # Exception & refcount balance on Build.Map/Set, GetAttr/GetItem, CallEx
            refs = []
            def fail_paths(mode):
                t1 = Tracked(1)
                t2 = Tracked(2)
                refs.append(weakref.ref(t1))
                refs.append(weakref.ref(t2))
                if mode == "map":
                    return {[1]: t1, t2: 2}
                if mode == "set":
                    return {t1, [2], t2}
                if mode == "attr":
                    return CustomAttrItem().missing
                if mode == "item":
                    return CustomAttrItem()["bad"]
                if mode == "callex":
                    return target_py(*123)
                if mode == "cell":
                    x = t1
                    def f(): return x
                    del x
                    return f()

            for mode, exc in (("map", TypeError), ("set", TypeError),
                              ("attr", AttributeError), ("item", KeyError),
                              ("callex", TypeError), ("cell", NameError)):
                for _ in range(3):
                    try:
                        fail_paths(mode)
                        assert False, mode
                    except exc:
                        pass

            gc.collect()
            alive = sum(1 for r in refs if r() is not None)
            assert alive == 0, f"leaked {alive} objects"
            assert destroyed == len(refs), (destroyed, len(refs))
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_rejoin_respects_monitoring_and_settrace(self):
        # Enabling sys.monitoring or sys.settrace must retire the unit and
        # observe every line after an unlowered op (never rejoining into JIT).
        out = run_m8("""
            import sys, _testinternalcapi as t

            def work(a):
                big = [a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a]
                active_after = sys._jit.is_active()
                x = len(big) + 1
                y = x * 2
                return y, active_after

            for _ in range(5):
                assert work(1) == (38, True)
            assert t.jit_unit(work.__code__) is not None

            seen_lines = []
            def tracer(frame, event, arg):
                if frame.f_code is work.__code__ and event == "line":
                    seen_lines.append(frame.f_lineno)
                return tracer

            sys.settrace(tracer)
            try:
                val, active = work(2)
                assert val == 38 and active is False
            finally:
                sys.settrace(None)
            assert len(seen_lines) >= 5, seen_lines

            tool_id = sys.monitoring.DEBUGGER_ID
            mon_lines = []
            sys.monitoring.use_tool_id(tool_id, "test_rejoin")
            try:
                sys.monitoring.register_callback(
                    tool_id, sys.monitoring.events.LINE,
                    lambda code, line: mon_lines.append(line)
                )
                sys.monitoring.set_local_events(
                    tool_id, work.__code__, sys.monitoring.events.LINE
                )
                val, active = work(3)
                assert val == 38 and active is False
            finally:
                sys.monitoring.set_local_events(tool_id, work.__code__, 0)
                sys.monitoring.free_tool_id(tool_id)
            assert len(mon_lines) >= 5, mon_lines
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitCodeSizeAndLowerings(unittest.TestCase):

    def test_code_size_multi_close_and_drain(self):
        # A function with many close/drain sites should stay compact thanks to
        # per-unit shared drain/dealloc trampolines and cold-exit deduplication.
        script = """
            import gc, weakref, _testinternalcapi as t

            class Node:
                def __init__(self, v):
                    self.v = v

            def many_closes(items, d, cold_flag=False):
                out = []
                for x in items:
                    a = Node(x)
                    b = Node(x + 1)
                    c = Node(x + 2)
                    d["a"] = a
                    d["b"] = b
                    d["c"] = c
                    d["a"] = b
                    d["b"] = c
                    d["c"] = a
                    out.append(a.v + b.v + c.v)
                    a = None
                    b = None
                    c = None
                if cold_flag:
                    # Untouched cold generic path during warmup.
                    return d.get("missing", len(out)) + sum(out)
                return out

            d = {}
            for _ in range(1200):
                res = many_closes((1, 2, 3), d)
                assert res == [6, 9, 12]
            d.clear()
            gc.collect()

            u = t.jit_unit(many_closes.__code__)
            assert u is not None and u["published"]
            assert many_closes((2, 3), d, cold_flag=True) == 23
            d.clear()
            refs = [weakref.ref(Node(i)) for i in range(4)]
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """
        env = {
            "PYTHON_JIT": "on",
            "PYTHON_TRACE": "off",
            "PYTHON_METHOD_DUMP": "summary",
            "PYTHON_METHOD_FILTER": "many_closes",
            "__isolated": False,
        }
        res = script_helper.assert_python_ok("-c", textwrap.dedent(script), **env)
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertIn("[method-jit] many_closes ", err)
        # Parse hot= and cold= bytes from the last summary line and verify
        # shared trampolines keep total unit size well below pre-diet bloat.
        line = [l for l in err.splitlines() if "[method-jit] many_closes " in l][-1]
        parts = dict(tok.split("=", 1) for tok in line.split() if "=" in tok)
        hot = int(parts["hot"].rstrip("B"))
        cold = int(parts["cold"].rstrip("B"))
        import platform
        is_a64 = platform.machine().lower() in ("aarch64", "arm64")
        # P2A's unified cold observer fence adds +72B cold (0B hot) in assert
        # builds; keep tight caps to catch regressions in shared trampolines.
        cold_limit = 10500 if is_a64 else 8500
        total_limit = 21000 if is_a64 else 17200
        self.assertLess(cold, cold_limit, f"unexpected cold bloat: {line}")
        self.assertLess(hot + cold, total_limit, f"unexpected code bloat: {line}")

    def test_finalizer_unwind_and_exception_in_drain_and_dealloc(self):
        # Verify stack alignment, DWARF CFI / frame-pointer unwind, traceback,
        # faulthandler, and unraisable exception handling inside __del__ called
        # via both tramp_drain_preserve (CASES drain) and cold own.Close.
        out = run_m8("""
            import faulthandler, gc, sys, tempfile, traceback, _testinternalcapi as t

            events = []
            unraisables = []
            orig_hook = sys.unraisablehook

            def capture_unraisable(args):
                unraisables.append((type(args.exc_value).__name__, str(args.exc_value)))

            sys.unraisablehook = capture_unraisable

            class FinalizerProbe:
                def __init__(self, tag, raise_err=False):
                    self.tag = tag
                    self.raise_err = raise_err

                def __del__(self):
                    tb = "".join(traceback.format_stack())
                    assert "trigger_drain_and_close" in tb, tb
                    with tempfile.TemporaryFile("w+") as tf:
                        faulthandler.dump_traceback(file=tf, all_threads=False)
                        tf.seek(0)
                        fh = tf.read()
                    assert "trigger_drain_and_close" in fh, fh
                    for name in ("manual_frame_pointer_unwind", "gnu_backtrace_unwind"):
                        fn = getattr(t, name, None)
                        if fn is None:
                            continue
                        try:
                            stack = fn()
                        except RuntimeError:
                            continue
                        labels = t.classify_stack_addresses(stack)
                        assert labels.count("python") >= 2, (name, labels)
                    events.append(self.tag)
                    if self.raise_err:
                        raise RuntimeError(f"boom-{self.tag}")

            def trigger_drain_and_close(d, tag, raise_err):
                # Path 1: dict.pop drops ref inside C call -> triggers drain
                # while preserving return value across tramp_drain_preserve.
                d["k"] = FinalizerProbe(f"drain-{tag}", raise_err=raise_err)
                d["k"] = 123
                keep = d["k"]
                # Path 2: local reassignment drops last ref via cold own.Close.
                local_obj = FinalizerProbe(f"close-{tag}", raise_err=raise_err)
                local_obj = 456
                return keep + local_obj

            try:
                d = {}
                for i in range(6):
                    assert trigger_drain_and_close(d, i, raise_err=(i % 2 == 1)) == 579
                gc.collect()
            finally:
                sys.unraisablehook = orig_hook

            u = t.jit_unit(trigger_drain_and_close.__code__)
            assert u is not None and u["published"]
            assert len(events) == 12, events
            assert events[0] == "drain-0" and events[1] == "close-0", events
            assert len(unraisables) == 6, unraisables
            assert ("RuntimeError", "boom-drain-1") in unraisables, unraisables
            assert ("RuntimeError", "boom-close-1") in unraisables, unraisables
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_global_read_refcount_mutation_and_delete(self):
        # Exercise GlobalRead.Module_T with inline ints, inline floats,
        # immortal singletons, mortal heap objects, mutation, and deletion.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            G_INT = 42
            G_FLOAT = 3.5
            G_NONE = None
            G_OBJ = Box(10)

            def read_globals():
                a = G_INT
                b = G_FLOAT
                c = G_NONE
                d = G_OBJ
                return (a, b, c, d.v if isinstance(d, Box) else d)

            assert read_globals() == (42, 3.5, None, 10)
            assert read_globals() == (42, 3.5, None, 10)
            for _ in range(10):
                assert read_globals() == (42, 3.5, None, 10)

            u = t.jit_unit(read_globals.__code__)
            assert u is not None and u["published"]

            # Mutating an unrelated module global must not invalidate baked globals.
            before_misses = t.jit_stats()["exits"]["miss"]
            for idx in range(5):
                UNRELATED = idx
                assert read_globals() == (42, 3.5, None, 10)
            assert t.jit_stats()["exits"]["miss"] == before_misses

            # Mutate mortal heap object global and verify previous one is freed.
            old_ref = weakref.ref(G_OBJ)
            G_OBJ = Box(99)
            assert read_globals() == (42, 3.5, None, 99)
            gc.collect()
            assert old_ref() is None

            # Mutate global across representations (heap -> inline int -> float).
            G_OBJ = 7
            assert read_globals() == (42, 3.5, None, 7)
            G_INT = 100
            G_FLOAT = -2.25
            assert read_globals() == (100, -2.25, None, 7)

            # Delete global -> must raise NameError cleanly.
            del G_OBJ
            try:
                read_globals()
                assert False, "expected NameError"
            except NameError:
                pass

            G_OBJ = Box(5)
            assert read_globals() == (100, -2.25, None, 5)
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_baserow_style_init_const_fold_and_slots(self):
        # Exercise BaseRow.__init__ pattern: Call.Tuple1, AttrWrite.Slot,
        # GlobalRead.Builtin_T, BranchTruth, and Const.Pool (immortal & mortal).
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Payload:
                def __init__(self, x):
                    self.x = x

            class BaseRowLike:
                __slots__ = ("_parent", "_data", "_key_style", "_extra")

                def __init__(self, parent, processors, key_to_index, data):
                    self._parent = parent
                    self._key_style = key_to_index
                    if processors is not None:
                        self._data = tuple(
                            proc(val) if proc is not None else val
                            for proc, val in zip(processors, data)
                        )
                    else:
                        self._data = tuple(data)
                    self._extra = ("const_tag", 123456789012345678901234567890)

            refs = []
            for i in range(20):
                p = Payload(i)
                refs.append(weakref.ref(p))
                row = BaseRowLike("parent", None, {"a": 0}, [p, i + 1])
                assert row._parent == "parent"
                assert row._data == (p, i + 1)
                assert row._extra[0] == "const_tag"
                assert row._extra[1] == 123456789012345678901234567890
                row2 = BaseRowLike("parent", [lambda x: x * 2, None], None, [i, 9])
                assert row2._data == (i * 2, 9)
                del row, row2, p

            u = t.jit_unit(BaseRowLike.__init__.__code__)
            assert u is not None and u["published"]
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="always", trace="off")
        self.assertEqual(out, "OK")

    def test_getattr_poly_instance_inlined(self):
        # Verify GetAttr.PolyInstance is inlined into the EBB without calling
        # fb.PolyInstance or allocating a stack AttrRecipe slot, and handles
        # multi-class + multi-shape hits, detached dicts, missing attrs, and
        # refcounts cleanly.
        script = """
            import gc, weakref, _testinternalcapi as t

            class Val:
                def __init__(self, n):
                    self.n = n

            class A:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.a1 = 1

            class B:
                def __init__(self, x, extra=False):
                    self.pad = 0
                    self.x = x
                    if extra:
                        self.b1 = 2

            class C:
                def __init__(self, x):
                    self.p1 = 1
                    self.p2 = 2
                    self.x = x

            class Fallback:
                @property
                def x(self):
                    return 999

            def read_x(o):
                return o.x

            # Warm A across two distinct shapes at the same slot offset first so
            # the site records an Instance row, then mix in B (different offset)
            # so _PyAttr_PolyInstanceReady selects GetAttr.PolyInstance.
            t.set_jit_warmup(128)
            a1, a2 = A(1, False), A(2, True)
            b1, b2 = B(3, False), B(4, True)
            c1 = C(5)
            for _ in range(40):
                assert read_x(a1) == 1
                assert read_x(a2) == 2
            for _ in range(40):
                assert read_x(b1) == 3
                assert read_x(b2) == 4
            for _ in range(140):
                for o in (a1, a2, b1, b2, c1):
                    assert read_x(o) is o.x

            u = t.jit_unit(read_x.__code__)
            assert u is not None and u["published"]
            poly_arms = [
                (arm, how) for arm, how in u["plans"].values()
                if arm.startswith("GetAttr.PolyInstance")
            ]
            assert poly_arms and all(how == "compiled" for _, how in poly_arms), u["plans"]

            # Exercise live multi-class + multi-shape reads with mortal values.
            refs = []
            for i in range(10):
                v1, v2, v3 = Val(i), Val(i + 10), Val(i + 20)
                refs.extend([weakref.ref(v1), weakref.ref(v2), weakref.ref(v3)])
                o1, o2, o3 = A(v1, i % 2 == 0), B(v2, i % 2 == 1), C(v3)
                assert read_x(o1).n == i
                assert read_x(o2).n == i + 10
                assert read_x(o3).n == i + 20
                del o1, o2, o3, v1, v2, v3

            # Detached __dict__ miss fallback + uncached property type fallback.
            d_obj = A(77, False)
            _ = d_obj.__dict__
            d_obj.__dict__["x"] = 88
            assert read_x(d_obj) == 88
            assert read_x(Fallback()) == 999

            # Deleted attribute -> AttributeError.
            del_obj = A(1, False)
            del del_obj.x
            try:
                read_x(del_obj)
                assert False, "expected AttributeError"
            except AttributeError:
                pass

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", script,
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        # Extract read_x IR section and verify fb.PolyInstance is inlined.
        idx = dump.rfind("[method-jit] read_x")
        self.assertGreaterEqual(idx, 0, dump)
        next_idx = dump.find("[method-jit]", idx + 1)
        section = dump[idx:next_idx] if next_idx > 0 else dump[idx:]
        self.assertNotIn("fb.PolyInstance", section)
        self.assertNotIn("trace.Slot", section)

    def test_inline_callee_poly_instance(self):
        # Verify the method-JIT inliner handles fb.PolyInstance inside a small
        # callee symmetrically with fb.PolyShape and fb.PolyMethod.
        script = """
            import _testinternalcapi as t

            class A:
                def __init__(self, x, extra=False):
                    self.x = x
                    if extra:
                        self.a1 = 1

            class B:
                def __init__(self, x, extra=False):
                    self.pad = 0
                    self.x = x
                    if extra:
                        self.b1 = 2

            class Fallback:
                @property
                def x(self):
                    return 777

            def leaf_read_x(o):
                return o.x

            def caller_read_x(objs):
                total = 0
                for o in objs:
                    total += leaf_read_x(o)
                return total

            t.set_jit_warmup(128)
            a1, a2 = A(1, False), A(2, True)
            b1, b2 = B(3, False), B(4, True)
            for _ in range(40):
                assert leaf_read_x(a1) == 1
                assert leaf_read_x(a2) == 2
            for _ in range(40):
                assert leaf_read_x(b1) == 3
                assert leaf_read_x(b2) == 4
            for _ in range(140):
                for o in (a1, a2, b1, b2):
                    assert leaf_read_x(o) is o.x

            u = t.jit_unit(leaf_read_x.__code__)
            assert u is not None and u["published"]
            assert any(
                arm.startswith("GetAttr.PolyInstance")
                for arm, _ in u["plans"].values()
            ), u["plans"]

            for _ in range(60):
                assert caller_read_x((a1, a2, b1, b2)) == 10

            # Multi-class + multi-shape hits through inlined callee
            assert caller_read_x((a1, a2, b1, b2)) == 10
            # Detached __dict__ and uncached type fallbacks
            d_obj = A(50, False)
            _ = d_obj.__dict__
            d_obj.__dict__["x"] = 60
            assert caller_read_x((d_obj, Fallback())) == 60 + 777
            # Deleted attribute raises AttributeError
            del_obj = A(1, False)
            del del_obj.x
            try:
                caller_read_x((del_obj,))
                assert False, "expected AttributeError"
            except AttributeError:
                pass
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", script,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            PYTHON_METHOD_FILTER="caller_read_x", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        self.assertIn("[method-jit:inline] caller_read_x", res.err.decode())

    def test_binary_and_add_generic_and_miss_copy(self):
        # Verify Binary.Generic and Add.Generic lower directly in Method JIT
        # (including int51/float polymorphic fast paths, C-slot fallback,
        # exceptions, refcounts) and that Binary.PyMethod gets a miss_copy so
        # polymorphic misses do not trap to _PyEval_JitMiss forever.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            class CustomA:
                def __init__(self, v):
                    self.v = v
                def __mul__(self, other):
                    return Box(self.v * other)

            class CustomB:
                def __init__(self, v):
                    self.v = v
                def __mul__(self, other):
                    return Box(self.v * other + 1)

            t.set_jit_warmup(128)
            def poly_ops(a, b):
                r1 = a + b
                r2 = a - b
                r3 = a * b
                return (r1, r2, r3)

            def poly_more(a, b):
                return (a // b, a % b, a << b, a >> b, a & b, a | b, a ^ b, a / b)

            # Drive poly_ops to Binary.Generic / Add.Generic during interpreter
            # warmup before JIT compilation triggers.
            for _ in range(100):
                assert poly_ops(3, 4) == (7, -1, 12)
                assert poly_ops(1.5, 2.0) == (3.5, -0.5, 3.0)
                assert poly_ops(True, False) == (1, 1, 0)
                assert poly_ops(2, 1.5) == (3.5, 0.5, 3.0)

            u = t.jit_unit(poly_ops.__code__)
            assert u is not None and u["published"]
            arms = {arm: how for arm, how in u["plans"].values()}
            assert arms.get("Binary.Generic") == "compiled", u["plans"]
            assert arms.get("Add.Generic") == "compiled", u["plans"]

            # Exercise bitwise, shift, floordiv, mod, truediv, overflow, and errors.
            for _ in range(180):
                assert poly_more(17, 3) == (5, 2, 136, 2, 1, 19, 18, 17 / 3)
            # Int51 overflow and ZeroDivisionError / TypeError paths.
            big = (1 << 52)
            assert poly_ops(big, big) == (big + big, 0, big * big)
            try:
                poly_more(5, 0)
                assert False, "expected ZeroDivisionError"
            except ZeroDivisionError:
                pass
            try:
                poly_ops("abc", 1)
                assert False, "expected TypeError"
            except TypeError:
                pass

            # Binary.PyMethod miss_copy recovery: specialize on CustomA, then
            # pass CustomB repeatedly and verify miss exits stay bounded (~0-2).
            t.set_jit_warmup(32)
            def mul_one(x, k):
                return x * k

            a = CustomA(10)
            b = CustomB(10)
            for _ in range(100):
                assert mul_one(a, 3).v == 30
            u1 = t.jit_unit(mul_one.__code__)
            assert u1 is not None
            # Trigger miss on CustomB so the site gets a miss_copy on recompile.
            refs = []
            for _ in range(40):
                r = mul_one(b, 3)
                assert r.v == 31
                refs.append(weakref.ref(r))
                del r
            # Steady state on CustomB must not keep trapping to _PyEval_JitMiss.
            s0 = t.jit_stats()
            for _ in range(300):
                r = mul_one(b, 4)
                assert r.v == 41
                del r
            s1 = t.jit_stats()
            misses = s1["exits"]["miss"] - s0["exits"]["miss"]
            assert misses <= 2, f"Binary.PyMethod miss loop not recovered: {misses}"

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_unpack_generic_lowered(self):
        # Verify Unpack.Generic lowers directly in Method JIT for tuples,
        # lists, generators, custom iterables, aliasing (a, b = a), empty
        # unpack, ValueError/TypeError, and refcounts.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class Item:
                def __init__(self, v):
                    self.v = v

            class CustomIter:
                def __init__(self, xs):
                    self.xs = xs
                def __iter__(self):
                    for x in self.xs:
                        yield x

            t.set_jit_warmup(128)
            def unpack2(src):
                a, b = src
                return a, b

            def unpack_alias(a):
                a, b = a
                return a, b

            def unpack0(src):
                () = src
                return 1

            # Alternate iterables during interpreter warmup so unpack2 settles
            # on Unpack.Generic before JIT compilation triggers.
            for _ in range(100):
                assert unpack2((1, 2)) == (1, 2)
                assert unpack2([3, 4]) == (3, 4)
                assert unpack2(i for i in (5, 6)) == (5, 6)
                assert unpack2(CustomIter([7, 8])) == (7, 8)
                assert unpack_alias((9, 10)) == (9, 10)
                assert unpack_alias([11, 12]) == (11, 12)
                assert unpack0(()) == 1
                assert unpack0(x for x in ()) == 1

            u = t.jit_unit(unpack2.__code__)
            assert u is not None and u["published"]
            unpack_arms = [
                (arm, how) for arm, how in u["plans"].values()
                if arm == "Unpack.Generic"
            ]
            assert unpack_arms and all(how == "compiled" for _, how in unpack_arms), u["plans"]

            # Steady-state calls on all iterable kinds should not rejoin.
            s0 = t.jit_stats()
            for _ in range(50):
                assert unpack2((1, 2)) == (1, 2)
                assert unpack2([3, 4]) == (3, 4)
                assert unpack2(i for i in (5, 6)) == (5, 6)
                assert unpack2(CustomIter([7, 8])) == (7, 8)
            s1 = t.jit_stats()
            assert s1["exits"]["rejoin"] - s0["exits"]["rejoin"] == 0, s1["exits"]

            # Wrong length -> ValueError; non-iterable -> TypeError.
            for bad in ((1,), (1, 2, 3), [1], [1, 2, 3], (i for i in range(1)), (i for i in range(3))):
                try:
                    unpack2(bad)
                    assert False, f"expected ValueError for {bad!r}"
                except ValueError:
                    pass
            try:
                unpack2(42)
                assert False, "expected TypeError"
            except TypeError:
                pass
            try:
                unpack0(x for x in (1,))
                assert False, "expected ValueError"
            except ValueError:
                pass

            # Refcounts across tuple, list, and generator unpacks.
            refs = []
            for i in range(15):
                x, y = Item(i), Item(i + 1)
                refs.extend([weakref.ref(x), weakref.ref(y)])
                a, b = unpack2((x, y))
                assert a.v == i and b.v == i + 1
                c, d = unpack2([x, y])
                assert c.v == i and d.v == i + 1
                e, f = unpack2(CustomIter([x, y]))
                assert e.v == i and f.v == i + 1
                del a, b, c, d, e, f, x, y

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_getattr_pointer_slot_lowered(self):
        # Verify GetAttr.PointerSlot (e.g. obj.__class__) is compiled in Method
        # JIT with zero rejoins on steady-state hits and proper miss fallback.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as t

            class K1:
                pass

            class K2:
                pass

            def get_cls(o):
                return o.__class__

            t.set_jit_warmup(32)
            k1 = K1()
            for _ in range(80):
                assert get_cls(k1) is K1

            u = t.jit_unit(get_cls.__code__)
            assert u is not None and u["published"]
            ps_arms = [
                (arm, how) for arm, how in u["plans"].values()
                if arm == "GetAttr.PointerSlot"
            ]
            assert ps_arms and all(how == "compiled" for _, how in ps_arms), u["plans"]

            s0 = t.jit_stats()
            for _ in range(200):
                assert get_cls(k1) is K1
            s1 = t.jit_stats()
            assert s1["exits"]["rejoin"] - s0["exits"]["rejoin"] == 0

            # Miss fallback on another type and inline int.
            assert get_cls(K2()) is K2
            assert get_cls(42) is int

            # Refcount check with temporary receiver.
            refs = []
            for _ in range(10):
                obj = K1()
                refs.append(weakref.ref(obj))
                assert get_cls(obj) is K1
                del obj
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_hot_cold_split_and_data_separation(self):
        out = run_m8("""
            import _testinternalcapi as t

            def work(n, scale=1.5):
                total = 0.0
                for i in range(n):
                    if i == -1:
                        raise ValueError("cold")
                    total += i * scale
                return total

            for _ in range(1200):
                work(5)

            info = t.jit_memory_info()
            res_lo = info["reservation"]
            res_hi = res_lo + info["reservation_size"]
            page_size = info["page_size"]

            u = t.jit_unit(work.__code__)
            assert u is not None
            assert u["hot_bytes"] > 0 and u["cold_bytes"] > 0
            assert len(u["ranges"]) == 2
            (hot_addr, hot_sz), (cold_addr, cold_sz) = u["ranges"]
            assert hot_sz == u["hot_bytes"]
            assert cold_sz == u["cold_bytes"]
            assert res_lo <= hot_addr and hot_addr + hot_sz <= res_hi
            assert res_lo <= cold_addr and cold_addr + cold_sz <= res_hi
            # Hot and cold code must live on disjoint 4 KiB pages.
            hot_pages = set(range(hot_addr // page_size,
                                  (hot_addr + hot_sz - 1) // page_size + 1))
            cold_pages = set(range(cold_addr // page_size,
                                   (cold_addr + cold_sz - 1) // page_size + 1))
            assert hot_pages.isdisjoint(cold_pages)
            # unit->entries[] and .eh_frame must live outside the RX reservation.
            assert not (res_lo <= u["entries_addr"] < res_hi)
            assert not (res_lo <= u["eh_frame_addr"] < res_hi)
            assert info["hot_pages_in_use"] > 0
            assert info["cold_pages_in_use"] > 0
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_side_effects_and_lazy_materialize(self):
        out = run_m8("""
            import gc, traceback, weakref

            class Box:
                def __init__(self, v):
                    self.v = v

            def record_and_div(log, box, k, denom):
                log.append(k)
                box.v = k
                if isinstance(k, int) and len(log) > 0:
                    return (box.v, 100 // denom)
                return (box.v, 0)

            def record_with_try(log, d, key):
                log.append(key)
                try:
                    return d[key]
                except KeyError:
                    return -1

            def caller_div(log, box, k, denom):
                return record_and_div(log, box, k, denom)

            def caller_try(log, d, key):
                return record_with_try(log, d, key)

            log = []
            box = Box(0)
            d = {"a": 10}
            for i in range(40):
                assert caller_div(log, box, i, 2) == (i, 50)
                assert caller_try(log, d, "a") == 10
            assert len(log) == 80

            # Post-side-effect guard miss (str k instead of int): must NOT
            # duplicate side effect and must compute exact result.
            before = len(log)
            assert caller_div(log, box, "miss", 2) == ("miss", 0)
            assert len(log) == before + 1
            assert box.v == "miss"

            # Post-side-effect exception: traceback MUST contain both caller_div
            # and record_and_div frames, and side effects must happen exactly once.
            before = len(log)
            try:
                caller_div(log, box, 77, 0)
                assert False, "expected ZeroDivisionError"
            except ZeroDivisionError:
                tb = traceback.format_exc()
                assert "caller_div" in tb and "record_and_div" in tb, tb
            assert len(log) == before + 1
            assert box.v == 77

            # Post-side-effect exception caught by callee's own exception table.
            before = len(log)
            assert caller_try(log, d, "missing") == -1
            assert len(log) == before + 1

            # Refcount / GC balance with heap objects passed through Mode 1.
            refs = []
            for i in range(20):
                tmp = Box(i)
                refs.append(weakref.ref(tmp))
                res = caller_div([], tmp, i, 5)
                assert res == (i, 20)
                del tmp
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off", extra_args=["-X", "method_dump=inline"])
        self.assertEqual(out, "OK")

    def test_inline_init_defaults_and_poly_exact(self):
        out = run_m8("""
            import gc, traceback, weakref

            class Node:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y
                    if y < 0:
                        raise ValueError("neg")

            class BadInit:
                def __init__(self, x):
                    self.x = x
                    if x < 0:
                        return 123

            def make_node(x, y):
                return Node(x, y)

            def make_bad(x):
                return BadInit(x)

            def with_defaults(a, b=10, c=20):
                return (a, b, c)

            def call_defaults(x):
                return with_defaults(x)

            def make_adder(k):
                def f(x, step=k):
                    return x + step
                return f

            def call_closure(fn, x):
                return fn(x)

            class A:
                def calc(self, x):
                    return x + 1

            class B:
                def calc(self, x):
                    return x * 2

            class C:
                def calc(self, x):
                    return x - 5

            def run_poly(obj, x):
                return obj.calc(x)

            # Warm up Call.Init, defaults, and bimorphic Call.PolyExact
            a, b, c = A(), B(), C()
            f1, f2 = make_adder(5), make_adder(100)
            refs = []
            for i in range(40):
                n = make_node(i, i + 1)
                refs.append(weakref.ref(n))
                assert n.x == i and n.y == i + 1
                del n
                bi = make_bad(i)
                assert bi.x == i
                assert call_defaults(i) == (i, 10, 20)
                assert call_closure(f1, i) == i + 5
                assert run_poly(a if (i % 2 == 0) else b, i) == (i + 1 if i % 2 == 0 else i * 2)

            # Call.Init exception mid-body: exact traceback with both frames
            try:
                make_node(1, -1)
                assert False
            except ValueError:
                tb = traceback.format_exc()
                assert "make_node" in tb and "__init__" in tb, tb

            # Call.Init returning non-None -> TypeError
            try:
                make_bad(-1)
                assert False
            except TypeError as exc:
                assert "__init__()" in str(exc), str(exc)

            # Mutating __defaults__ must be observed immediately
            with_defaults.__defaults__ = (100, 200)
            assert call_defaults(3) == (3, 100, 200)
            with_defaults.__defaults__ = (1, 2, 3)
            assert call_defaults(3) == (3, 2, 3)

            # Second closure with different __defaults__ tuple
            assert call_closure(f2, 7) == 107

            # Polymorphic fallback on 3rd type C
            assert run_poly(c, 12) == 7
            assert run_poly(a, 12) == 13
            assert run_poly(b, 12) == 24

            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_native_generator_lowering(self):
        # Verify native Method-JIT lowering for ForIter.Gen, Send.Gen,
        # Yield.Ordinary, YieldFrom.Delegated, Return.GeneratorEmpty, and
        # Return.Generator: exact yield/send/throw/close/StopIteration,
        # finalizers on return, tracing, and GC/refcount balance.
        out = run_m8("""
            import gc
            import sys
            import weakref
            import _testinternalcapi as capi

            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def producer(n):
                t = Tracked(n)
                total = 0
                for i in range(n):
                    got = yield i + 10
                    if got is not None:
                        total += got
                return total + t.tag

            def delegator(n):
                res = yield from producer(n)
                return res * 2

            def consume_for(n):
                s = 0
                for x in producer(n):
                    s += x
                return s

            def consume_deleg(n):
                g = delegator(n)
                out = []
                val = None
                while True:
                    try:
                        out.append(g.send(val))
                        val = out[-1]
                    except StopIteration as exc:
                        return out, exc.value

            capi.set_jit_warmup(32)
            for _ in range(80):
                assert consume_for(4) == 46
                out, ret = consume_deleg(3)
                assert out == [10, 11, 12]
                assert ret == (10 + 11 + 12 + 3) * 2

            # Verify all hot generator ops compiled natively (not gap).
            u_prod = capi.jit_unit(producer.__code__)
            u_deleg = capi.jit_unit(delegator.__code__)
            u_cons = capi.jit_unit(consume_for.__code__)
            assert u_prod and u_deleg and u_cons
            prod_plans = dict(u_prod["plans"].values())
            deleg_plans = dict(u_deleg["plans"].values())
            cons_plans = dict(u_cons["plans"].values())
            assert prod_plans.get("Yield.Ordinary") == "compiled", prod_plans
            assert (prod_plans.get("Return.GeneratorEmpty") == "compiled" or
                    prod_plans.get("Return.Generator") == "compiled"), prod_plans
            assert deleg_plans.get("Send.Gen") == "compiled", deleg_plans
            assert deleg_plans.get("YieldFrom.Delegated") == "compiled", deleg_plans
            assert cons_plans.get("ForIter.Gen") == "compiled", cons_plans

            # Non-None send to just-started generator -> TypeError
            g0 = producer(2)
            try:
                g0.send(1)
                assert False
            except TypeError:
                pass

            # throw() caught and uncaught through compiled delegator
            def catching_gen():
                try:
                    yield 1
                    yield 2
                except ValueError as e:
                    yield f"caught:{e}"
                return "ok"

            def deleg_catch():
                return (yield from catching_gen())

            for _ in range(40):
                gc_inst = deleg_catch()
                assert next(gc_inst) == 1
                assert gc_inst.throw(ValueError("boom")) == "caught:boom"
                try:
                    next(gc_inst)
                    assert False
                except StopIteration as exc:
                    assert exc.value == "ok"

            # close() runs finally block
            closed_log = []
            def with_finally():
                try:
                    yield 1
                    yield 2
                finally:
                    closed_log.append("closed")

            for _ in range(40):
                gf = with_finally()
                assert next(gf) == 1
                gf.close()
            assert len(closed_log) == 40

            # sys.settrace observes compiled generator lines/returns
            events = []
            def tracer(frame, event, arg):
                if frame.f_code.co_name == "producer":
                    events.append(event)
                return tracer
            sys.settrace(tracer)
            try:
                assert consume_for(2) == 21
            finally:
                sys.settrace(None)
            assert "call" in events and "return" in events, events

            # Finalizers ran when generator frames cleared and no leaks
            refs = []
            for _ in range(20):
                g = producer(2)
                refs.append(weakref.ref(g))
                assert list(g) == [10, 11]
                del g
            gc.collect()
            assert all(r() is None for r in refs)
            assert len(finalized) >= 20
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_retire_fixed_may_write(self):
        # Verify inline RetireFixed handles >8 locals and >8 constants via
        # forward may-be-written pruning, skips provably-NULL locals on early
        # returns, still closes all written/unpacked/exception locals, and
        # falls back to RetireFrame when f_locals injects into a cold frame.
        script = """
            import gc
            import sys
            import weakref
            import _testinternalcapi as capi

            finalized = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def inject_local():
                f = sys._getframe(1)
                f.f_locals["v15"] = Tracked("injected")

            def big_frame(a, b, mode):
                # 20+ locals and >12 distinct constants
                if mode == 0:
                    x0 = Tracked("m0")
                    return (a, b, "c0", "c1", x0.tag)
                if mode == 1:
                    u1, u2, u3 = Tracked("u1"), Tracked("u2"), Tracked("u3")
                    return (u1.tag, u2.tag, u3.tag, "c2", "c3")
                if mode == 2:
                    inject_local()
                    return ("c4", "c5", "c6")
                if mode == 3:
                    try:
                        raise ValueError("boom")
                    except ValueError:
                        v16 = Tracked("exc")
                        return (v16.tag, "c7", "c8")
                v0 = Tracked("v0"); v1 = Tracked("v1"); v2 = Tracked("v2")
                v3 = Tracked("v3"); v4 = Tracked("v4"); v5 = Tracked("v5")
                v6 = Tracked("v6"); v7 = Tracked("v7"); v8 = Tracked("v8")
                v9 = Tracked("v9"); v10 = Tracked("v10"); v11 = Tracked("v11")
                v12 = Tracked("v12"); v13 = Tracked("v13"); v14 = Tracked("v14")
                v15 = Tracked("v15"); v17 = Tracked("v17"); v18 = Tracked("v18")
                return (
                    v0.tag, v1.tag, v2.tag, v3.tag, v4.tag, v5.tag,
                    v6.tag, v7.tag, v8.tag, v9.tag, v10.tag, v11.tag,
                    v12.tag, v13.tag, v14.tag, v15.tag, v17.tag, v18.tag,
                    "c9", "c10", "c11", "c12", "c13", "c14",
                )

            capi.set_jit_warmup(32)
            for _ in range(60):
                assert big_frame(1, 2, 0) == (1, 2, "c0", "c1", "m0")
                assert big_frame(1, 2, 1) == ("u1", "u2", "u3", "c2", "c3")
                assert big_frame(1, 2, 3) == ("exc", "c7", "c8")
                res4 = big_frame(1, 2, 4)
                assert res4[0] == "v0" and res4[-1] == "c14"

            finalized.clear()
            assert big_frame(1, 2, 2) == ("c4", "c5", "c6")
            gc.collect()
            assert "injected" in finalized, finalized

            finalized.clear()
            assert big_frame(Tracked("argA"), Tracked("argB"), 0)[4] == "m0"
            gc.collect()
            assert sorted(finalized) == ["argA", "argB", "m0"], finalized

            finalized.clear()
            assert big_frame(1, 2, 1)[:3] == ("u1", "u2", "u3")
            gc.collect()
            assert sorted(finalized) == ["u1", "u2", "u3"], finalized

            finalized.clear()
            assert big_frame(1, 2, 3)[0] == "exc"
            gc.collect()
            assert finalized == ["exc"], finalized

            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        idx = dump.rfind("[method-jit] big_frame")
        self.assertGreaterEqual(idx, 0, dump)
        next_idx = dump.find("[method-jit]", idx + 1)
        section = dump[idx:next_idx] if next_idx > 0 else dump[idx:]
        # Hot early returns inlined own.RetireFixed (only cold fallback calls it,
        # while the hot entry block closes only the <=4 live locals, not all 23).
        self.assertIn("Thread.datastack_top", section)

    def test_inline_kwargs_and_kwonly_defaults(self):
        # Verify CallKw.Plan and Call.PyGeneral with keyword args, positional
        # defaults, keyword-only defaults, __kwdefaults__ mutation/deletion
        # fallback, and exact refcount balance.
        script = """
            import gc
            import weakref
            import _testinternalcapi as capi

            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            def kw_target(a, b=10, *, scale=2, bias=1):
                return (a + b) * scale + bias

            def kw_tracked(a, *, wrap=None):
                return (a, wrap)

            def caller_kw(x, y):
                r1 = kw_target(x, scale=3)
                r2 = kw_target(a=x, b=y)
                r3 = kw_target(x)
                return r1 + r2 + r3

            def caller_tracked(x):
                return kw_tracked(x, wrap=Tracked("kw"))

            capi.set_jit_warmup(32)
            for _ in range(80):
                assert caller_kw(4, 5) == ((4 + 10) * 3 + 1) + ((4 + 5) * 2 + 1) + ((4 + 10) * 2 + 1)
                t = caller_tracked(7)
                assert t[0] == 7 and t[1].tag == "kw"
                del t

            # Verify live mutation of __kwdefaults__ is observed immediately.
            kw_target.__kwdefaults__["scale"] = 5
            assert caller_kw(4, 5) == ((4 + 10) * 3 + 1) + ((4 + 5) * 5 + 1) + ((4 + 10) * 5 + 1)

            # Verify adding a key (changing dict keys version) still works.
            kw_target.__kwdefaults__["extra"] = 99
            assert caller_kw(4, 5) == ((4 + 10) * 3 + 1) + ((4 + 5) * 5 + 1) + ((4 + 10) * 5 + 1)

            # Verify deleting a required kwonly default falls back and raises TypeError.
            del kw_target.__kwdefaults__["scale"]
            try:
                caller_kw(4, 5)
                assert False, "expected TypeError"
            except TypeError:
                pass

            # Restore and verify refcounts on mortal arguments.
            kw_target.__kwdefaults__["scale"] = 2
            destroyed.clear()
            refs = []
            for i in range(10):
                arg = Tracked(f"arg-{i}")
                refs.append(weakref.ref(arg))
                res = caller_tracked(arg)
                assert res[0] is arg and res[1].tag == "kw"
                del res, arg
            gc.collect()
            assert all(r() is None for r in refs)
            assert len(destroyed) == 20, destroyed
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] caller_kw", dump)
        self.assertIn("-> kw_target", dump)

    def test_inline_closure_freevars_and_cellvars(self):
        # Verify callees reading outer closure freevars (co_nfreevars > 0) and
        # callees creating local cells (co_ncellvars > 0) inline cleanly, see
        # outer cell mutations, materialize unbound-cell NameError, and keep
        # exact refcounts.
        script = """
            import gc
            import weakref
            import _testinternalcapi as capi

            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            def make_env(init_val):
                factor = init_val
                offset = 3

                def read_closure(x):
                    return x * factor + offset

                def set_factor(v):
                    nonlocal factor
                    factor = v

                def del_factor():
                    nonlocal factor
                    del factor

                return read_closure, set_factor, del_factor

            read_closure, set_factor, del_factor = make_env(4)

            def make_local_cell(x):
                captured = x
                def inner():
                    return captured
                return inner()

            def caller(x):
                return read_closure(x) + make_local_cell(x)

            capi.set_jit_warmup(32)
            for _ in range(80):
                assert caller(5) == (5 * 4 + 3) + 5

            # Outer cell mutation must be observed by the inlined closure.
            set_factor(10)
            assert caller(5) == (5 * 10 + 3) + 5

            # Unbound outer cell must materialize and raise NameError.
            del_factor()
            try:
                caller(5)
                assert False, "expected NameError"
            except NameError as exc:
                tb = exc.__traceback__
                names = []
                while tb is not None:
                    names.append(tb.tb_frame.f_code.co_name)
                    tb = tb.tb_next
                assert "caller" in names and "read_closure" in names, names

            # Refcount balance for mortal objects stored in cells.
            def make_obj_reader():
                held = None
                def set_held(v):
                    nonlocal held
                    held = v
                def get_held():
                    return held
                return get_held, set_held

            get_held, set_held = make_obj_reader()

            def read_obj_caller():
                return get_held()

            for _ in range(80):
                set_held(Tracked("w"))
                got = read_obj_caller()
                assert got.tag == "w"
                del got
            set_held(None)
            gc.collect()
            destroyed.clear()
            refs = []
            for i in range(5):
                obj = Tracked(f"cell-{i}")
                refs.append(weakref.ref(obj))
                set_held(obj)
                del obj
                got = read_obj_caller()
                assert got.tag == f"cell-{i}"
                del got
                set_held(None)
            gc.collect()
            assert all(r() is None for r in refs)
            assert len(destroyed) == 5, destroyed
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] caller", dump)
        self.assertIn("read_closure", dump)
        self.assertIn("get_held", dump)

    def test_inline_monomorphic_generic_and_bound_general(self):
        # Verify monomorphic Call.Generic and Call.BoundGeneral sites inline
        # Python targets and fall back cleanly when a different Python callable
        # or C builtin is passed at runtime.
        script = """
            import _testinternalcapi as capi

            def add_one(x):
                return x + 1

            def add_two(x):
                return x + 2

            class Box:
                def __init__(self, base):
                    self.base = base
                def add(self, x):
                    return self.base + x

            def apply_fn(fn, x):
                return fn(x)

            def apply_bound(meth, x):
                return meth(x)

            capi.set_jit_warmup(32)
            b = Box(10)
            bm = b.add
            for _ in range(80):
                assert apply_fn(add_one, 41) == 42
                assert apply_bound(bm, 5) == 15

            # Guard-miss fallbacks: another Python function, another bound method,
            # and a C builtin callable.
            assert apply_fn(add_two, 41) == 43
            assert apply_fn(abs, -9) == 9
            b2 = Box(100)
            assert apply_bound(b2.add, 5) == 105
            assert apply_bound(add_two, 5) == 7
            assert apply_bound(abs, -7) == 7
            print("OK")
        """
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] apply_fn", dump)
        self.assertIn("-> add_one", dump)
        self.assertIn("[method-jit:inline] apply_bound", dump)
        self.assertIn("-> Box.add", dump)

    def test_inline_depth2_mode1_traceback_and_refcounts(self):
        # Verify depth-2 Mode-1 nested inlining (caller -> middle -> inner)
        # preserves side-effect order, refcounts, guard-miss bailout, and full
        # 3-frame exception tracebacks (caller -> middle -> inner) matching
        # PYTHON_JIT=off.
        script = """
            import gc
            import weakref
            import _testinternalcapi as capi

            destroyed = []

            class Tracked:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    destroyed.append(self.tag)

            class Box:
                def __init__(self):
                    self.acc = 0

            def inner(box, x, mode, tok):
                box.acc += 10
                tmp = [tok, x]
                if mode == 1:
                    return 1 // 0
                if mode == 2:
                    return box.missing_attr
                return x + len(tmp)

            def middle(box, x, mode, tok_mid, tok_in):
                box.acc += 1
                pair = (tok_mid, x)
                res = inner(box, x + 1, mode, tok_in)
                return res + len(pair)

            def caller(box, x, mode, tok_mid, tok_in):
                return middle(box, x, mode, tok_mid, tok_in)

            capi.set_jit_warmup(32)
            box = Box()
            for _ in range(80):
                assert caller(box, 5, 0, "a", "b") == 10
            assert box.acc == 80 * 11, box.acc

            # Exact refcount balance on normal depth-2 Mode-1 return.
            gc.collect()
            destroyed.clear()
            box.acc = 0
            assert caller(box, 10, 0, Tracked("mid"), Tracked("in")) == 15
            assert box.acc == 11
            gc.collect()
            assert sorted(destroyed) == ["in", "mid"], destroyed

            # Exception inside depth-2 Mode-1 inner must materialize BOTH middle
            # and inner frames with exact function names and line numbers.
            tb_records = []
            for mode, exc_type in ((1, ZeroDivisionError), (2, AttributeError)):
                destroyed.clear()
                box.acc = 0
                try:
                    caller(box, 5, mode, Tracked("mid"), Tracked("in"))
                    assert False, f"expected {exc_type}"
                except exc_type as exc:
                    tb = exc.__traceback__
                    frames = []
                    while tb is not None:
                        frames.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
                        tb = tb.tb_next
                    names = [n for n, _ in frames]
                    assert names[-3:] == ["caller", "middle", "inner"], frames
                    tb_records.append(frames[-3:])
                    assert box.acc == 11, box.acc
                gc.collect()
                assert sorted(destroyed) == ["in", "mid"], destroyed

            # Guard-miss bailout inside inner (non-int x triggers binary miss).
            class Weird:
                def __add__(self, other):
                    return Weird() if other == 1 else 999
            box.acc = 0
            destroyed.clear()
            assert caller(box, Weird(), 0, Tracked("mid"), Tracked("in")) == 1001
            assert box.acc == 11
            gc.collect()
            assert sorted(destroyed) == ["in", "mid"], destroyed
            print(repr(tb_records))
        """
        res_off = script_helper.assert_python_ok(
            "-c", textwrap.dedent(script),
            PYTHON_JIT="off", PYTHON_TRACE="off", __isolated=False,
        )
        res = script_helper.assert_python_ok(
            "-X", "method_dump=inline", "-c", textwrap.dedent(script),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), res_off.out.decode().strip())
        dump = res.err.decode()
        self.assertIn("[method-jit:inline] caller", dump)
        self.assertIn("-> middle", dump)
        self.assertIn("depth=2", dump)

    def test_inline_callee_for_loop_does_not_abort_caller(self):
        # Regression test: small callees whose specialized ForIter.Range or
        # ForIter.Tuple template has a non-trivial two-hot-arm internal branch
        # must be rejected (or marked mat_only) by the inliner planner rather
        # than failing mid-expansion and aborting compilation of the caller.
        out = run_m8("""
            import _testinternalcapi as capi

            class Nest:
                def __init__(self):
                    self.d = {}
                def get_or_create_tuple(self, key, *, flag=True):
                    cont = self.d
                    for k in key:
                        if k not in cont:
                            cont[k] = {}
                        cont = cont[k]
                    return cont
                def sum_range(self, n):
                    total = 0
                    for i in range(n):
                        total += i
                    return total
                def early_or_loop(self, key):
                    if not key:
                        return self.d
                    cont = self.d
                    for k in key:
                        cont = cont.setdefault(k, {})
                    return cont

            def caller_tuple(nest, key):
                return nest.get_or_create_tuple(key, flag=False)

            def caller_range(nest, n):
                return nest.sum_range(n) + 1

            def caller_early(nest, key):
                return nest.early_or_loop(key)

            # Populate runtime specialization feedback (ForIter.Tuple / ForIter.Range)
            # before compiling callers.
            nest = Nest()
            for _ in range(100):
                assert caller_tuple(nest, ("a", "b")) is nest.d["a"]["b"]
                assert caller_range(nest, 5) == 11
                assert caller_early(nest, ()) is nest.d
                assert caller_early(nest, ("c",)) is nest.d["c"]

            for fn in (caller_tuple, caller_range, caller_early):
                assert capi.jit_compile(fn.__code__), f"failed to compile {fn.__name__}"
                assert capi.jit_unit(fn.__code__) is not None

            # Verify execution after compilation produces identical results.
            assert caller_tuple(nest, ("x", "y")) is nest.d["x"]["y"]
            assert caller_range(nest, 6) == 16
            assert caller_early(nest, ()) is nest.d
            assert caller_early(nest, ("z",)) is nest.d["z"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dom_tree_facts_and_global_mutation_safety(self):
        # Exercises cross-block dominator guard elimination, branch folding,
        # uncounted RC elision, and strict entry safety under runtime type
        # switches, global mutations, and __del__ f_locals disturbance.
        out = run_m8("""
            import _testinternalcapi as capi
            import sys

            G_VAL = 10

            class Box:
                def __init__(self, x):
                    self.x = x

            def dom_loop(box, n, flag):
                s = 0
                i = 0
                while i < n:
                    if i & 1:
                        s += box.x + G_VAL
                    else:
                        if flag:
                            s += i + G_VAL
                        else:
                            s += G_VAL
                    i += 1
                return s

            def dom_globals_split(flag):
                a = G_VAL
                if flag:
                    b = G_VAL + 1
                else:
                    b = G_VAL + 2
                return a + b + G_VAL

            box = Box(3)
            for _ in range(100):
                assert dom_loop(box, 10, True) == 100 + 15 + 20
                assert dom_loop(box, 10, False) == 100 + 15
                assert dom_globals_split(True) == 31
                assert dom_globals_split(False) == 32

            assert capi.jit_compile(dom_loop.__code__)
            assert capi.jit_compile(dom_globals_split.__code__)

            assert dom_loop(box, 10, True) == 135
            assert dom_loop(box, 10, False) == 115
            assert dom_globals_split(True) == 31
            assert dom_globals_split(False) == 32

            # Mutate global after compilation: watched-dict guard must catch it.
            G_VAL = 100
            assert dom_loop(box, 4, True) == (0 + 100) + (3 + 100) + (2 + 100) + (3 + 100)
            assert dom_globals_split(True) == 301
            assert dom_globals_split(False) == 302
            G_VAL = 10

            # Type switch on loop counter / limit (float & bigint overflow).
            assert dom_loop(box, 4.5, True) == (0 + 10) + (3 + 10) + (2 + 10) + (3 + 10) + (4 + 10)
            big_box = Box(1 << 80)
            assert dom_loop(big_box, 3, True) == 10 + ((1 << 80) + 10) + 12

            # __del__ mutating caller's f_locals must not be broken by cached facts.
            class Saboteur:
                def __del__(self):
                    f = sys._getframe(1)
                    f.f_locals["x"] = "hijacked"

            def test_del_locals(trigger):
                x = 7
                if x < 10:
                    tmp = Saboteur() if trigger else 1
                    tmp = None
                    return x + 1 if isinstance(x, int) else x
                return x

            for _ in range(100):
                assert test_del_locals(False) == 8
            assert capi.jit_compile(test_del_locals.__code__)
            assert test_del_locals(False) == 8
            assert test_del_locals(True) == "hijacked"
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dom_virtual_temps_and_dead_local_move_rc(self):
        # Exercises Stage 2 multi-block dominator virtual temps (including
        # baked-global fallback merges + guard fixups) and dead-local moves
        # with refcount-tracked objects, exceptions, and f_locals inspection.
        out = run_m8("""
            import _testinternalcapi as capi
            import gc
            import sys
            import weakref

            G_ADD = 10

            class Tracked:
                def __init__(self, v):
                    self.v = v

            def region_temp_fn(box, n, flag):
                s = 0
                i = 0
                while i < n:
                    if i & 1:
                        s += box.v + G_ADD
                    else:
                        s += i + G_ADD
                    i += 1
                return s

            def dead_local_move_fn(a, b, trigger_err):
                x = Tracked(a)
                y = x
                x = Tracked(b)
                if trigger_err:
                    return 1 // 0
                return y.v + x.v

            def dead_local_tb_fn(a):
                x = Tracked(a)
                y = x
                # Exception must still see live local x in traceback f_locals
                z = 1 // 0
                return y.v + z

            box = Tracked(3)
            for _ in range(100):
                assert region_temp_fn(box, 10, True) == 135
                assert dead_local_move_fn(4, 5, False) == 9

            assert capi.jit_compile(region_temp_fn.__code__)
            assert capi.jit_compile(dead_local_move_fn.__code__)
            assert capi.jit_compile(dead_local_tb_fn.__code__)

            assert region_temp_fn(box, 10, True) == 135

            # Force cold global fallback inside multi-block region (B5 -> B24 -> B23)
            # AND type-guard exit with fixup materialization!
            G_ADD = 20
            assert region_temp_fn(box, 4, True) == (0 + 20) + (3 + 20) + (2 + 20) + (3 + 20)
            G_ADD = 10
            big_box = Tracked(1 << 80)
            assert region_temp_fn(big_box, 3, True) == 10 + ((1 << 80) + 10) + 12

            # Verify zero refcount leaks via weakref finalization on dead_local_move_fn.
            refs = []
            def make_and_run():
                o1 = Tracked(11)
                o2 = Tracked(22)
                refs.append(weakref.ref(o1))
                refs.append(weakref.ref(o2))
                return dead_local_move_fn(o1.v, o2.v, False)
            assert make_and_run() == 33
            gc.collect()
            assert all(r() is None for r in refs), refs

            # Traceback inspection must still see x bound in f_locals.
            try:
                dead_local_tb_fn(42)
                assert False
            except ZeroDivisionError as exc:
                tb = exc.__traceback__.tb_next
                assert tb.tb_frame.f_locals["x"].v == 42
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_mutable_loop_local_3reg_pinning_and_phi_carry(self):
        # Exercises 3-register callee-saved pinning (R15/R14/RBX) on mutable
        # loop locals with write-through sync, reload after clobbering calls &
        # __del__ f_locals disturbance, and multi-pred tpl_slot phi-carry.
        out = run_m8("""
            import _testinternalcapi as capi
            import sys

            class Node:
                def __init__(self, val, nxt=None):
                    self.val = val
                    self.nxt = nxt

            def walk_and_accum(head, limit, scale):
                cur = head
                total = 0
                count = 0
                while cur is not None and count < limit:
                    v = cur.val
                    if count & 1:
                        total += v * scale
                    else:
                        total += v + count
                    cur = cur.nxt
                    count += 1
                return total, count

            def make_chain(n):
                head = None
                for i in range(n, 0, -1):
                    head = Node(i, head)
                return head

            chain = make_chain(20)
            expected_10 = walk_and_accum(chain, 10, 3)
            expected_25 = walk_and_accum(chain, 25, 2)
            for _ in range(100):
                assert walk_and_accum(chain, 10, 3) == expected_10
                assert walk_and_accum(chain, 25, 2) == expected_25

            assert capi.jit_compile(walk_and_accum.__code__)
            assert walk_and_accum(chain, 10, 3) == expected_10
            assert walk_and_accum(chain, 25, 2) == expected_25
            assert walk_and_accum(None, 10, 3) == (0, 0)

            # Trigger guard miss (float scale) mid-loop to verify write-through
            # memory invariant matches pinned registers at every exit.
            assert walk_and_accum(chain, 6, 1.5) == (
                (1 + 0) + (2 * 1.5) + (3 + 2) + (4 * 1.5) + (5 + 4) + (6 * 1.5), 6
            )

            # Verify mutable pinned local reloads cleanly if __del__ mutates f_locals.
            class Mutator:
                def __del__(self):
                    sys._getframe(1).f_locals["acc"] = 1000

            def pin_with_del(n, trig):
                acc = 0
                i = 0
                while i < n:
                    acc += i
                    if trig and i == 2:
                        m = Mutator()
                        m = None
                    i += 1
                return acc

            for _ in range(100):
                assert pin_with_del(6, False) == 15
            assert capi.jit_compile(pin_with_del.__code__)
            assert pin_with_del(6, False) == 15
            assert pin_with_del(6, True) == 1000 + 3 + 4 + 5
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dict_probe0_inlined(self):
        # Verify GetItem.Dict and Contains.Dict / TestBranch.Dict inline Probe-0
        # fast paths handle hits, empty dicts, dummy slots, collisions, large
        # tables (dk_log2_size >= 8), split tables, general tables, subclasses,
        # unhashable keys, and refcounts identically to the interpreter.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            class SubDict(dict):
                def __missing__(self, k):
                    return ("missing", k)

            class Obj:
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            def lookup_const(d):
                v = d["alpha"]
                has_a = "alpha" in d
                has_z = "zebra" in d
                flag = 1 if "alpha" in d else 0
                flag2 = 1 if "zebra" in d else 0
                return (v, has_a, has_z, flag, flag2)

            def lookup_dyn(d, k):
                has_k = k in d
                hit = 1 if k in d else 0
                val = d[k] if has_k else None
                return (has_k, hit, val)

            small = {"alpha": Box(1), "beta": Box(2), "gamma": Box(3)}
            capi.set_jit_warmup(16)
            for _ in range(40):
                r = lookup_const(small)
                assert r[0].v == 1 and r[1:] == (True, False, 1, 0)
                r2 = lookup_dyn(small, "beta")
                assert r2[0] is True and r2[1] == 1 and r2[2].v == 2
                assert lookup_dyn(small, "missing") == (False, 0, None)

            assert capi.jit_unit(lookup_const.__code__) is not None
            assert capi.jit_unit(lookup_dyn.__code__) is not None

            # Empty dict (Py_EMPTY_KEYS: dk_log2_size == 0, dk_log2_index_bytes == 3)
            empty = {}
            assert lookup_dyn(empty, "alpha") == (False, 0, None)
            try:
                lookup_const(empty)
                assert False, "expected KeyError"
            except KeyError:
                pass

            # Deleted key (DKIX_DUMMY)
            d_del = {"alpha": 10, "beta": 20, "gamma": 30}
            del d_del["beta"]
            assert lookup_dyn(d_del, "beta") == (False, 0, None)
            assert lookup_dyn(d_del, "alpha") == (True, 1, 10)

            # Large dict (dk_log2_size >= 8 -> 2-byte indices)
            big = {f"k{i}": i for i in range(300)}
            big["alpha"] = 999
            assert lookup_const(big) == (999, True, False, 1, 0)
            assert lookup_dyn(big, "k250") == (True, 1, 250)
            assert lookup_dyn(big, "nope") == (False, 0, None)

            # Split-table dict (instance __dict__ with ma_values != NULL)
            o = Obj(11, 22)
            assert lookup_dyn(o.__dict__, "a") == (True, 1, 11)
            assert lookup_dyn(o.__dict__, "c") == (False, 0, None)

            # General dict (mixed int + str keys -> dk_kind == DICT_KEYS_GENERAL)
            gen = {1: "one", "alpha": 42}
            assert lookup_const(gen) == (42, True, False, 1, 0)
            assert lookup_dyn(gen, 1) == (True, 1, "one")
            assert lookup_dyn(gen, "alpha") == (True, 1, 42)
            assert lookup_dyn(gen, 2) == (False, 0, None)

            # Non-interned equal string (key pointer != me_key -> fallback)
            dyn_key = "".join(["al", "pha"])
            assert dyn_key is not "alpha" or True
            assert lookup_dyn(small, dyn_key)[2].v == 1

            # Dict subclass with __missing__
            sd = SubDict(beta=7)
            assert lookup_const(sd) == (("missing", "alpha"), False, False, 0, 0)

            # Unhashable key -> TypeError
            try:
                lookup_dyn(small, [])
                assert False, "expected TypeError"
            except TypeError:
                pass

            # Exact refcount balance
            b = Box(77)
            ref = weakref.ref(b)
            tmp = {"alpha": b}
            del b
            v = lookup_dyn(tmp, "alpha")[2]
            assert v.v == 77
            del v, tmp
            gc.collect()
            assert ref() is None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_list_append_inlined(self):
        # Verify Call.BoundMethod2 (list.append) and AddElement.Append (list
        # comprehensions) inline fast paths handle in-capacity stores, growth
        # fallback, self-append, list.sort() mutation check, subclasses, non-list
        # receivers, and exact refcount balance.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            class SubList(list):
                pass

            class FakeList:
                def __init__(self):
                    self.items = []
                def append(self, x):
                    self.items.append(("fake", x))
                    return "ok"

            def append_many(lst, n):
                for i in range(n):
                    lst.append(i)
                    lst.append(Box(i))
                return lst

            def append_one(lst, val):
                return lst.append(val)

            def comp_build(n):
                return [Box(i) for i in range(n)]

            capi.set_jit_warmup(16)
            for _ in range(40):
                out = append_many([], 12)
                assert len(out) == 24 and out[0] == 0 and out[1].v == 0
                l1 = []
                assert append_one(l1, 7) is None and l1 == [7]
                cb = comp_build(10)
                assert len(cb) == 10 and cb[9].v == 9

            for fn in (append_many, append_one, comp_build):
                assert capi.jit_unit(fn.__code__) is not None

            # Self-append cycle + refcount cleanup
            cyc = [1]
            assert append_one(cyc, cyc) is None
            assert cyc[1] is cyc
            cyc.clear()

            # Subclass & non-list receiver fallback
            sl = SubList()
            assert append_one(sl, 99) is None and sl == [99]
            fl = FakeList()
            assert append_one(fl, 5) == "ok" and fl.items == [("fake", 5)]

            # Mutation during list.sort() (allocated == -1) must raise ValueError
            bad = [3, 1, 2]
            try:
                bad.sort(key=lambda x: (append_one(bad, x), x))
                assert False, "expected ValueError"
            except ValueError:
                pass

            # Exact refcount balance on both append_one and comp_build
            refs = []
            dst = []
            for i in range(25):
                b = Box(i)
                refs.append(weakref.ref(b))
                append_one(dst, b)
            del b
            dst.clear()
            comp = comp_build(20)
            refs.extend(weakref.ref(x) for x in comp)
            comp.clear()
            gc.collect()
            assert all(r() is None for r in refs)
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_str_equal_and_getitem_inlined(self):
        # Verify inline short ASCII EqualStrings (Compare.Str + TestBranch.Str)
        # and inline 1-char ASCII GetItem.Str (GetItem.Ascii + UnicodeAsciiChar)
        # across 1-char, empty, constant, dynamic, hashed/unhashed, non-ASCII,
        # negative/out-of-bounds indices, and str subclasses.
        out = run_m8("""
            import _testinternalcapi as capi

            class SubStr(str):
                pass

            def eq_const(s):
                a = (s == "x")
                b = (s != "x")
                c = 1 if s == "SELECT" else 0
                d = 1 if s != "" else 0
                return (a, b, c, d)

            def eq_dyn(a, b):
                r1 = (a == b)
                r2 = (a != b)
                r3 = 1 if a == b else 0
                r4 = 1 if a != b else 0
                return (r1, r2, r3, r4)

            def char_at(s, i):
                return s[i]

            capi.set_jit_warmup(16)
            for _ in range(40):
                assert eq_const("x") == (True, False, 0, 1)
                assert eq_const("y") == (False, True, 0, 1)
                assert eq_const("SELECT") == (False, True, 1, 1)
                assert eq_const("") == (False, True, 0, 0)
                assert eq_dyn("abc", "abc") == (True, False, 1, 0)
                assert eq_dyn("abc", "abd") == (False, True, 0, 1)
                assert char_at("abcdef", 0) == "a"
                assert char_at("abcdef", 5) == "f"

            for fn in (eq_const, eq_dyn, char_at):
                assert capi.jit_unit(fn.__code__) is not None

            # Dynamic non-interned strings (same & different, hashed & unhashed)
            s_sel = "".join(["SEL", "ECT"])
            s_sel2 = "".join(["SEL", "ECX"])
            assert eq_const(s_sel) == (False, True, 1, 1)
            assert eq_const(s_sel2) == (False, True, 0, 1)
            assert eq_dyn(s_sel, "SELECT") == (True, False, 1, 0)
            assert eq_dyn(s_sel, s_sel2) == (False, True, 0, 1)
            # Hash both and compare again (exercises cached-hash mismatch path)
            hash(s_sel)
            hash(s_sel2)
            assert eq_dyn(s_sel, s_sel2) == (False, True, 0, 1)
            assert eq_const(s_sel2) == (False, True, 0, 1)
            assert eq_dyn("", "") == (True, False, 1, 0)
            assert eq_dyn("a", "a") == (True, False, 1, 0)
            assert eq_dyn("a", "b") == (False, True, 0, 1)

            # Non-ASCII strings (Latin-1 / UCS-2 / UCS-4)
            u1 = "caf\u00e9"
            u2 = "".join(["caf", "\u00e9"])
            u3 = "caf\u00e8"
            assert eq_dyn(u1, u2) == (True, False, 1, 0)
            assert eq_dyn(u1, u3) == (False, True, 0, 1)
            assert eq_const("\u00e9") == (False, True, 0, 1)
            assert char_at(u1, 0) == "c"
            assert char_at(u1, 3) == "\u00e9"
            assert char_at("\U0001f600a", 1) == "a"
            assert char_at("\U0001f600a", 0) == "\U0001f600"

            # Negative index, out-of-bounds IndexError, and str subclass
            assert char_at("hello", -1) == "o"
            assert char_at("hello", -5) == "h"
            assert char_at(SubStr("xyz"), 1) == "y"
            assert eq_dyn(SubStr("abc"), "abc") == (True, False, 1, 0)
            for bad_idx in (5, -6, 100):
                try:
                    char_at("hello", bad_idx)
                    assert False, f"expected IndexError for {bad_idx}"
                except IndexError:
                    pass
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_getmethod_and_type_getattr_l1_inlined(self):
        # Verify megamorphic (FB_MEGA) GetMethod.Generic L1 probe (DESCR_FUNC,
        # DESCR_METHOD, INST_NO_DICT, INST_NOT_IN_KEYS, instance shadowing,
        # detached dicts, descriptors, class mutation) and Type-object
        # GetAttr.Generic L1 probe (DESCR_NONE/FUNC/METHOD + PyWrapperDescr_Type
        # as in pprint's type(obj).__repr__, plus metaclass data descriptors).
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            # 6 distinct classes to force FB_MEGA (>4 poly slots)
            class M1:
                tag = 1
                def compute(self, x): return x + 1
            class M2:
                tag = 2
                def compute(self, x): return x + 2
            class M3:
                tag = 3
                def compute(self, x): return x + 3
            class M4:
                tag = 4
                def compute(self, x): return x + 4
            class M5:
                __slots__ = ("v",)
                tag = 5
                def __init__(self, v=0): self.v = v
                def compute(self, x): return x + 5 + self.v
            class M6:
                tag = Box(6)
                def compute(self, x): return x + 6

            class MetaOverride(type):
                @property
                def tag(cls):
                    return "meta-prop"

            class WithMeta(metaclass=MetaOverride):
                tag = "class-attr"

            class WithCM:
                @classmethod
                def compute(cls, x):
                    return ("cm", x)

            class WithSM:
                @staticmethod
                def compute(x):
                    return ("sm", x)

            def call_compute(obj, x):
                return obj.compute(x)

            def call_copy(obj):
                return obj.copy()

            def read_repr(tp):
                return tp.__repr__

            def read_tag(tp):
                return tp.tag

            objs = [M1(), M2(), M3(), M4(), M5(10), M6()]
            builtins_copy = [{1: 2}, [1, 2], {1, 2}, bytearray(b"a"), M1(), M2()]
            M1.copy = lambda self: "m1"
            M2.copy = lambda self: "m2"
            types_repr = [dict, list, tuple, set, int, str, M1]
            types_tag = [M1, M2, M3, M4, M5, M6]

            capi.set_jit_warmup(64)
            for _ in range(30):
                for o in objs:
                    assert call_compute(o, 10) > 10
                for b in builtins_copy[:4]:
                    assert call_copy(b) == b
                assert call_copy(builtins_copy[4]) == "m1"
                assert call_copy(builtins_copy[5]) == "m2"
                for tp in types_repr:
                    assert read_repr(tp) is tp.__repr__
                for tp in types_tag:
                    assert read_tag(tp) is tp.tag

            for fn in (call_compute, call_copy, read_repr, read_tag):
                assert capi.jit_unit(fn.__code__) is not None

            # Instance shadowing + detached dict on INST_NOT_IN_KEYS
            m1_shadow = M1()
            m1_shadow.compute = lambda x: x * 100
            assert call_compute(m1_shadow, 3) == 300
            m2_det = M2()
            d = m2_det.__dict__
            d["compute"] = lambda x: x * 200
            assert call_compute(m2_det, 4) == 800

            # classmethod / staticmethod / missing method fallback
            assert call_compute(WithCM(), 7) == ("cm", 7)
            assert call_compute(WithSM(), 7) == ("sm", 7)
            try:
                call_compute(object(), 1)
                assert False, "expected AttributeError"
            except AttributeError:
                pass

            # Type getattr edge cases: metaclass data descriptor, classmethod,
            # missing attr, and dynamic class mutation invalidating L1 version.
            assert read_tag(WithMeta) == "meta-prop"
            class CustomRepr:
                def __repr__(self): return "custom"
            assert read_repr(CustomRepr) is CustomRepr.__repr__
            M3.tag = 333
            assert read_tag(M3) == 333
            M3.compute = lambda self, x: x + 300
            assert call_compute(M3(), 5) == 305
            try:
                read_tag(object)
                assert False, "expected AttributeError"
            except AttributeError:
                pass

            # Exact refcount balance on both GetMethod and Type GetAttr
            b = Box(99)
            ref = weakref.ref(b)
            M6.tag = b
            del b
            got = read_tag(M6)
            assert got.v == 99
            del got
            M6.tag = 0
            gc.collect()
            assert ref() is None

            inst = M1()
            iref = weakref.ref(inst)
            assert call_compute(inst, 1) == 2
            del inst
            gc.collect()
            assert iref() is None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_pea_temp_tuple_sinking_and_cold_materialization(self):
        # Verify Partial Escape Analysis (PEA) temp-tuple sinking across
        # inlined callees, constant tuple indexing, heap object refcounts,
        # and cold guard-miss materialization (finalizer drain exit).
        import gc, sys, weakref
        import _testinternalcapi as capi

        log = []

        class Box:
            def __init__(self, v):
                self.v = v

        class Finalizer:
            def __del__(self):
                log.append("del")

        def pair_arith(a, b):
            return (a + 1, b + 2)

        def call_unpack_loop(n):
            s = 0
            for i in range(n):
                a, b = pair_arith(i, i * 2)
                s += a + b
            return s

        def tuple_index_temp(a, b):
            return (a + 1, b + 2)[0] + (a + 3, b + 4)[1]

        def pair_with_tmp(x, y, obj):
            tmp = obj
            return (x, y)

        def caller_with_del(x, y, obj):
            a, b = pair_with_tmp(x, y, obj)
            return (a, b)

        b1, b2 = Box(10), Box(20)
        for _ in range(50):
            self.assertEqual(call_unpack_loop(5), 45)
            self.assertEqual(tuple_index_temp(3, 4), 12)
            self.assertEqual(caller_with_del(b1, b2, 0), (b1, b2))

        for fn in (call_unpack_loop, tuple_index_temp, caller_with_del):
            self.assertTrue(capi.jit_compile(fn.__code__))

        self.assertEqual(call_unpack_loop(5), 45)
        self.assertEqual(call_unpack_loop(0), 0)
        self.assertEqual(tuple_index_temp(3, 4), 12)
        self.assertEqual(tuple_index_temp(1.5, 2.5), 9.0)

        rc1, rc2 = sys.getrefcount(b1), sys.getrefcount(b2)
        self.assertEqual(caller_with_del(b1, b2, 0), (b1, b2))
        self.assertEqual(log, [])
        # Trigger cold guard-miss tuple materialization via pending __del__.
        self.assertEqual(caller_with_del(b1, b2, Finalizer()), (b1, b2))
        self.assertEqual(log, ["del"])
        self.assertEqual((sys.getrefcount(b1), sys.getrefcount(b2)), (rc1, rc2))

        w1, w2 = weakref.ref(b1), weakref.ref(b2)
        del b1, b2
        gc.collect()
        self.assertIsNone(w1())
        self.assertIsNone(w2())

        # Also verify PEA actually fires (pea_tuples >= 1) in method summary.
        res = script_helper.assert_python_ok(
            "-c",
            textwrap.dedent("""
                import _testinternalcapi as capi
                def pair(a, b):
                    return (a + 1, b + 2)
                def call_unpack(n):
                    s = 0
                    for i in range(n):
                        a, b = pair(i, i * 2)
                        s += a + b
                    return s
                def idx_temp(a, b):
                    return (a + 1, b + 2)[0] + (a + 3, b + 4)[1]
                for _ in range(50):
                    assert call_unpack(5) == 45
                    assert idx_temp(3, 4) == 12
                assert capi.jit_compile(call_unpack.__code__)
                assert capi.jit_compile(idx_temp.__code__)
                assert call_unpack(5) == 45
                assert idx_temp(3, 4) == 12
            """),
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="summary",
        )
        lines = (res.out.decode() + res.err.decode()).splitlines()
        call_lines = [l for l in lines if "call_unpack" in l]
        idx_lines = [l for l in lines if "idx_temp" in l]
        self.assertTrue(any("pea_tuples=1" in l for l in call_lines), lines)
        self.assertTrue(any("pea_tuples=2" in l for l in idx_lines), lines)

    def test_inlined_callee_special_fast_paths(self):
        # Verify unified method_special.c fast paths fire inside Mode-1 inlined
        # callees without materializing vframes, and cold fallbacks rejoin inline.
        out = run_m8("""
            import _testinternalcapi as capi

            class A: pass
            class B: pass
            class C: pass
            class D: pass
            class SubD(D): pass

            def callee(s, i, target, d, out, seen, obj):
                ch = s[i]
                same = (ch == target)
                v = d[ch] if ch in d else 0
                if same:
                    out.append(v)
                in_seen = ch in seen
                is_ok = isinstance(obj, (A, B, C, D))
                return v + (1 if in_seen else 0) + (10 if is_ok else 0)

            def driver(s, target, d, seen, obj):
                out = []
                total = 0
                for i in range(len(s)):
                    total += callee(s, i, target, d, out, seen, obj)
                return total, out

            d = {"a": 3, "b": 5, "c": 7}
            seen = {"a", "c"}
            a_obj = A()
            capi.set_jit_warmup(32)
            for _ in range(80):
                t, out = driver("abcba", "a", d, seen, a_obj)
                assert t == (3+1+10) + (5+10) + (7+1+10) + (5+10) + (3+1+10)
                assert out == [3, 3]
            assert capi.jit_unit(driver.__code__) is not None

            # Exercise cold fallbacks inside the inlined callee: non-ASCII str,
            # missing dict/set keys, subclass and non-matching isinstance.
            t2, out2 = driver("a\\u00e9z", "\\u00e9", {"a": 1, "\\u00e9": 2}, {"a"}, SubD())
            assert t2 == (1+1+10) + (2+10) + (0+10)
            assert out2 == [2]
            t3, out3 = driver("ab", "b", d, seen, 123)
            assert t3 == (3+1) + 5
            assert out3 == [5]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_dict_int51_ptr_store_and_isinstance4(self):
        # Verify inline int51/ptr dict Probe-0 (small & wide dk_indices),
        # SetItem.Dict update-existing (with refcount balance and dict watchers),
        # and constant 4-tuple isinstance.
        out = run_m8("""
            import gc, weakref, _testcapi, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            class T1: pass
            class T2: pass
            class T3: pass
            class T4: pass
            class SubT4(T4): pass

            def dict_ops_int(d, keys):
                s = 0
                for k in keys:
                    if k in d:
                        v = d[k]
                        d[k] = v + 1
                        s += v
                return s

            def dict_ops_str_update(d, val):
                d["k1"] = val
                d["k2"] = val
                return d["k1"]

            def dict_ops_ptr(d, k):
                return (k in d, d[k] if k in d else -1)

            def check4(x):
                return isinstance(x, (T1, T2, T3, T4))

            capi.set_jit_warmup(32)

            # Small int51 dict (log2 < 8), including -1 (hash -2) and 1
            small_d = {-1: 10, 0: 20, 1: 30, 42: 40}
            keys_small = [-1, 0, 1, 42, 99]
            for _ in range(80):
                dict_ops_int(small_d, keys_small)
            assert small_d[-1] == 90 and small_d[42] == 120

            # Wide int51 dict (log2 >= 8, 2-byte dk_indices)
            wide_d = {i: i for i in range(400)}
            keys_wide = [0, 1, 150, 399, 500]
            for _ in range(80):
                dict_ops_int(wide_d, keys_wide)
            assert wide_d[0] == 80 and wide_d[399] == 479

            # Bool/float equality edge cases with int keys
            assert dict_ops_int(small_d, [True, 0.0, 10**30]) > 0

            # Pointer-hashed object keys (types)
            ptr_d = {int: 1, str: 2, list: 3, T1: 4}
            for _ in range(80):
                assert dict_ops_ptr(ptr_d, int) == (True, 1)
                assert dict_ops_ptr(ptr_d, T1) == (True, 4)
                assert dict_ops_ptr(ptr_d, tuple) == (False, -1)

            # Str SetItem.Dict update-existing: refcount parity + weakref
            sd = {"k1": Box(1), "k2": Box(2)}
            for i in range(80):
                dict_ops_str_update(sd, i)
            b = Box(77)
            ref = weakref.ref(b)
            dict_ops_str_update(sd, b)
            del b
            dict_ops_str_update(sd, 0)
            gc.collect()
            assert ref() is None

            # Watched dict MUST fall back to C so PyDict_Watch sees modifications
            wid = _testcapi.add_dict_watcher(0)
            try:
                _testcapi.watch_dict(wid, sd)
                _testcapi.get_dict_watcher_events()
                dict_ops_str_update(sd, 123)
                ev = _testcapi.get_dict_watcher_events()
                assert ev == ["mod:k1:123", "mod:k2:123"], ev
                _testcapi.unwatch_dict(wid, sd)
            finally:
                _testcapi.clear_dict_watcher(wid)

            # Constant 4-tuple isinstance
            objs = [T1(), T2(), T3(), T4(), SubT4(), object(), 42]
            for _ in range(80):
                res = [check4(o) for o in objs]
                assert res == [True, True, True, True, True, False, False]

            for fn in (dict_ops_int, dict_ops_str_update, dict_ops_ptr, check4):
                assert capi.jit_unit(fn.__code__) is not None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_freelist_inline_tuple_list_alloc(self):
        # Verify r12-direct tstate->freelists inline pop for Build.Tuple (n=0..4),
        # TupleTrack no-counted-refs fast path, enumerate, and Build.List (n=0..4).
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Node:
                def __init__(self, v):
                    self.v = v

            def make_tuples(a, b, c):
                t0 = ()
                t1 = (a,)
                t2 = (a, b)
                t3 = (a, b, c)
                t4 = (a, b, c, 99)
                return t0, t1, t2, t3, t4

            def make_lists(a, b, c, d):
                l0 = []
                l1 = [a]
                l2 = [a, b]
                l3 = [a, b, c]
                l4 = [a, b, c, d]
                l5 = [a, b, c, d, 5]
                return l0, l1, l2, l3, l4, l5

            def enum_sum(xs):
                total = 0
                for i, v in enumerate(xs):
                    total += i + v
                return total

            capi.set_jit_warmup(32)
            # Warmup populates freelists and compiles all three functions
            for i in range(100):
                t0, t1, t2, t3, t4 = make_tuples(i, i + 1, None)
                assert t0 == () and t1 == (i,) and t2 == (i, i + 1)
                assert t3 == (i, i + 1, None) and t4 == (i, i + 1, None, 99)
                l0, l1, l2, l3, l4, l5 = make_lists(i, i + 1, i + 2, i + 3)
                assert len(l0) == 0 and len(l4) == 4 and len(l5) == 5
                assert enum_sum([10, 20, 30, 40]) == 106

            for fn in (make_tuples, make_lists, enum_sum):
                assert capi.jit_unit(fn.__code__) is not None

            # Verify GC tracking invariants on inline-allocated tuples & lists
            t0, t1, t2, t3, t4 = make_tuples(1, 2, True)
            assert not gc.is_tracked(t0)
            assert not gc.is_tracked(t2)
            assert not gc.is_tracked(t3)

            # Mortal non-GC string inside 2/3-tuple: falls back to TupleTrack, untracked
            s = ("dyn_" + str(12345))
            _, _, ts2, ts3, _ = make_tuples(s, 7, None)
            assert not gc.is_tracked(ts2) and not gc.is_tracked(ts3)
            assert ts2 == (s, 7) and ts3 == (s, 7, None)

            # GC object inside 2/3-tuple: falls back to TupleTrack, MUST be tracked
            n = Node(55)
            nref = weakref.ref(n)
            _, _, tg2, tg3, tg4 = make_tuples(n, 7, None)
            assert gc.is_tracked(tg2) and gc.is_tracked(tg3) and gc.is_tracked(tg4)
            del n, tg2, tg3, tg4, _
            gc.collect()
            assert nref() is None

            # Empty embedded list (n=0) starts untracked and re-tracks on GC append;
            # non-empty embedded lists (n=1..4) with GC items are tracked and resize past 4.
            n2 = Node(88)
            nref2 = weakref.ref(n2)
            l0, l1, l2, l3, l4, l5 = make_lists(n2, 2, 3, 4)
            assert not gc.is_tracked(l0)
            l0.append(n2)
            assert gc.is_tracked(l0)
            for lst in (l1, l2, l3, l4, l5):
                assert gc.is_tracked(lst)
            l4.extend([10, 20, 30])
            assert len(l4) == 7 and l4[0] is n2
            del n2, l0, l1, l2, l3, l4, l5, lst
            gc.collect()
            assert nref2() is None

            # Empty freelist miss path (gc.collect clears freelists!)
            kept_t = [make_tuples(i, i + 1, i + 2) for i in range(60)]
            kept_l = [make_lists(i, i + 1, i + 2, i + 3) for i in range(100)]
            assert len(kept_t) == 60 and len(kept_l) == 100
            del kept_t, kept_l
            gc.collect()
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_post_pea_tuple_track_with_trailing_guard(self):
        # Regression test for Iter 5 sqlglot/chaos compile failure:
        # lower_post_pea_tuple_track splits a block with trailing guards and
        # must keep b->nguards == b->ir->nsnaps so subsequent guards compile.
        out = run_m8("""
            import _testinternalcapi as capi

            class Box:
                def __init__(self, x):
                    self.x = x

            def build_pair_then_guard(box, a, b):
                pair = (a, b)
                # Guarded attribute load in same EBB after TupleTrack
                v = box.x
                return pair, v

            box = Box(7)
            for i in range(1500):
                p, v = build_pair_then_guard(box, i, i + 1)
                assert p == (i, i + 1) and v == 7
            u = capi.jit_unit(build_pair_then_guard.__code__)
            assert u is not None and u["published"], u
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_int51_dict_probe1_collision_and_soundness(self):
        # Regression test for Iter 5 deepcopy_memo int51 probe-1 collision path
        # (16B-aligned pointer ids collide at slot 0 on probe-0, hit/miss at probe-1)
        # plus soundness with float/bool/custom-eq equal-hash keys at slot 0.
        out = run_m8("""
            import _testinternalcapi as capi

            def lookup_memo(memo, k):
                if k in memo:
                    return memo[k]
                return -1

            # 16-byte aligned int51 keys all hash to slot 0 (k & 7 == 0)
            k0, k1, k2 = 0x40000010, 0x40000020, 0x40000040
            k_miss = 0x40000060
            memo = {k0: 100, k1: 200, k2: 300}
            for _ in range(400):
                assert lookup_memo(memo, k0) == 100
                assert lookup_memo(memo, k1) == 200
                assert lookup_memo(memo, k2) == 300
                assert lookup_memo(memo, k_miss) == -1
                assert lookup_memo(memo, -1) == -1

            # Soundness: float 1.0 at probe-0 has same hash as int 1
            fdict = {1.0: "float_one", 9: "nine"}
            assert lookup_memo(fdict, 1) == "float_one"
            assert lookup_memo(fdict, 9) == "nine"
            assert lookup_memo(fdict, 17) == -1

            # Soundness: custom __eq__ with colliding hash
            class EqOne:
                def __hash__(self):
                    return 1
                def __eq__(self, other):
                    return other == 1
            cdict = {EqOne(): "custom_one", 9: "nine"}
            assert lookup_memo(cdict, 1) == "custom_one"
            assert lookup_memo(cdict, 9) == "nine"

            # Negative int51 colliding keys (verify SAR vs SHR soundness)
            ndict = {-8: "m8", -16: "m16", -24: "m24", -2: "m2"}
            assert lookup_memo(ndict, -8) == "m8"
            assert lookup_memo(ndict, -16) == "m16"
            assert lookup_memo(ndict, -24) == "m24"
            assert lookup_memo(ndict, -2) == "m2"
            assert lookup_memo(ndict, -32) == -1

            # Wide 2-byte index dict (dk_log2_size >= 8) with colliding keys
            wdict = {i * 256: i for i in range(180)}
            assert lookup_memo(wdict, 0) == 0
            assert lookup_memo(wdict, 256) == 1
            assert lookup_memo(wdict, 512) == 2
            assert lookup_memo(wdict, 256 * 200) == -1

            u = capi.jit_unit(lookup_memo.__code__)
            assert u is not None and u["published"], u
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_post_close_slot_forwarding_and_finalizer_safety(self):
        # Verify post-own.Close forwarding on leaf locals / temps AND that
        # non-leaf own.Close with a __del__ finalizer stays sound.
        out = run_m8("""
            import gc, sys, weakref, _testinternalcapi as capi

            log = []
            class Finalizer:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    log.append(self.tag)

            def overwrite_leaf_and_reuse(items):
                cur = "init"
                total = 0
                for s in items:
                    cur = s + "!"
                    total += len(cur) + ord(cur[0])
                return total, cur

            def overwrite_finalizer_and_reuse(n):
                x = Finalizer(0)
                acc = 0
                for i in range(1, n + 1):
                    # Overwrites x, triggering Finalizer.__del__ via own.Close
                    x = Finalizer(i)
                    acc += x.tag
                return acc, x.tag

            capi.set_jit_warmup(32)
            words = ["alpha", "beta", "gamma", "delta"]
            for _ in range(80):
                t, last = overwrite_leaf_and_reuse(words)
                assert t == sum(len(w) + 1 + ord(w[0]) for w in words)
                assert last == "delta!"
                log.clear()
                acc, last_tag = overwrite_finalizer_and_reuse(5)
                assert acc == 15 and last_tag == 5
                assert log == [0, 1, 2, 3, 4, 5], log

            # Adversarial __del__ mutating caller's f_locals: non-leaf own.Close
            # must NOT forward the pre-close local value past the finalizer!
            class MutatingFinalizer:
                def __init__(self, new_val):
                    self.new_val = new_val
                def __del__(self):
                    f = sys._getframe(1)
                    if "x" in f.f_locals:
                        f.f_locals["x"] = self.new_val

            def overwrite_with_mutating_del(n):
                x = MutatingFinalizer(999)
                for _ in range(n):
                    x = MutatingFinalizer(777)
                # Overwriting x with 1 invokes MutatingFinalizer.__del__, which
                # replaces local x in f_locals with 777!
                x = 1
                return x

            for _ in range(80):
                assert overwrite_with_mutating_del(2) == 777

            # Verify refcount parity on finalizer object after loop
            log.clear()
            acc, last_tag = overwrite_finalizer_and_reuse(3)
            gc.collect()
            assert acc == 6 and last_tag == 3 and log == [0, 1, 2, 3], log
            assert capi.jit_unit(overwrite_leaf_and_reuse.__code__) is not None
            assert capi.jit_unit(overwrite_finalizer_and_reuse.__code__) is not None
            assert capi.jit_unit(overwrite_with_mutating_del.__code__) is not None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_selective_cold_rejoin_facts_and_hoisted_body_gate(self):
        # Verify selective cold-rejoin preserves unaffected facts while
        # invalidating slots mutated on a cold IC-miss path, and that hoisted
        # body gates divert cleanly on specialization invalidation.
        out = run_m8("""
            import _testinternalcapi as capi

            G = 10
            class Box:
                def __init__(self, v):
                    self.v = v

            def cold_rejoin_and_gate(box, xs):
                # Hot path keeps box.v exact int and G constant; cold path hits
                # float/str addition on x and still must observe exact results.
                base = box.v
                total = 0
                for x in xs:
                    y = x + 1
                    total = total + y + base + G
                return total

            capi.set_jit_warmup(32)
            b = Box(3)
            for _ in range(80):
                assert cold_rejoin_and_gate(b, [1, 2, 3, 4]) == 66

            assert capi.jit_unit(cold_rejoin_and_gate.__code__) is not None

            # Trigger cold IC-miss path (float addition) and rejoin hot loop
            r_float = cold_rejoin_and_gate(b, [1, 2.5, 3])
            assert r_float == (2 + 13) + (3.5 + 13) + (4 + 13), r_float

            # Invalidate global watcher + attribute shape to test gate diversion
            G = 20
            b.extra = 99
            assert cold_rejoin_and_gate(b, [1, 2, 3, 4]) == 106
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_unboxed_foriter_list_tuple_index_edges(self):
        # Verify de-retagged ForIter.List / ForIter.Tuple index across normal
        # completion, early break, mid-loop exception, and list mutation.
        out = run_m8("""
            import _testinternalcapi as capi

            def sum_list(xs, stop_at=-1, fail_at=-1):
                s = 0
                for x in xs:
                    if x == fail_at:
                        raise ValueError("boom")
                    if x == stop_at:
                        break
                    s += x
                return s

            def sum_tuple(ts, stop_at=-1):
                s = 0
                for x in ts:
                    if x == stop_at:
                        break
                    s += x
                return s

            def mutate_during_iter(xs):
                s = 0
                for x in xs:
                    s += x
                    if len(xs) > 3:
                        xs.pop()
                return s

            capi.set_jit_warmup(32)
            data_l = list(range(1, 51))
            data_t = tuple(range(1, 51))
            for _ in range(80):
                assert sum_list(data_l) == 1275
                assert sum_tuple(data_t) == 1275
                assert mutate_during_iter([1, 2, 3, 4, 5, 6]) == 6

            for fn in (sum_list, sum_tuple, mutate_during_iter):
                assert capi.jit_unit(fn.__code__) is not None

            # Edge cases: empty, break, exception, long list (> warmup)
            assert sum_list([]) == 0
            assert sum_tuple(()) == 0
            assert sum_list(data_l, stop_at=10) == 45
            assert sum_tuple(data_t, stop_at=10) == 45
            assert sum_list(list(range(2500))) == 2500 * 2499 // 2
            try:
                sum_list(data_l, fail_at=7)
                assert False, "expected ValueError"
            except ValueError as e:
                assert str(e) == "boom"
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_multi_return_inlining_pea_and_cold_budget(self):
        # Verify multi-return tuple-returning callees (including BranchTruth.Int
        # `if x & 1:`) tail-duplicate into UnpackSequence so PEA sinks each arm
        # (pea_tuples == 2 and pea_tuples == 3), and verify cold error-block
        # pruning allows >128-word callees to inline and raise properly.
        res = script_helper.assert_python_ok(
            "-c",
            textwrap.dedent("""
                import _testinternalcapi as capi

                def pair2(x):
                    if x & 1:
                        return (x + 1, x + 2)
                    return (x + 3, x + 4)

                def pair3(x):
                    r = x % 3
                    if r == 0:
                        return (x, x + 1)
                    if r == 1:
                        return (x + 2, x + 3)
                    return (x + 4, x + 5)

                def caller2(n):
                    s = 0
                    for i in range(n):
                        a, b = pair2(i)
                        s += a + b
                    return s

                def caller3(n):
                    s = 0
                    for i in range(n):
                        a, b = pair3(i)
                        s += a + b
                    return s

                # Callee with >128 raw words due to cold error branches,
                # but a small hot path (< 160 words).
                def checked_add(x, y):
                    if x < 0:
                        a = ("neg_x", x, y, x - 1, y - 1, x - 2, y - 2,
                             x - 3, y - 3, x - 4, y - 4, x - 5, y - 5)
                        b = (a, x * 2, y * 2, x * 3, y * 3, x * 4, y * 4,
                             x * 5, y * 5, x * 6, y * 6, x * 7, y * 7)
                        raise ValueError(b)
                    if y < 0:
                        a = ("neg_y", x, y, x + 1, y + 1, x + 2, y + 2,
                             x + 3, y + 3, x + 4, y + 4, x + 5, y + 5)
                        b = (a, x * 8, y * 8, x * 9, y * 9, x * 10, y * 10,
                             x * 11, y * 11, x * 12, y * 12, x * 13, y * 13)
                        raise ValueError(b)
                    return x + y

                def caller_checked(n):
                    s = 0
                    for i in range(n):
                        s += checked_add(i, 1)
                    return s

                capi.set_jit_warmup(32)
                for _ in range(50):
                    assert caller2(20) == 480
                    assert caller3(20) == 476
                    assert caller_checked(20) == 210
                assert capi.jit_compile(caller2.__code__)
                assert capi.jit_compile(caller3.__code__)
                assert capi.jit_compile(caller_checked.__code__)
                assert caller2(20) == 480
                assert caller3(20) == 476
                assert caller_checked(20) == 210

                # Exercise bigint fallback on BranchTruth.Int inside inlined pair2
                big = (1 << 80) + 1
                a, b = pair2(big)
                assert a == big + 1 and b == big + 2

                # Exercise cold error path on checked_add
                try:
                    checked_add(-1, 5)
                    assert False, "expected ValueError"
                except ValueError:
                    pass
                print("OK")
            """),
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="summary",
        )
        out_lines = res.out.decode().splitlines()
        self.assertEqual(out_lines[-1], "OK")
        err_lines = res.err.decode().splitlines()
        c2_lines = [l for l in err_lines if "caller2 " in l]
        c3_lines = [l for l in err_lines if "caller3 " in l]
        self.assertTrue(any("pea_tuples=2" in l for l in c2_lines), c2_lines)
        self.assertTrue(any("pea_tuples=3" in l for l in c3_lines), c3_lines)

    def test_borrowed_ro_inlined_args_and_poly_init(self):
        # Verify borrowed read-only local arguments across Mode-1 inlined
        # callees (both hot return and cold materialization/exception paths)
        # and 2-arm polymorphic Call.Init inlining.
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Token:
                def __init__(self, v):
                    self.v = v

            class P1:
                def __init__(self, a, b):
                    self.x = a + b

            class P2:
                def __init__(self, a, b):
                    self.x = a * 2 + b

            class P3:
                def __init__(self, a, b):
                    self.x = a + b * 3

            def ro_callee(tok, scale, fail):
                if fail:
                    raise RuntimeError(tok.v)
                return tok.v * scale + 1

            def call_ro_driver(tok, n, fail_at=-1):
                s = 0
                for i in range(n):
                    s += ro_callee(tok, 3, i == fail_at)
                return s

            def poly_init_driver(classes, n):
                s = 0
                for i in range(n):
                    cls = classes[i & 1]
                    obj = cls(i, 5)
                    s += obj.x
                return s

            capi.set_jit_warmup(32)
            tok = Token(7)
            for _ in range(80):
                assert call_ro_driver(tok, 10) == 220
                assert poly_init_driver((P1, P2), 10) == sum(
                    (i + 5 if (i & 1) == 0 else i * 2 + 5) for i in range(10)
                )

            assert capi.jit_unit(call_ro_driver.__code__) is not None
            assert capi.jit_unit(poly_init_driver.__code__) is not None

            # Cold exception materialization path MUST dup borrowed arg safely
            t2 = Token(11)
            ref = weakref.ref(t2)
            try:
                call_ro_driver(t2, 10, fail_at=4)
                assert False, "expected RuntimeError"
            except RuntimeError as e:
                assert e.args == (11,)
            del t2
            gc.collect()
            assert ref() is None

            # 3rd class triggers polymorphic miss fallback cleanly
            assert poly_init_driver((P1, P3), 6) == sum(
                (i + 5 if (i & 1) == 0 else i + 15) for i in range(6)
            )
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_inline_math_floor_ceil_and_int_float(self):
        out = run_m8("""
            import math, _testinternalcapi as capi

            class MyFloat(float):
                def __floor__(self):
                    return 777
                def __ceil__(self):
                    return 888
                def __int__(self):
                    return 999

            class MyInt(int):
                def __floor__(self):
                    return 111
                def __ceil__(self):
                    return 222
                def __int__(self):
                    return 333

            class CustomObj:
                def __floor__(self):
                    return -42
                def __ceil__(self):
                    return 42
                def __int__(self):
                    return 123

            def helper_round(x):
                return math.floor(x), math.ceil(x), int(x)

            def driver_floor(x):
                return math.floor(x)

            def driver_ceil(x):
                return math.ceil(x)

            def driver_int(x):
                return int(x)

            def driver_inlined(x):
                return helper_round(x)

            def driver_int_to_double_fold(n):
                s = 0
                for i in range(n):
                    d = i + 0.0
                    s += math.floor(d) + math.ceil(d) + int(d)
                return s

            capi.set_jit_warmup(32)
            for i in range(100):
                x = (i - 50) * 0.37
                assert driver_floor(x) == int(math.floor(x))
                assert driver_ceil(x) == int(math.ceil(x))
                assert driver_int(x) == math.trunc(x)
                assert driver_inlined(x) == (math.floor(x), math.ceil(x), math.trunc(x))
                assert driver_int_to_double_fold(5) == 30

            for fn in (driver_floor, driver_ceil, driver_int, driver_inlined,
                       driver_int_to_double_fold):
                u = capi.jit_unit(fn.__code__)
                assert u is not None and u["published"], f"{fn.__name__} not compiled"

            # Comprehensive edge cases on compiled JIT-M units
            b50 = 1 << 50
            cases = [
                (0.0, 0, 0, 0),
                (-0.0, 0, 0, 0),
                (0.5, 0, 1, 0),
                (-0.5, -1, 0, 0),
                (3.7, 3, 4, 3),
                (-3.7, -4, -3, -3),
                (3.0, 3, 3, 3),
                (-3.0, -3, -3, -3),
                (float(b50 - 1), b50 - 1, b50 - 1, b50 - 1),
                (float(b50) - 0.5, b50 - 1, b50, b50 - 1),
                (float(b50), b50, b50, b50),
                (float(-b50), -b50, -b50, -b50),
                (float(-b50) - 0.5, -b50 - 1, -b50, -b50),
                (float(-b50) - 1.0, -b50 - 1, -b50 - 1, -b50 - 1),
                (1e20, 100000000000000000000, 100000000000000000000, 100000000000000000000),
                (-1e20, -100000000000000000000, -100000000000000000000, -100000000000000000000),
                (42, 42, 42, 42),
                (-42, -42, -42, -42),
                (b50 - 1, b50 - 1, b50 - 1, b50 - 1),
                (-b50, -b50, -b50, -b50),
                (b50 + 5, b50 + 5, b50 + 5, b50 + 5),
                (True, 1, 1, 1),
                (False, 0, 0, 0),
                (MyFloat(2.5), 777, 888, 999),
                (MyInt(5), 111, 222, 333),
                (CustomObj(), -42, 42, 123),
            ]
            for x, wf, wc, wi in cases:
                rf = driver_floor(x)
                rc = driver_ceil(x)
                ri = driver_int(x)
                assert (rf, rc, ri) == (wf, wc, wi), f"mismatch for {x!r}: {(rf, rc, ri)} != {(wf, wc, wi)}"
                assert driver_inlined(x) == (wf, wc, wi)
                if isinstance(x, bool):
                    assert type(rf) is int and type(rc) is int and type(ri) is int

            # NaN and +/-inf must raise the exact Python exceptions
            for bad, exc in ((float("nan"), ValueError),
                             (float("inf"), OverflowError),
                             (float("-inf"), OverflowError)):
                for fn in (driver_floor, driver_ceil, driver_int):
                    try:
                        fn(bad)
                        assert False, f"{fn.__name__}({bad}) did not raise"
                    except exc:
                        pass

            # String arg to int() falls back cleanly
            assert driver_int("12345") == 12345

            # Rebinding callee `int` must bypass the inline guard
            def rebind_int(fn, x):
                return fn(x)
            for _ in range(100):
                assert rebind_int(int, 3.9) == 3
            assert capi.jit_unit(rebind_int.__code__) is not None
            assert rebind_int(float, 3) == 3.0
            assert rebind_int(lambda v: v * 10, 3) == 30
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_str_dict_wide_u16_and_u32_probes(self):
        out = run_m8("""
            import gc, weakref, _testinternalcapi as capi

            class Box:
                def __init__(self, v):
                    self.v = v

            def probe_dynamic(d, keys, missing_key, update_val):
                total = 0
                hits = 0
                for k in keys:
                    if k in d:
                        hits += 1
                    total += d[k]
                    total += d.get(k, -1000)
                total += d.get(missing_key, 7)
                if missing_key in d:
                    total += 999999
                d[keys[0]] = update_val
                return total, hits

            def probe_const(d, val):
                h = "k_const" in d
                a = d["k_const"]
                b = d.get("k_const", -1)
                c = d.get("k_never_present", 13)
                d["k_const"] = val
                return h, a, b, c

            capi.set_jit_warmup(32)
            # Warmup on small u8 dict first
            small = {f"s{i}": i for i in range(16)}
            small["k_const"] = 5
            skeys = [f"s{i}" for i in range(8)]
            for _ in range(100):
                probe_dynamic(small, skeys, "nope", 0)
                probe_const(small, 5)
            assert capi.jit_unit(probe_dynamic.__code__) is not None
            assert capi.jit_unit(probe_const.__code__) is not None

            # u16 dict (dk_log2_size >= 8, e.g. 300 entries -> log2=9)
            d16 = {f"u16_{i}": i for i in range(300)}
            d16["k_const"] = 100
            # Delete some keys to introduce DKIX_DUMMY tombstones
            for i in range(0, 100, 3):
                del d16[f"u16_{i}"]
            k16 = [f"u16_{i}" for i in range(1, 300, 3)]
            tot, hits = probe_dynamic(d16, k16, "u16_0", 4242)
            assert hits == len(k16)
            assert tot == 2 * sum(range(1, 300, 3)) + 7
            assert d16[k16[0]] == 4242
            # Non-interned equal string key must fall back cleanly to value eq
            non_interned = "".join(["u", "1", "6", "_", "1"])
            assert non_interned is not k16[0]
            assert probe_dynamic(d16, [non_interned], "u16_0", 5151) == (4242 * 2 + 7, 1)
            assert d16[k16[0]] == 5151
            assert probe_const(d16, 200) == (True, 100, 100, 13)
            assert d16["k_const"] == 200

            # u32 dict (dk_log2_size >= 16, > 43690 entries -> log2=16)
            d32 = {f"u32_{i}": i for i in range(45000)}
            d32["k_const"] = 777
            for i in range(0, 500, 5):
                del d32[f"u32_{i}"]
            k32 = [f"u32_{i}" for i in range(1, 500, 5)] + ["u32_44999"]
            expected_sum = sum(range(1, 500, 5)) + 44999
            tot32, hits32 = probe_dynamic(d32, k32, "u32_0", 9876)
            assert hits32 == len(k32)
            assert tot32 == 2 * expected_sum + 7
            assert d32[k32[0]] == 9876
            assert probe_const(d32, 888) == (True, 777, 777, 13)
            assert d32["k_const"] == 888

            # Refcount / ownership check on u16 & u32 inline store overwrite
            def store_obj(d, k, v):
                d[k] = v
            for _ in range(100):
                store_obj(small, "s0", 0)
            b16, b32 = Box(16), Box(32)
            r16, r32 = weakref.ref(b16), weakref.ref(b32)
            d16["k_const"] = b16
            d32["k_const"] = b32
            del b16, b32
            store_obj(d16, "k_const", 1)
            store_obj(d32, "k_const", 2)
            gc.collect()
            assert r16() is None and r32() is None
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_builtin_monkeypatch_before_warmup_no_miscompile(self):
        # P0-1 regression: monkey-patching builtins.getattr / hasattr /
        # issubclass to another PyCFunction before JIT warmup must NOT poison
        # the intrinsic matcher (which must resolve against immutable
        # interp->builtins_copy and verify ml_name).
        out = run_m8("""
            import builtins, math, _testinternalcapi as capi

            orig_getattr = builtins.getattr
            orig_hasattr = builtins.hasattr
            orig_issubclass = builtins.issubclass
            capi.set_jit_warmup(16)

            class Obj:
                x = 42

            def call_copysign(a, b):
                return math.copysign(a, b)

            def call_patched_getattr(a, b):
                return getattr(a, b)

            def call_real_getattr(o):
                return orig_getattr(o, "x")

            def call_real_hasattr(o):
                return orig_hasattr(o, "x")

            try:
                builtins.getattr = math.copysign
                builtins.hasattr = math.atan2
                builtins.issubclass = math.pow
                # Warm up while builtins.getattr is hijacked to math.copysign.
                # Previously this cached math.copysign as the getattr intrinsic!
                for _ in range(40):
                    assert call_patched_getattr(3.0, -1.0) == -3.0
                    assert call_copysign(5.0, -2.0) == -5.0
            finally:
                builtins.getattr = orig_getattr
                builtins.hasattr = orig_hasattr
                builtins.issubclass = orig_issubclass

            # After restore, math.copysign must still compute copysign (NOT getattr!),
            # and genuine getattr/hasattr must work and compile normally.
            obj = Obj()
            for _ in range(40):
                assert call_copysign(7.0, -3.0) == -7.0
                assert call_patched_getattr(obj, "x") == 42
                assert call_real_getattr(obj) == 42
                assert call_real_hasattr(obj) is True
            u = capi.jit_unit(call_real_getattr.__code__)
            assert u is not None and u["published"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_str_affix_9_to_16_bytes_inlined(self):
        # P1-4: Method JIT str.startswith/endswith routed through
        # _pyjit_sink_ascii_bytes_eq supports constant ASCII patterns up to 16B.
        out = run_m8("""
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def check_sw(s):
                return (
                    s.startswith("abcdefghi"),
                    s.startswith("0123456789abcdef"),
                )

            def check_ew(s):
                return (
                    s.endswith("abcdefghi"),
                    s.endswith("0123456789abcdef"),
                )

            samples = [
                ("", (False, False), (False, False)),
                ("short", (False, False), (False, False)),
                ("abcdefghi", (True, False), (True, False)),
                ("abcdefghi_tail", (True, False), (False, False)),
                ("head_abcdefghi", (False, False), (True, False)),
                ("0123456789abcdef", (False, True), (False, True)),
                ("0123456789abcdef_x", (False, True), (False, False)),
                ("x_0123456789abcdef", (False, False), (False, True)),
                ("0123456789abcdeX", (False, False), (False, False)),
                ("X123456789abcdef", (False, False), (False, False)),
                ("café_0123456789abcdef", (False, False), (False, True)),
            ]
            for _ in range(40):
                for s, wsw, wew in samples:
                    assert check_sw(s) == wsw, f"sw({s!r}) != {wsw}"
                    assert check_ew(s) == wew, f"ew({s!r}) != {wew}"
            assert capi.jit_unit(check_sw.__code__)["published"]
            assert capi.jit_unit(check_ew.__code__)["published"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_declarative_ascii_choices_and_isinstance_edges(self):
        # Verify declarative GetItem.Ascii + AddElement.Append and unified
        # isinstance (both Bound2 and BuiltinFast) in Method JIT.
        out = run_m8("""
            import abc
            import builtins
            import math
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def choices_floor(pop, rs):
                m = len(pop)
                return [pop[math.floor(r * m)] for r in rs]

            def choices_int(pop, rs):
                m = len(pop)
                return [pop[int(r * m)] for r in rs]

            def index_one(s, i):
                return s[i]

            pop = "abcdefghijklmnopqrstuvwxyz"
            rs = [(i * 0.037) % 1.0 for i in range(40)]
            for _ in range(30):
                a = choices_floor(pop, rs)
                b = choices_int(pop, rs)
                assert a == b and len(a) == 40
                assert index_one(pop, -1) == "z"
                assert index_one(pop, -26) == "a"
                assert index_one("caf\\xe9", -1) == "\\xe9"
                assert index_one("a\\u2603z", -2) == "\\u2603"
                assert index_one("a\\U0001f600z", -2) == "\\U0001f600"

            for s, bad_i in ((pop, 26), (pop, -27), ("", 0), ("", -1),
                             ("caf\\xe9", 4), ("caf\\xe9", -5)):
                try:
                    index_one(s, bad_i)
                    assert False
                except IndexError:
                    pass

            assert capi.jit_unit(choices_floor.__code__)["published"]
            assert capi.jit_unit(choices_int.__code__)["published"]

            class Base: pass
            class Sub(Base): pass
            class Other: pass
            class Mixin: pass
            class Combined(Base, Mixin): pass
            class Proxy:
                @property
                def __class__(self):
                    return Base
            class MyABC(metaclass=abc.ABCMeta): pass
            class Virtual: pass
            MyABC.register(Virtual)
            class OddMeta(type):
                def __instancecheck__(cls, inst):
                    return inst == "magic"
            class Odd(metaclass=OddMeta): pass

            D0 = type("D0", (), {})
            cur = D0
            for k in range(1, 12):
                cur = type(f"D{k}", (cur,), {})
            Deep = cur

            def check_direct(x, cls):
                return isinstance(x, cls)

            def check_builtin_fast(x, cls, fn):
                return fn(x, cls)

            def check_const_int(x):
                return isinstance(x, int)

            def check_const_bool(x):
                return isinstance(x, bool)

            def check_const_base(x):
                return isinstance(x, Base)

            cases = [
                (1, int, True), (True, int, True), (1, bool, False),
                (False, bool, True), (1.5, float, True), (None, type(None), True),
                ("a", str, True), ([], list, True), ({}, dict, True),
                (Sub(), Base, True), (Other(), Base, False),
                (Combined(), Mixin, True), (Combined(), Base, True),
                (Deep(), D0, True), (Proxy(), Base, True),
                (Virtual(), MyABC, True), ("magic", Odd, True),
                ("nope", Odd, False), (1, (int, str), True), (1.5, (int, str), False),
            ]
            for _ in range(30):
                for x, cls, want in cases:
                    assert check_direct(x, cls) is want, (x, cls)
                    assert check_builtin_fast(x, cls, isinstance) is want, (x, cls)
                assert check_const_int(7) is True
                assert check_const_int(True) is True
                assert check_const_int(1.5) is False
                assert check_const_bool(True) is True
                assert check_const_bool(1) is False
                assert check_const_base(Sub()) is True
                assert check_const_base(Proxy()) is True
                assert check_const_base(Other()) is False

            # __bases__ mutation after compilation
            class DynSub(Base): pass
            for _ in range(30):
                assert check_const_base(DynSub()) is True
            DynSub.__bases__ = (Other,)
            assert check_const_base(DynSub()) is False

            # builtins.isinstance monkeypatch
            orig = builtins.isinstance
            try:
                builtins.isinstance = lambda obj, cls: "patched"
                assert check_const_int(1) == "patched"
            finally:
                builtins.isinstance = orig
            assert check_const_int(1) is True

            assert capi.jit_unit(check_direct.__code__)["published"]
            assert capi.jit_unit(check_builtin_fast.__code__)["published"]
            assert capi.jit_unit(check_const_base.__code__)["published"]
            print("OK")
        """, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_unified_isinstance_builtin_fast_primitives_and_list_append(self):
        # Verify unified isinstance (including Call.BuiltinFast with inline
        # int/float primitives, bool, None, constant tuples, and runtime
        # 2-tuples) and unified list.append (both Call.BoundMethod2 and bound
        # PyCFunction Call.BuiltinFast using obj.ListPlaceItem).
        code = textwrap.dedent("""
            import sys
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def check_alias_primitives(fn):
                assert fn(42, int) is True
                assert fn(True, int) is True
                assert fn(3.14, float) is True
                assert fn(None, type(None)) is True
                assert fn(42, float) is False
                assert fn(3.14, int) is False
                assert fn(42, (int, float)) is True
                assert fn(3.14, (int, float)) is True
                assert fn("x", (int, float)) is False

            def check_alias_dyn(x, cls, fn):
                return fn(x, cls)

            def check_alias_pair(x, t0, t1, fn):
                return fn(x, (t0, t1))

            def append_method(xs, v):
                xs.append(v)

            def append_bound(ap, v):
                ap(v)

            class CustomList:
                def __init__(self):
                    self.items = []
                def append(self, v):
                    self.items.append(v)

            for _ in range(40):
                check_alias_primitives(isinstance)
                assert check_alias_dyn(42, int, isinstance) is True
                assert check_alias_dyn(True, int, isinstance) is True
                assert check_alias_dyn(3.14, float, isinstance) is True
                assert check_alias_dyn(None, type(None), isinstance) is True
                assert check_alias_dyn(42, str, isinstance) is False
                assert check_alias_pair(42, int, str, isinstance) is True
                assert check_alias_pair(3.14, int, float, isinstance) is True
                assert check_alias_pair(None, int, float, isinstance) is False

            # Unified list.append: growth, refcounts, and non-list fallback
            sentinel = object()
            rc0 = sys.getrefcount(sentinel)
            xs = []
            ap = xs.append
            for i in range(60):
                append_method(xs, sentinel)
                append_bound(ap, sentinel)
            assert len(xs) == 120
            assert sys.getrefcount(sentinel) == rc0 + 120
            xs.clear()
            assert sys.getrefcount(sentinel) == rc0

            assert capi.jit_unit(check_alias_primitives.__code__)["published"]
            assert capi.jit_unit(check_alias_dyn.__code__)["published"]
            assert capi.jit_unit(check_alias_pair.__code__)["published"]
            assert capi.jit_unit(append_method.__code__)["published"]
            assert capi.jit_unit(append_bound.__code__)["published"]

            c = CustomList()
            append_method(c, 99)
            append_bound(c.append, 100)
            assert c.items == [99, 100]
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        # Verify both list.append shapes emit obj.ListEnsureRoom + obj.ListPlaceItem
        # (append_method expanded directly from .rop Call.BoundMethod2.append,
        # append_bound via shared _PyJitIntrinsic_EmitListAppend).
        for fn_name in ("append_method", "append_bound"):
            marker = f"[method-jit] {fn_name} "
            idx = err.find(marker)
            self.assertNotEqual(idx, -1, f"missing IR dump for {fn_name}")
            next_idx = err.find("[method-jit] ", idx + len(marker))
            section = err[idx:next_idx] if next_idx != -1 else err[idx:]
            self.assertIn("obj.ListEnsureRoom", section,
                          f"expected obj.ListEnsureRoom in {fn_name}:\n{section}")
            self.assertIn("obj.ListPlaceItem", section,
                          f"expected obj.ListPlaceItem in {fn_name}:\n{section}")
            if fn_name == "append_method":
                self.assertNotIn("call.BoundMethod2", section,
                                 f"expected .rop bind expansion without call.BoundMethod2:\n{section}")
        # Verify Call.BuiltinFast isinstance handles inline int/float inline
        marker = "[method-jit] check_alias_dyn "
        idx = err.find(marker)
        self.assertNotEqual(idx, -1)
        next_idx = err.find("[method-jit] ", idx + len(marker))
        section = err[idx:next_idx] if next_idx != -1 else err[idx:]
        self.assertIn("val.BothInlineInt", section)
        self.assertIn("val.BothInlineFloat", section)
        self.assertIn("Type.primary_supers", section)

    def test_rop_bound_list_append_and_deque_cold_growth_edges(self):
        # Verify Method-JIT .rop Call.BoundMethod2.append expansion and
        # trace.ColdCallIfFalse deque block growth across capacity doublings,
        # 64-item block crossings, subclasses, bounded deques, and refcounts.
        code = textwrap.dedent("""
            import collections, sys
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            class SubList(list):
                def __init__(self):
                    super().__init__()
                    self.calls = 0
                def append(self, x):
                    self.calls += 1
                    super().append(x)

            def listcomp_grow(n, item):
                return [item if i % 7 == 0 else i for i in range(n)]

            def list_method_grow(xs, n, item):
                for i in range(n):
                    xs.append(item if i % 7 == 0 else i)
                return xs

            def deque_grow(d, n, item):
                ap = d.append
                for i in range(n):
                    ap(item if i % 7 == 0 else i)
                return d

            sentinel = object()
            rc0 = sys.getrefcount(sentinel)
            for _ in range(30):
                lc = listcomp_grow(200, sentinel)
                lm = list_method_grow([], 200, sentinel)
                dq = deque_grow(collections.deque(), 260, sentinel)
                assert lc == lm
                assert list(dq)[:200] == lm
                assert len(dq) == 260
            lc = lm = dq = None
            assert sys.getrefcount(sentinel) == rc0

            assert capi.jit_unit(listcomp_grow.__code__)["published"]
            assert capi.jit_unit(list_method_grow.__code__)["published"]
            assert capi.jit_unit(deque_grow.__code__)["published"]

            # Subclass & bounded deque fallback safety after compilation
            sl = list_method_grow(SubList(), 50, sentinel)
            assert sl.calls == 50 and len(sl) == 50
            sl.clear()
            bd = deque_grow(collections.deque(maxlen=12), 100, sentinel)
            assert len(bd) == 12 and bd[-1] == 99
            bd.clear()
            assert sys.getrefcount(sentinel) == rc0
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        for fn_name, expected_op in (
            ("listcomp_grow", "obj.ListEnsureRoom"),
            ("list_method_grow", "obj.ListEnsureRoom"),
            ("deque_grow", "trace.ColdCallIfFalse"),
        ):
            marker = f"[method-jit] {fn_name} "
            idx = err.find(marker)
            self.assertNotEqual(idx, -1, f"missing IR dump for {fn_name}")
            next_idx = err.find("[method-jit] ", idx + len(marker))
            section = err[idx:next_idx] if next_idx != -1 else err[idx:]
            self.assertIn(expected_op, section,
                          f"expected {expected_op} in {fn_name}:\n{section}")

    def test_rop_bound_templates_builtins_and_math(self):
        # Verify JIT-M expands _PyJit_BoundTemplates[] directly from .rop
        # for Call.Bound1 (abs, math.sqrt/fabs/floor/ceil) and Call.Bound2[_TT]
        # (min, max) with zero call.Bound* calls on the fast path, while
        # preserving refusal fallbacks and binding-identity guards.
        code = textwrap.dedent("""
            import math
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            from math import sqrt, fabs, floor, ceil

            def jit_abs(x):
                return abs(x)

            def jit_min(a, b):
                return min(a, b)

            def jit_max(a, b):
                return max(a, b)

            def jit_sqrt(x):
                return sqrt(x)

            def jit_fabs(x):
                return fabs(x)

            def jit_floor(x):
                return floor(x)

            def jit_ceil(x):
                return ceil(x)

            # Warm up and verify fast paths (int + float)
            for i in range(40):
                assert jit_abs(-i - 1) == i + 1
                assert jit_abs(-1.5 - i) == 1.5 + i
                assert jit_min(i, 20) == (i if i < 20 else 20)
                assert jit_min(float(i), 20.5) == (float(i) if i < 20.5 else 20.5)
                assert jit_max(i, 20) == (20 if i < 20 else i)
                assert jit_max(float(i), 20.5) == (20.5 if i < 20.5 else float(i))
                assert jit_sqrt(float(i * i)) == float(i)
                assert jit_fabs(-0.5 - i) == 0.5 + i
                assert jit_floor(i + 0.75) == i
                assert jit_floor(-i - 0.25) == -i - 1
                assert jit_floor(i) == i
                assert jit_ceil(i + 0.25) == i + 1
                assert jit_ceil(-i - 0.75) == -i
                assert jit_ceil(i) == i

            for fn in (jit_abs, jit_min, jit_max, jit_sqrt, jit_fabs,
                       jit_floor, jit_ceil):
                assert capi.jit_unit(fn.__code__)["published"], fn.__name__

            # Refusal / fallback edge cases after compilation
            assert jit_abs(-(1 << 50)) == (1 << 50)
            assert jit_min(3, 2.5) == 2.5
            assert jit_max(2.5, 3) == 3

            class Custom:
                def __abs__(self): return 42
                def __floor__(self): return -7
                def __ceil__(self): return 8

            c = Custom()
            assert jit_abs(c) == 42
            assert jit_floor(c) == -7
            assert jit_ceil(c) == 8

            for bad_fn, bad_arg, exc in (
                (jit_sqrt, -1.0, ValueError),
                (jit_floor, float("nan"), ValueError),
                (jit_ceil, float("inf"), OverflowError),
            ):
                try:
                    bad_fn(bad_arg)
                except exc:
                    pass
                else:
                    raise AssertionError(f"{bad_fn.__name__}({bad_arg}) did not raise")

            # Soundness of binding identity guard: rebinding global must miss cleanly
            saved_floor = floor
            floor = lambda x: 999
            try:
                assert jit_floor(1.5) == 999
            finally:
                floor = saved_floor
            assert jit_floor(1.5) == 1
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        for fn_name, expected_ops, forbidden_op in (
            ("jit_abs", ("arith.AbsChecked", "arith.AbsDouble"), "call.Bound1"),
            ("jit_min", ("arith.MinScaled", "arith.MinDoubles"), "call.Bound2"),
            ("jit_max", ("arith.MaxScaled", "arith.MaxDoubles"), "call.Bound2"),
            ("jit_sqrt", ("arith.SqrtDouble",), "call.Bound1"),
            ("jit_fabs", ("arith.AbsDouble",), "call.Bound1"),
            ("jit_floor", ("math.FloorDouble",), "call.Bound1"),
            ("jit_ceil", ("math.CeilDouble",), "call.Bound1"),
        ):
            marker = f"[method-jit] {fn_name} "
            idx = err.find(marker)
            self.assertNotEqual(idx, -1, f"missing IR dump for {fn_name}")
            next_idx = err.find("[method-jit] ", idx + len(marker))
            section = err[idx:next_idx] if next_idx != -1 else err[idx:]
            for op in expected_ops:
                self.assertIn(op, section,
                              f"expected {op} in {fn_name}:\n{section}")
            self.assertNotIn(forbidden_op, section,
                             f"unexpected {forbidden_op} in {fn_name}:\n{section}")

    def test_rop_bound_len_and_unified_str_affix(self):
        # Verify JIT-M expands Call.Bound1(len) from Python/bltinmodule.rop
        # with zero C calls for list/str/dict/tuple/set (no call.Bound1, no
        # val.SizeInline), and that unified str.startswith/endswith preserves
        # constant-pattern immediate folding + short-string False + dynamic
        # 1-char compares and fallback paths.
        code = textwrap.dedent("""
            import _testinternalcapi as capi
            capi.set_jit_warmup(16)

            def jit_len(x):
                return len(x)

            def jit_sw_http(s):
                return s.startswith("http")

            def jit_sw_1(s):
                return s.startswith("/")

            def jit_sw_empty(s):
                return s.startswith("")

            def jit_ew_py(s):
                return s.endswith(".py")

            def jit_sw_dyn(s, p):
                return s.startswith(p)

            def jit_ew_dyn(s, p):
                return s.endswith(p)

            class CustomLen:
                def __len__(self): return 77

            class SubList(list):
                def __len__(self): return 99

            class SubStr(str):
                pass

            for i in range(40):
                assert jit_len([1, 2, 3]) == 3
                assert jit_len("hello") == 5
                assert jit_len({"a": 1, "b": 2}) == 2
                assert jit_len((1, 2, 3, 4)) == 4
                assert jit_len({10, 20}) == 2
                assert jit_sw_http("http://example") is True
                assert jit_sw_http("https://x") is True
                assert jit_sw_http("ftp://x") is False
                assert jit_sw_http("ht") is False
                assert jit_sw_http("") is False
                assert jit_sw_1("/abc") is True
                assert jit_sw_1("abc") is False
                assert jit_sw_1("") is False
                assert jit_sw_empty("abc") is True
                assert jit_sw_empty("") is True
                assert jit_ew_py("mod.py") is True
                assert jit_ew_py("mod.c") is False
                assert jit_ew_py("py") is False
                assert jit_ew_py("") is False
                assert jit_sw_dyn("abc", "a") is True
                assert jit_sw_dyn("abc", "z") is False
                assert jit_sw_dyn("", "a") is False
                assert jit_ew_dyn("abc", "c") is True
                assert jit_ew_dyn("abc", "z") is False
                assert jit_ew_dyn("", "c") is False

            for fn in (jit_len, jit_sw_http, jit_sw_1, jit_sw_empty,
                       jit_ew_py, jit_sw_dyn, jit_ew_dyn):
                assert capi.jit_unit(fn.__code__)["published"], fn.__name__

            # Fallbacks after compilation
            assert jit_len(frozenset((1, 2, 3))) == 3
            assert jit_len(b"abcdef") == 6
            assert jit_len(CustomLen()) == 77
            assert jit_len(SubList([1, 2])) == 99
            try:
                jit_len(42)
            except TypeError:
                pass
            else:
                raise AssertionError("len(42) did not raise TypeError")

            assert jit_sw_http("http\\xe9") is True
            assert jit_sw_dyn("hello", "he") is True
            assert jit_sw_dyn("hello", ("xx", "he")) is True
            assert jit_sw_dyn("héllo", "hé") is True
            assert jit_ew_dyn("hellö", "lö") is True
            assert jit_sw_http(SubStr("http_sub")) is True

            # Rebinding len global must miss cleanly
            saved_len = len
            len = lambda x: 555
            try:
                assert jit_len([1, 2, 3]) == 555
            finally:
                len = saved_len
            assert jit_len([1, 2, 3]) == 3
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        marker = "[method-jit] jit_len "
        idx = err.find(marker)
        self.assertNotEqual(idx, -1, "missing IR dump for jit_len")
        next_idx = err.find("[method-jit] ", idx + len(marker))
        section = err[idx:next_idx] if next_idx != -1 else err[idx:]
        for op in ("List.size", "Unicode.length", "Dict.used",
                   "Tuple.size", "Set.used", "val.FromInlineInt"):
            self.assertIn(op, section, f"expected {op} in jit_len:\n{section}")
        self.assertNotIn("call.Bound1", section)
        self.assertNotIn("val.SizeInline", section)
        # Constant-prefix startswith("http") must fold to immediate mem.Load32
        sw_marker = "[method-jit] jit_sw_http "
        sidx = err.find(sw_marker)
        self.assertNotEqual(sidx, -1, "missing IR dump for jit_sw_http")
        snext = err.find("[method-jit] ", sidx + len(sw_marker))
        ssec = err[sidx:snext] if snext != -1 else err[sidx:]
        self.assertIn("mem.Load32", ssec)
        self.assertIn("Unicode.length", ssec)

    def test_buffer_protocol_1d_2d_indexing(self):
        """Generic C Buffer Protocol 1D/2D scalar indexing in JIT-M:
        memoryview (1D & 2D across d/q/i/B, strided, readonly, released, NaN,
        overflow, negative, OOB), bytearray, bytes, and array.array (including
        subclass __setitem__/__getitem__ overrides)."""
        code = textwrap.dedent("""
            import array, math

            # 1. memoryview 2D float64 store & load (fused Build.Tuple + SetItem)
            def mv2_store(mv, n):
                for i in range(n):
                    v = float(i)
                    mv[i, 0] = v
                    mv[i, 1] = v + 1.5
                    mv[i, 2] = i * 2  # int stored into 'd' memoryview

            def mv2_load(mv, n):
                s = 0.0
                for i in range(n):
                    s += mv[i, 0] + mv[i, 1] + mv[i, 2]
                return s

            raw_d = array.array("d", [0.0] * (300 * 3))
            mv_d2 = memoryview(raw_d).cast("B").cast("d", shape=[300, 3])
            for _ in range(4):
                mv2_store(mv_d2, 300)
                tot = mv2_load(mv_d2, 300)
            expected = sum(i + (i + 1.5) + (i * 2) for i in range(300))
            assert tot == expected, (tot, expected)

            # Non-contiguous strided 2D slice of memoryview
            mv_strided = mv_d2[::2]
            mv2_store(mv_strided, 150)
            assert mv_strided[10, 1] == 11.5
            assert mv_d2[20, 1] == 11.5

            # 2. memoryview 2D int64 ('q'), int32 ('i'), uint8 ('B')
            for fmt, lo, hi in (("q", -100, 100), ("i", -50, 50), ("B", 0, 200)):
                buf = array.array(fmt, [0] * (200 * 2))
                mv = memoryview(buf).cast("B").cast(fmt, shape=[200, 2])
                def fill_int(m, n, base):
                    for i in range(n):
                        m[i, 0] = base + (i % 20)
                        m[i, 1] = base + (i % 10)
                def sum_int(m, n):
                    s = 0
                    for i in range(n):
                        s += m[i, 0] + m[i, 1]
                    return s
                for _ in range(3):
                    fill_int(mv, 200, lo)
                    s = sum_int(mv, 200)
                assert s == sum((lo + (i % 20)) + (lo + (i % 10)) for i in range(200))

            # 3. memoryview edge cases: NaN, >51-bit int64, negative idx, OOB, readonly, released, overflow
            def mv1_store(m, idx, val):
                m[idx] = val
            def mv1_load(m, idx):
                return m[idx]

            arr_d1 = array.array("d", [0.0] * 10)
            mv_d1 = memoryview(arr_d1)
            for i in range(300):
                mv1_store(mv_d1, i % 10, float(i))
                assert mv1_load(mv_d1, i % 10) == float(i)
            mv1_store(mv_d1, -1, float("nan"))
            assert math.isnan(mv1_load(mv_d1, -1))
            try:
                mv1_store(mv_d1, 10, 1.0)
                raise AssertionError("expected IndexError")
            except IndexError:
                pass
            try:
                mv1_store(mv_d1, 0, "bad")
                raise AssertionError("expected TypeError")
            except TypeError:
                pass

            arr_q1 = array.array("q", [0] * 4)
            mv_q1 = memoryview(arr_q1)
            for i in range(300):
                mv1_store(mv_q1, i & 3, i)
                assert mv1_load(mv_q1, i & 3) == i
            big = (1 << 55) + 7
            mv1_store(mv_q1, 0, big)
            assert mv1_load(mv_q1, 0) == big

            # Read-only memoryview must raise TypeError on store
            mv_ro = memoryview(b"abcdef")
            for _ in range(300):
                assert mv1_load(mv_ro, 2) == ord("c")
            try:
                mv1_store(mv_ro, 0, 65)
                raise AssertionError("expected TypeError")
            except TypeError:
                pass

            # Released memoryview must raise ValueError
            mv_rel = memoryview(bytearray(4))
            for _ in range(300):
                mv1_store(mv_rel, 0, 1)
                assert mv1_load(mv_rel, 0) == 1
            mv_rel.release()
            try:
                mv1_load(mv_rel, 0)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass
            try:
                mv1_store(mv_rel, 0, 2)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass

            # 4. bytearray & bytes 1D store/load + edge cases + subclass override
            def ba_fill(b, n):
                for i in range(n):
                    b[i] = i & 255
            def ba_sum(b, n):
                s = 0
                for i in range(n):
                    s += b[i]
                return s
            ba = bytearray(400)
            for _ in range(3):
                ba_fill(ba, 400)
                assert ba_sum(ba, 400) == sum(i & 255 for i in range(400))
            bs = bytes(ba)
            for _ in range(3):
                assert ba_sum(bs, 400) == sum(i & 255 for i in range(400))

            def ba_one_store(b, i, v):
                b[i] = v
            for i in range(300):
                ba_one_store(ba, i & 255, i & 255)
            ba_one_store(ba, -1, 99)
            assert ba[-1] == 99
            try:
                ba_one_store(ba, 0, 256)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass
            try:
                ba_one_store(ba, 0, -1)
                raise AssertionError("expected ValueError")
            except ValueError:
                pass

            class SubBA(bytearray):
                def __init__(self, n):
                    super().__init__(n)
                    self.writes = 0
                def __setitem__(self, k, v):
                    self.writes += 1
                    super().__setitem__(k, v)
            sba = SubBA(10)
            ba_one_store(sba, 0, 42)
            assert sba.writes == 1 and sba[0] == 42

            # 5. array.array 1D store/load across d/f/q/i/B + subclass override
            def arr_fill(a, n):
                for i in range(n):
                    a[i] = float(i)
            def arr_sum(a, n):
                s = 0.0
                for i in range(n):
                    s += a[i]
                return s
            ad = array.array("d", [0.0] * 400)
            for _ in range(3):
                arr_fill(ad, 400)
                assert arr_sum(ad, 400) == 400 * 399 / 2.0

            class SubArr(array.array):
                def __new__(cls, tc, init):
                    return super().__new__(cls, tc, init)
                def __setitem__(self, k, v):
                    super().__setitem__(k, v + 100.0)
            sa = SubArr("d", [0.0] * 10)
            arr_fill(sa, 10)
            assert sa[3] == 103.0

            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir",
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        # Verify mv2_store lowered fused 2D memoryview store inline (mem.Store64, no AllocTuple)
        m_marker = "[method-jit] mv2_store "
        idx = err.find(m_marker)
        self.assertNotEqual(idx, -1, "missing IR dump for mv2_store")
        next_idx = err.find("[method-jit] ", idx + len(m_marker))
        sec = err[idx:next_idx] if next_idx != -1 else err[idx:]
        self.assertIn("mem.Store64", sec)
        self.assertNotIn("obj.AllocTuple", sec)
        # Verify ba_fill lowered bytearray store inline (mem.Store8)
        b_marker = "[method-jit] ba_fill "
        bidx = err.find(b_marker)
        self.assertNotEqual(bidx, -1, "missing IR dump for ba_fill")
        bnext = err.find("[method-jit] ", bidx + len(b_marker))
        bsec = err[bidx:bnext] if bnext != -1 else err[bidx:]
        self.assertIn("mem.Store8", bsec)

    def test_neon22_buffer_soundness_and_super_class_receiver(self):
        """Regression tests for Neon #22 soundness fixes and super() class-receiver
        fast path:
        1. P0: ctypes 2D array ((c_double * 4) * 4)()[1, 2] = 3.5 MUST raise
           TypeError (not silently mutate memory via direct buffer store).
        2. P1: memoryview format/itemsize edge cases (multi-char / endian
           formats, all table-driven scalar formats) and reentrant __del__
           between buffer stores.
        3. super().__new__(cls, s) class-receiver fast path and unbound
           super(Sub, Sub).method."""
        code = textwrap.dedent("""
            import array, ctypes, struct

            # 1. P0: ctypes 2D array must raise TypeError, never silently mutate
            def store_fused_2d(a, i, j, v):
                a[i, j] = v

            def store_key_2d(a, k, v):
                a[k] = v

            # Warm with valid 2D memoryview first, then pass ctypes 2D array
            mv_warm = memoryview(bytearray(4 * 4 * 8)).cast("d", shape=(4, 4))
            for _ in range(400):
                store_fused_2d(mv_warm, 1, 2, 3.5)
                store_key_2d(mv_warm, (1, 2), 3.5)

            ct_arr = ((ctypes.c_double * 4) * 4)()
            for _ in range(400):
                try:
                    store_fused_2d(ct_arr, 1, 2, 3.5)
                    raise AssertionError("ctypes 2D fused store should raise TypeError")
                except TypeError:
                    pass
                try:
                    store_key_2d(ct_arr, (1, 2), 3.5)
                    raise AssertionError("ctypes 2D key store should raise TypeError")
                except TypeError:
                    pass
            assert ct_arr[1][2] == 0.0, f"silent corruption: {ct_arr[1][2]}"

            # Also test hot function warmed ONLY on ctypes 2D array
            def store_ctypes_only(a, i, j, v):
                a[i, j] = v

            for _ in range(400):
                try:
                    store_ctypes_only(ct_arr, 1, 2, 7.25)
                    raise AssertionError("ctypes-only store should raise TypeError")
                except TypeError:
                    pass
            assert ct_arr[1][2] == 0.0

            # bytearray subclass overriding __getitem__/__setitem__ must NOT bypass
            class TrackedBA(bytearray):
                def __init__(self, n):
                    super().__init__(n)
                    self.gets = 0
                    self.sets = 0
                def __getitem__(self, idx):
                    self.gets += 1
                    return super().__getitem__(idx)
                def __setitem__(self, idx, val):
                    self.sets += 1
                    super().__setitem__(idx, val)

            def ba_rw(b, idx, v):
                b[idx] = v
                return b[idx]

            plain_ba = bytearray(16)
            for _ in range(400):
                assert ba_rw(plain_ba, 3, 77) == 77
            tba = TrackedBA(16)
            for i in range(50):
                assert ba_rw(tba, 3, i) == i
            assert tba.gets == 50 and tba.sets == 50

            # 2. P1: table-driven BufScalarFmtDesc formats + non-native format fallback
            def mv1_rw(m, i, v):
                m[i] = v
                return m[i]

            def mv2_rw(m, i, j, v):
                m[i, j] = v
                return m[i, j]

            for fmt, val in [
                ("d", 3.25), ("f", 1.5), ("q", -123456789012), ("Q", 123456789012),
                ("i", -42), ("I", 42), ("l", -99), ("L", 99),
                ("h", -7), ("H", 7), ("b", -3), ("B", 200),
            ]:
                sz = struct.calcsize(fmt)
                m1 = memoryview(bytearray(sz * 8)).cast(fmt)
                m2 = memoryview(bytearray(sz * 16)).cast(fmt, shape=(4, 4))
                for _ in range(60):
                    assert mv1_rw(m1, 3, val) == val
                    assert mv2_rw(m2, 2, 1, val) == val

            # Non-native / multi-char format falls back cleanly without crash
            import _testbuffer
            nd_be = _testbuffer.ndarray([1.0, 2.0, 3.0, 4.0], shape=[2, 2],
                                        format="@d", flags=_testbuffer.ND_WRITABLE)
            mv_at = memoryview(nd_be)
            for _ in range(200):
                assert mv2_rw(mv_at, 1, 0, 9.5) == 9.5

            # Reentrant __del__ between adjacent 2D buffer stores
            events = []
            extra_buf = bytearray(32)
            class ProbeDel:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    events.append(self.tag)
                    extra_buf.append(1)

            def loop_with_del(m, n):
                holder = None
                for i in range(n):
                    m[i % 4, 0] = float(i)
                    holder = ProbeDel(i)
                    m[i % 4, 1] = float(i + 1)
                return holder

            m_del = memoryview(bytearray(4 * 4 * 8)).cast("d", shape=(4, 4))
            for _ in range(5):
                events.clear()
                h = loop_with_del(m_del, 100)
                del h
                assert len(events) == 100
            assert m_del[3, 0] == 99.0 and m_del[3, 1] == 100.0

            # 3. super().__new__(cls, s) class-receiver fast path + unbound super
            class MarkupLike(str):
                def __new__(cls, s):
                    return super().__new__(cls, s)

            class MarkupSub(MarkupLike):
                pass

            def make_markups(n):
                out = None
                for i in range(n):
                    out = MarkupLike("hello")
                return out

            for _ in range(20):
                m = make_markups(50)
                assert type(m) is MarkupLike and m == "hello"
            ms = MarkupSub("world")
            assert type(ms) is MarkupSub and ms == "world"

            class BaseM:
                def f(self, x):
                    return (self, x + 1)
                @classmethod
                def cm(cls, x):
                    return (cls.__name__, x + 2)

            class SubM(BaseM):
                @classmethod
                def call_cm(cls, x):
                    return super().cm(x)
                @classmethod
                def call_unbound(cls, inst, x):
                    return super().f(inst, x)

            inst = SubM()
            for _ in range(400):
                assert SubM.call_cm(10) == ("SubM", 12)
                assert SubM.call_unbound(inst, 10) == (inst, 11)

            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")

    def test_iter22a_dict_empty_insert_set_fastpaths_and_try_elision(self):
        code = textwrap.dedent("""
            import gc
            import sys
            import _testinternalcapi as capi

            # 1. Empty-slot dict[k] = v and {k: v for ...} across u8 -> u16 resizes,
            #    GC-tracked values, int51 keys, overwrites, and dummy slots.
            def build_str_dict(keys):
                d = {}
                for k in keys:
                    d[k] = []
                return d

            def build_str_dict_comp(keys):
                return {k: [k] for k in keys}

            def build_int_dict(n):
                d = {}
                for i in range(n):
                    d[i] = i * 2
                for i in range(0, n, 3):
                    d[i] = i * 3
                return d

            keys = [f"k_{i}" for i in range(600)]
            for _ in range(40):
                d1 = build_str_dict(keys)
                assert len(d1) == 600 and d1["k_0"] == [] and d1["k_599"] == []
                assert gc.is_tracked(d1)
                d2 = build_str_dict_comp(keys)
                assert len(d2) == 600 and d2["k_42"] == ["k_42"]
                d3 = build_int_dict(600)
                assert len(d3) == 600 and d3[0] == 0 and d3[1] == 2 and d3[3] == 9

            # Cycle GC soundness on empty-slot inserted dict
            d_cyc = build_str_dict(["self"])
            d_cyc["self"].append(d_cyc)
            del d_cyc
            gc.collect()

            # Dict subclass and dummy slots must preserve semantics
            class SubDict(dict):
                def __init__(self):
                    super().__init__()
                    self.sets = 0
                def __setitem__(self, k, v):
                    self.sets += 1
                    super().__setitem__(k, v)

            def store_one(d, k, v):
                d[k] = v

            plain = {"a": 1}
            for _ in range(150):
                store_one(plain, "b", 2)
                del plain["b"]
            sd = SubDict()
            store_one(sd, "x", 9)
            assert sd["x"] == 9 and sd.sets == 1

            # 2. set() empty alloc, set.add, {x for ...}, and k in set (str & int51)
            def set_ops_str(items):
                s = set()
                for x in items:
                    s.add(x)
                for x in items:
                    s.add(x)
                hits = 0
                for x in items:
                    if x in s:
                        hits += 1
                misses = 0
                for x in ("__nope_0__", "__nope_1__", "__nope_2__"):
                    if x in s:
                        misses += 1
                return len(s), hits, misses

            def set_ops_int(n):
                s = {i for i in range(n)}
                for i in range(n):
                    s.add(i + n)
                hits = 0
                for i in range(2 * n):
                    if i in s:
                        hits += 1
                return len(s), hits

            for _ in range(40):
                assert set_ops_str(keys) == (600, 600, 0)
                assert set_ops_int(300) == (600, 600)

            # 1-char ASCII bitmap invalidation on set.add
            def add_and_check_ascii(s, ch):
                s.add(ch)
                return ch in s

            s_ascii = {"a", "c"}
            for _ in range(120):
                assert add_and_check_ascii(s_ascii, "a")
            assert add_and_check_ascii(s_ascii, "z")
            assert "z" in s_ascii and "b" not in s_ascii

            # Unhashable key must raise TypeError
            try:
                add_and_check_ascii(s_ascii, [])
            except TypeError:
                pass
            else:
                raise AssertionError("expected TypeError for unhashable list")

            # 3. ExceptMatch.Match exact / subclass / tuple / invalid pattern
            class MyErr(ValueError):
                pass

            def match_exact(e):
                try:
                    raise e
                except KeyError:
                    return "key"
                except ValueError:
                    return "val"
                except (TypeError, IndexError):
                    return "tup"

            for _ in range(120):
                assert match_exact(KeyError("k")) == "key"
                assert match_exact(MyErr("m")) == "val"
                assert match_exact(IndexError("i")) == "tup"

            # 4. MJTryHandlerInfo exception elision + soundness guards
            def try_dict_get(d, k, default):
                try:
                    return d[k]
                except KeyError:
                    return default

            def try_list_get(lst, i):
                try:
                    return lst[i]
                except IndexError:
                    return None

            def try_tuple_get(tup, i):
                try:
                    return tup[i]
                except IndexError:
                    return None

            class Node:
                def __init__(self, doc):
                    self.document = doc

            class HookAttr:
                def __getattr__(self, name):
                    return f"hook:{name}"

            def try_attr_doc(x):
                try:
                    return x.document
                except AttributeError:
                    return None

            class MissingDict(dict):
                def __missing__(self, k):
                    return f"missing:{k}"

            base_d = {"a": 1, "b": 2}
            base_l = [10, 20, 30]
            base_t = (100, 200)
            node = Node(42)

            for _ in range(200):
                assert try_dict_get(base_d, "a", -1) == 1
                assert try_dict_get(base_d, "zzz", -1) == -1
                assert try_list_get(base_l, 1) == 20
                assert try_list_get(base_l, -1) == 30
                assert try_list_get(base_l, 5) is None
                assert try_list_get(base_l, -5) is None
                assert try_tuple_get(base_t, 0) == 100
                assert try_tuple_get(base_t, -1) == 200
                assert try_tuple_get(base_t, 5) is None
                assert try_attr_doc(node) == 42
                assert try_attr_doc(None) is None

            # __missing__ dict subclass and __getattr__ hook must NOT be elided
            assert try_dict_get(MissingDict(), "zzz", -1) == "missing:zzz"
            assert try_attr_doc(HookAttr()) == "hook:document"

            # sys.monitoring RAISE / EXCEPTION_HANDLED must still fire!
            mon_events = []
            tool_id = sys.monitoring.DEBUGGER_ID
            sys.monitoring.use_tool_id(tool_id, "iter22a_test")
            try:
                E = sys.monitoring.events
                sys.monitoring.register_callback(
                    tool_id, E.RAISE, lambda code, off, exc: mon_events.append(("R", type(exc).__name__)))
                sys.monitoring.register_callback(
                    tool_id, E.EXCEPTION_HANDLED, lambda code, off, exc: mon_events.append(("H", type(exc).__name__)))
                sys.monitoring.set_events(tool_id, E.RAISE | E.EXCEPTION_HANDLED)
                assert try_dict_get(base_d, "zzz", -1) == -1
                assert try_list_get(base_l, 5) is None
                assert try_attr_doc(None) is None
            finally:
                sys.monitoring.set_events(tool_id, 0)
                sys.monitoring.free_tool_id(tool_id)
            assert ("R", "KeyError") in mon_events and ("H", "KeyError") in mon_events
            assert ("R", "IndexError") in mon_events and ("H", "IndexError") in mon_events
            assert ("R", "AttributeError") in mon_events and ("H", "AttributeError") in mon_events

            # Shadowing KeyError global after JIT compilation must NOT wrongly catch!
            KeyError = ValueError
            try:
                try_dict_get(base_d, "zzz", -1)
            except BaseException as exc:
                assert type(exc).__name__ == "KeyError"
            else:
                raise AssertionError("shadowed KeyError should not catch builtin KeyError")

            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off",
            __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")

if __name__ == "__main__":
    unittest.main()
