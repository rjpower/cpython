"""Tests for Mode-1 builtin/loop inlining and PEA Phase 2 (instances & lists)."""

import gc
import signal
import sys
import textwrap
import unittest
import weakref
from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


def run_dump(code, *, dump="summary", jit="on", trace="off"):
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if jit == "on":
        env["PYTHON_JIT_WARMUP"] = "512"
    res = script_helper.assert_python_ok(
        "-X",
        f"method_dump={dump}",
        "-c",
        textwrap.dedent(code),
        **env,
    )
    return res.out.decode().strip(), res.err.decode()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMode1Builtins(unittest.TestCase):

    def test_mode1_builtins_inline_and_enable_tuple_pea(self):
        code = """
            def check_sw(s):
                if s.startswith("ab"):
                    return (1, len(s))
                return (0, 0)

            def check_ew(s):
                if s.endswith("yz"):
                    return (1, len(s))
                return (0, 0)

            def check_isi(x):
                if isinstance(x, int):
                    return (x + 1, x + 2)
                return (0, 0)

            def check_dget1(d, k):
                v = d.get(k)
                return (v, 1)

            def check_dget2(d, k):
                v = d.get(k, -1)
                return (v, 2)

            def do_append(lst, x):
                lst.append(x)
                return len(lst)

            def do_pop(lst):
                return lst.pop()

            def driver(s, d, lst, n):
                total = 0
                for i in range(n):
                    a, b = check_sw(s)
                    c, e = check_ew(s)
                    f, g = check_isi(i)
                    h, _ = check_dget1(d, "k")
                    j, _ = check_dget2(d, "missing")
                    n1 = do_append(lst, i)
                    p = do_pop(lst)
                    total += a + b + c + e + f + g + h + j + n1 + p
                return total

            d = {"k": 7}
            lst = []
            for _ in range(800):
                res = driver("ab_yz", d, lst, 4)
                assert res == sum(
                    1 + 5 + 1 + 5 + (i + 1) + (i + 2) + 7 + (-1) + 1 + i
                    for i in range(4)
                )
            assert lst == []
            print("OK")
            """
        out, err_inl = run_dump(code, dump="inline")
        self.assertEqual(out, "OK")
        for callee in (
            "check_sw",
            "check_ew",
            "check_isi",
            "check_dget1",
            "check_dget2",
            "do_append",
            "do_pop",
        ):
            self.assertTrue(
                any(callee in line and "owned=1" in line for line in err_inl.splitlines()),
                f"expected Mode-1 inline for {callee}:\n{err_inl}",
            )
        out2, err_sum = run_dump(code, dump="summary")
        self.assertEqual(out2, "OK")
        summary_lines = [l for l in err_sum.splitlines() if "driver " in l and "pea_tuples=" in l]
        self.assertTrue(
            any("pea_tuples=0" not in l for l in summary_lines),
            f"expected tuple PEA in driver:\n{summary_lines}",
        )

    def test_mode1_builtins_fallbacks_errors_and_refcounts(self):
        class CustomLen:
            def __len__(self):
                return 42

        class MyInt(int):
            pass

        class Collide:
            def __init__(self, v):
                self.v = v

            def __hash__(self):
                return 12345

            def __eq__(self, other):
                return isinstance(other, Collide) and self.v == other.v

        class Token:
            pass

        def h_sw(s, p):
            return s.startswith(p)

        def h_ew(s, p):
            return s.endswith(p)

        def h_len(x):
            return len(x)

        def h_isi(x, t):
            return isinstance(x, t)

        def h_dget(d, k, default):
            return d.get(k, default)

        def h_append(lst, v):
            lst.append(v)
            return len(lst)

        def h_pop(lst):
            return lst.pop()

        def caller_sw(s, p):
            return h_sw(s, p)

        def caller_ew(s, p):
            return h_ew(s, p)

        def caller_len(x):
            return h_len(x)

        def caller_isi(x, t):
            return h_isi(x, t)

        def caller_dget(d, k, default):
            return h_dget(d, k, default)

        def caller_mut(lst, v, do_pop_flag):
            n = h_append(lst, v)
            if do_pop_flag:
                return n, h_pop(lst)
            return n, None

        # Warm up all paths so callers compile with Mode-1 builtins
        d = {"a": 10, "b": 20}
        buf = []
        for i in range(3500):
            self.assertTrue(caller_sw("hello", "he"))
            self.assertFalse(caller_sw("hello", "xx"))
            self.assertTrue(caller_ew("hello", "lo"))
            self.assertFalse(caller_ew("hello", "xx"))
            self.assertEqual(caller_len("abc"), 3)
            self.assertTrue(caller_isi(i, int))
            self.assertEqual(caller_dget(d, "a", -1), 10)
            self.assertEqual(caller_dget(d, "z", -1), -1)
            n, popped = caller_mut(buf, i, True)
            self.assertEqual((n, popped), (1, i))

        # Non-ASCII unicode & tuple prefix/suffix fallbacks
        self.assertTrue(caller_sw("héllo", "hé"))
        self.assertTrue(caller_sw("hello", ("xx", "he")))
        self.assertTrue(caller_ew("hellö", "lö"))
        self.assertTrue(caller_ew("hello", ("xx", "lo")))

        # Custom __len__ fallback
        self.assertEqual(caller_len(CustomLen()), 42)
        self.assertEqual(caller_len((1, 2, 3, 4)), 4)

        # Subclass & tuple-of-types isinstance fallbacks
        self.assertTrue(caller_isi(MyInt(5), int))
        self.assertTrue(caller_isi("x", (int, str)))
        self.assertFalse(caller_isi(1.5, (int, str)))

        # Dict hash collision & unhashable key TypeError fallback
        c1, c2 = Collide(1), Collide(2)
        dc = {c1: "one", c2: "two"}
        self.assertEqual(caller_dget(dc, Collide(2), None), "two")
        self.assertIsNone(caller_dget(dc, Collide(3), None))
        with self.assertRaises(TypeError):
            caller_dget(d, [], None)

        # List growth + shrink (>32 elements) + empty pop IndexError + refcounts
        tok = Token()
        ref = weakref.ref(tok)
        rc0 = sys.getrefcount(tok)
        big = []
        for _ in range(60):
            caller_mut(big, tok, False)
        self.assertEqual(len(big), 60)
        for _ in range(60):
            self.assertIs(h_pop(big), tok)
        self.assertEqual(big, [])
        # Direct empty pop inside caller
        def caller_pop_only(lst):
            return h_pop(lst)

        tmp = [1]
        for _ in range(3500):
            tmp.append(1)
            self.assertEqual(caller_pop_only(tmp), 1)
        with self.assertRaises(IndexError):
            caller_pop_only([])

        self.assertEqual(sys.getrefcount(tok), rc0)
        del tok
        gc.collect()
        self.assertIsNone(ref())


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMode1SafeLeafLoops(unittest.TestCase):

    def test_skip_chars_leaf_loop_inlines_mode1(self):
        out, err = run_dump(
            """
            WS = frozenset(" \\t")

            def skip_chars(src, pos, chars):
                try:
                    while src[pos] in chars:
                        pos += 1
                except IndexError:
                    pass
                return pos

            def scan_tokens(src):
                pos = 0
                n = len(src)
                count = 0
                while pos < n:
                    pos = skip_chars(src, pos, WS)
                    if pos >= n:
                        break
                    count += 1
                    pos += 1
                return count

            sample = "  a\\t b   c\\t\\td  "
            for _ in range(800):
                assert scan_tokens(sample) == 4
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("skip_chars" in line and "owned=1" in line for line in err.splitlines()),
            f"expected Mode-1 inline for skip_chars:\n{err}",
        )

    def test_leaf_loop_edge_cases_and_exceptions(self):
        WS = frozenset(" \t")

        def skip_chars(src, pos, chars):
            try:
                while src[pos] in chars:
                    pos += 1
            except IndexError:
                pass
            return pos

        def find_next(src, pos, chars):
            p = skip_chars(src, pos, chars)
            return p

        def count_down(n, fail_at):
            total = 0
            while n > 0:
                if n == fail_at:
                    raise ValueError(total)
                total += n
                n -= 1
            return total

        def run_count(n, fail_at):
            return count_down(n, fail_at)

        for _ in range(2500):
            self.assertEqual(find_next("   abc", 0, WS), 3)
            self.assertEqual(find_next("   ", 0, WS), 3)
            self.assertEqual(run_count(10, -1), 55)

        # Non-ASCII and non-string set membership fallback
        self.assertEqual(find_next("  éx", 0, frozenset({" ", "é"})), 3)
        self.assertEqual(find_next([1, 1, 2], 0, {1}), 2)

        # Exception inside inlined leaf loop preserves callee frame in traceback
        try:
            run_count(10, 4)
            self.fail("expected ValueError")
        except ValueError as exc:
            self.assertEqual(exc.args, (10 + 9 + 8 + 7 + 6 + 5,))
            tb = exc.__traceback__
            names = []
            while tb is not None:
                names.append(tb.tb_frame.f_code.co_name)
                tb = tb.tb_next
            self.assertIn("run_count", names)
            self.assertIn("count_down", names)

    @unittest.skipUnless(hasattr(signal, "SIGALRM"), "requires SIGALRM")
    def test_leaf_loop_signal_interrupt(self):
        fired = [False]

        def handler(signum, frame):
            fired[0] = True
            raise InterruptedError("tick")

        def spin(n):
            i = 0
            while i < n:
                i += 1
            return i

        def caller(n):
            return spin(n)

        for _ in range(2500):
            self.assertEqual(caller(5), 5)

        old = signal.signal(signal.SIGALRM, handler)
        try:
            signal.setitimer(signal.ITIMER_REAL, 0.02)
            with self.assertRaises(InterruptedError):
                caller(10**9)
            self.assertTrue(fired[0])
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
            signal.signal(signal.SIGALRM, old)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestPeaPhase2Instances(unittest.TestCase):

    def test_pea2a_sinks_small_shaped_instances_and_skips_unsafe_types(self):
        out, err = run_dump(
            """
            class Point:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            class Vec6:
                def __init__(self, a, b, c, d, e, f):
                    self.a = a
                    self.b = b
                    self.c = c
                    self.d = d
                    self.e = e
                    self.f = f

            class Slotted:
                __slots__ = ("x", "y")
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            class WithDel:
                def __init__(self, x):
                    self.x = x
                def __del__(self):
                    pass

            def use_point(a, b):
                p = Point(a, b)
                p.x = p.x + 1
                return p.x + p.y

            def use_vec6(a):
                v = Vec6(a, a + 1, a + 2, a + 3, a + 4, a + 5)
                v.f = v.a + v.e
                return v.b + v.c + v.d + v.f

            def use_slotted(a, b):
                s = Slotted(a, b)
                return s.x + s.y

            def use_with_del(a):
                w = WithDel(a)
                return w.x + 1

            for i in range(3500):
                assert use_point(i, i + 1) == 2 * i + 2
                assert use_vec6(i) == 5 * i + 10
                assert use_slotted(i, i + 1) == 2 * i + 1
                assert use_with_del(i) == i + 1
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        lines = err.splitlines()
        self.assertTrue(
            any("use_point " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2A on use_point:\n{err}",
        )
        self.assertTrue(
            any("use_vec6 " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2A on use_vec6:\n{err}",
        )
        self.assertTrue(
            any("use_slotted " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2A on leaf __slots__ class use_slotted:\n{err}",
        )
        self.assertTrue(
            any("use_with_del " in l and "pea_tuples=0" in l for l in lines),
            f"WithDel should NOT be sunk:\n{err}",
        )

    def test_pea2a_materialization_order_refcounts_and_del_frame_inspection(self):
        class Point:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        class Box:
            pass

        observed = []

        class Spy:
            def __init__(self, label):
                self.label = label

            def __del__(self):
                f = sys._getframe(1)
                p = f.f_locals.get("p")
                if p is not None:
                    observed.append((
                        self.label,
                        type(p) is Point,
                        p.x,
                        p.y,
                        list(p.__dict__.keys()),
                    ))

        def use_pt(a, b):
            p = Point(a, b)
            p.x = p.x + 1
            return p.x + p.y

        def use_pt_overwrite_spy(b):
            p = Point(Spy("old"), b)
            p.x = b
            return p.x + p.y

        def use_pt_obj(a, b):
            p = Point(a, b)
            p.x = b
            return p.x is p.y

        bx, by = Box(), Box()
        rc_x = sys.getrefcount(bx)
        rc_y = sys.getrefcount(by)

        for i in range(3500):
            self.assertEqual(use_pt(i, i + 1), 2 * i + 2)
            self.assertTrue(use_pt_obj(bx, by))
            if i < 3495:
                # Warm up without Spy so hot path specializes cleanly
                pass

        # Guard-miss materialization (bigint overflow)
        self.assertEqual(use_pt(10**30, 5), 10**30 + 6)
        self.assertEqual(use_pt(5, 10**30), 10**30 + 6)

        # Warm up overwrite path with ints, then trigger Spy.__del__ via overwrite
        def use_pt_overwrite_gen(a, b):
            p = Point(a, b)
            a = 0
            p.x = b
            return p.x + p.y

        for i in range(3500):
            self.assertEqual(use_pt_overwrite_gen(i, i + 2), 2 * i + 4)

        observed.clear()
        self.assertEqual(use_pt_overwrite_gen(Spy("v1"), 99), 198)
        gc.collect()
        self.assertEqual(observed, [("v1", True, 99, 99, ["x", "y"])])

        # Also test direct Spy constructor inside function
        observed.clear()
        for i in range(3500):
            self.assertEqual(use_pt_overwrite_spy(i), 2 * i)
        self.assertEqual(len(observed), 3500)
        self.assertEqual(observed[-1], ("old", True, 3499, 3499, ["x", "y"]))

        # Mid-__init__ guard-miss materialization
        class CheckedPoint:
            def __init__(self, x, y):
                self.x = x
                self.y = y + 1

        def use_checked(a, b):
            p = CheckedPoint(a, b)
            return p.x + p.y

        for i in range(3500):
            self.assertEqual(use_checked(i, i), 2 * i + 1)
        self.assertEqual(use_checked(10, 10**30), 10**30 + 11)
        with self.assertRaises(TypeError):
            use_checked(10, "bad")

        # Type mutation after JIT compile invalidates shape/type guard safely
        class MutablePt:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def use_mut(a, b):
            p = MutablePt(a, b)
            return p.x + p.y

        for i in range(3500):
            self.assertEqual(use_mut(i, 1), i + 1)
        MutablePt.x = property(lambda self: 1000, lambda self, v: None)
        self.assertEqual(use_mut(5, 7), 1007)

        # Exact refcounts preserved
        self.assertEqual(sys.getrefcount(bx), rc_x)
        self.assertEqual(sys.getrefcount(by), rc_y)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestPeaPhase2Lists(unittest.TestCase):

    def test_pea2b_sinks_fixed_lists(self):
        out, err = run_dump(
            """
            def use_lst2(a, b):
                lst = [a, b]
                lst[0] = lst[0] + 1
                u, v = lst
                return u + v + len(lst)

            def use_lst4(a, b, c, d):
                lst = [a, b, c, d]
                lst[3] = lst[0] + lst[1]
                return lst[0] + lst[1] + lst[2] + lst[3] + len(lst)

            for i in range(3500):
                assert use_lst2(i, i + 1) == 2 * i + 4
                assert use_lst4(i, i + 1, i + 2, 0) == 5 * i + 8
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        lines = err.splitlines()
        self.assertTrue(
            any("use_lst2 " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2B on use_lst2:\n{err}",
        )
        self.assertTrue(
            any("use_lst4 " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2B on use_lst4:\n{err}",
        )

    def test_pea2b_materialization_refcounts_and_del_frame_inspection(self):
        class Box:
            pass

        observed = []

        class Spy:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                lst = f.f_locals.get("lst")
                if lst is not None:
                    observed.append((self.tag, type(lst) is list, list(lst)))

        def use_lst(a, b):
            lst = [a, b]
            lst[0] = lst[0] + 1
            u, v = lst
            return u + v + len(lst)

        def use_lst_overwrite(a, b):
            lst = [a, b]
            a = 0
            lst[0] = b
            u, v = lst
            return (u is v) and (len(lst) == 2)

        def use_lst_1_to_4(a):
            l1 = [a]
            l3 = [a, a + 1, a + 2]
            l3[1] = l1[0] + 10
            x, y, z = l3
            return x + y + z + len(l1) + len(l3)

        bx, by = Box(), Box()
        rc_x = sys.getrefcount(bx)
        rc_y = sys.getrefcount(by)

        for i in range(3500):
            self.assertEqual(use_lst(i, i + 1), 2 * i + 4)
            self.assertTrue(use_lst_overwrite(bx, by))
            self.assertEqual(use_lst_1_to_4(i), 3 * i + 16)

        # Guard-miss materialization on bigint overflow
        self.assertEqual(use_lst(10**30, 5), 10**30 + 8)
        self.assertEqual(use_lst(5, 10**30), 10**30 + 8)

        # Adversarial __del__ inspecting f_locals['lst'] on overwritten element
        observed.clear()
        self.assertTrue(use_lst_overwrite(Spy("elem0"), 77))
        gc.collect()
        self.assertEqual(observed, [("elem0", True, [77, 77])])

        # GlobalRead guard-miss materialization inside PEA-2B
        ns = {}
        exec(
            textwrap.dedent("""
                def use_global_len(a, b):
                    lst = [a, b]
                    lst[0] = lst[0] + 1
                    return lst[0] + lst[1] + len(lst)
            """),
            ns,
        )
        fn_gl = ns["use_global_len"]
        for i in range(3500):
            self.assertEqual(fn_gl(i, i + 1), 2 * i + 4)
        ns["len"] = lambda x: len(x) * 100 + x[0]
        self.assertEqual(fn_gl(5, 7), 6 + 7 + 206)

        # Exact refcounts preserved
        self.assertEqual(sys.getrefcount(bx), rc_x)
        self.assertEqual(sys.getrefcount(by), rc_y)
        ref = weakref.ref(bx)
        del bx
        gc.collect()
        self.assertIsNone(ref())


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestForIterIndicesCleanup(unittest.TestCase):

    def test_foriter_nested_and_overwritten_slots(self):
        def sum_pairs(xs, ys):
            total = 0
            for x in xs:
                for y in ys:
                    total += x * y
            return total

        xs = list(range(12))
        ys = list(range(8))
        expected = sum(x * y for x in xs for y in ys)
        for _ in range(2500):
            self.assertEqual(sum_pairs(xs, ys), expected)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestSetContainsInlineConstOperands(unittest.TestCase):

    def test_inlined_set_contains_non_ascii_bitmap_const_operands(self):
        # Regression test: Mode-1 inlined TestBranch.Set.CONTAINS falling
        # through to probe0_bid must load const_image slots cleanly (both
        # constant non-1-char frozenset RHS and constant key LHS).
        out, err = run_dump(
            """
            def check_const_frozenset(x, log):
                log.append(1)
                if x in {"foo", "bar"}:
                    return 1
                return 0

            def check_const_key(s, log):
                log.append(1)
                if "" in s:
                    return 1
                return 0

            def driver_rhs(items):
                log = []
                total = 0
                for x in items:
                    total += check_const_frozenset(x, log)
                return total, len(log)

            def driver_lhs(sets):
                log = []
                total = 0
                for s in sets:
                    total += check_const_key(s, log)
                return total, len(log)

            items = ["foo", "baz", "bar", "a", "qux", "foo"] * 20
            sets = [frozenset({"foo", "bar"}), frozenset({"", "foo"})] * 60
            for _ in range(100):
                t1, n1 = driver_rhs(items)
                assert t1 == 60 and n1 == 120, (t1, n1)
                t2, n2 = driver_lhs(sets)
                assert t2 == 60 and n2 == 120, (t2, n2)
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertIn("check_const_frozenset", err)
        self.assertIn("check_const_key", err)


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestDepth2CallInitPea(unittest.TestCase):

    def test_depth2_call_init_inlines_and_sinks_pea2a(self):
        out, err = run_dump(
            """
            class Vec3:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z

                def scale(self, f):
                    return Vec3(f * self.x, f * self.y, f * self.z)

            def use_temp_scale(v, n):
                s = 0.0
                for _ in range(n):
                    s += v.scale(2.0).x
                return s

            def use_local_scale(v, n):
                s = 0.0
                for _ in range(n):
                    d = v.scale(2.0)
                    s += d.x + d.y + d.z
                    d = None
                return s

            v = Vec3(1.5, 2.5, 3.5)
            for _ in range(200):
                assert use_temp_scale(v, 30) == 90.0
                assert use_local_scale(v, 30) == 450.0
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        lines = err.splitlines()
        self.assertTrue(
            any("use_temp_scale " in l and "pea_tuples=1" in l for l in lines),
            f"expected depth-2 PEA-2A on use_temp_scale:\n{err}",
        )
        self.assertTrue(
            any("use_local_scale " in l and "pea_tuples=1" in l for l in lines),
            f"expected depth-2 PEA-2A on use_local_scale:\n{err}",
        )

    def test_depth2_call_init_materialization_errors_and_refcounts(self):
        import traceback

        class Box:
            pass

        class Vec2:
            def __init__(self, x, y):
                self.x = x
                self.y = y

            def shifted(self, dx, dy):
                return Vec2(self.x + dx, self.y + dy)

        def sum_shifted(v, dx, dy):
            w = v.shifted(dx, dy)
            r = w.x + w.y
            w = None
            return r

        v = Vec2(10, 20)
        for i in range(3500):
            self.assertEqual(sum_shifted(v, i, 1), 31 + i)

        # Guard-miss materialization inside depth-2 wrapper / __init__
        self.assertEqual(sum_shifted(v, 10**30, 5), 10**30 + 35)
        with self.assertRaises(TypeError):
            sum_shifted(v, "bad", 1)

        # Refcounts and weakref liveness with Box payloads
        class Holder:
            def __init__(self, a, b):
                self.a = a
                self.b = b

            def swap(self):
                return Holder(self.b, self.a)

        def check_swap(h):
            s = h.swap()
            ok = (s.a is h.b) and (s.b is h.a)
            s = None
            return ok

        bx, by = Box(), Box()
        h = Holder(bx, by)
        rc_x = sys.getrefcount(bx)
        rc_y = sys.getrefcount(by)
        for _ in range(3500):
            self.assertTrue(check_swap(h))
        self.assertEqual(sys.getrefcount(bx), rc_x)
        self.assertEqual(sys.getrefcount(by), rc_y)

        # Depth-2 __init__ returning non-None -> TypeError + traceback + no leak
        bad_flag = False
        created_refs = []

        class MaybeBadInit:
            def __init__(self, x):
                self.x = x
                if bad_flag:
                    created_refs.append(weakref.ref(self))
                    return 42

        def make_maybe(x):
            return MaybeBadInit(x)

        def call_maybe(x):
            obj = make_maybe(x)
            r = obj.x
            obj = None
            return r

        for i in range(3500):
            self.assertEqual(call_maybe(i), i)

        bad_flag = True
        try:
            call_maybe(7)
            self.fail("expected TypeError from non-None __init__ return")
        except TypeError as exc:
            self.assertIn("__init__() should return None", str(exc))
            frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
            self.assertIn("call_maybe", frames)
            self.assertIn("make_maybe", frames)
        bad_flag = False
        gc.collect()
        self.assertEqual(len(created_refs), 1)
        self.assertIsNone(created_refs[0]())

        # Depth-2 __init__ raising ValueError -> full 3-frame traceback
        raise_flag = False

        class MaybeRaiseInit:
            def __init__(self, x):
                self.x = x
                if raise_flag:
                    raise ValueError("boom")

        def make_raise(x):
            return MaybeRaiseInit(x)

        def call_raise(x):
            obj = make_raise(x)
            r = obj.x
            obj = None
            return r

        for i in range(3500):
            self.assertEqual(call_raise(i), i)

        raise_flag = True
        try:
            call_raise(9)
            self.fail("expected ValueError from depth-2 __init__")
        except ValueError as exc:
            self.assertEqual(str(exc), "boom")
            frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
            self.assertIn("call_raise", frames)
            self.assertIn("make_raise", frames)
            self.assertIn("__init__", frames)
        raise_flag = False

    def test_pea2a_ephemeral_heap_type_lifetime(self):
        # P0-3 regression: ephemeral heap type with refcnt == 1 at Call.Init
        # must stay alive across PEA-2A virtual instance lifetime (hot sunk
        # path AND cold materialization path) and be collected afterwards.
        out, err = run_dump(
            """
            import gc, sys, weakref

            def init_fn(self, x, y):
                self.x = x
                self.y = y

            def use_sunk(box, x, y):
                p = box.pop()(x, y)
                p.x = p.x + 1
                return p.x + p.y

            C = type("EphemeralHot", (), {"__init__": init_fn})
            wr = weakref.ref(C)
            for i in range(3500):
                box = [C]
                assert use_sunk(box, i, i + 1) == 2 * i + 2
            box = [C]
            del C
            gc.collect()
            # C now has refcnt == 1 inside box[0]; hot sunk path must keep it alive.
            assert use_sunk(box, 10, 20) == 31
            gc.collect()
            assert wr() is None

            seen = []

            class Trigger:
                def __add__(self, other):
                    p = sys._getframe(1).f_locals["p"]
                    seen.append((type(p).__name__, p.x, p.y))
                    return 100

            def use_mat(box, x, y):
                p = box.pop()(x, y)
                p.x = p.x + 1
                return p.x + p.y

            C2 = type("EphemeralMat", (), {"__init__": init_fn})
            wr2 = weakref.ref(C2)
            for i in range(3500):
                box = [C2]
                assert use_mat(box, i, i + 1) == 2 * i + 2
            box = [C2]
            del C2
            gc.collect()
            # Cold guard-miss materialization (Add.Int miss on Trigger) must
            # allocate a real C2 instance while C2 stays alive via cls_tpl.
            assert use_mat(box, Trigger(), 11) == 111
            assert len(seen) == 1 and seen[0][0] == "EphemeralMat" and seen[0][2] == 11
            seen.clear()
            gc.collect()
            assert wr2() is None
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        lines = err.splitlines()
        self.assertTrue(
            any("use_sunk " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2A on use_sunk:\n{err}",
        )
        self.assertTrue(
            any("use_mat " in l and "pea_tuples=1" in l for l in lines),
            f"expected PEA-2A on use_mat:\n{err}",
        )


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestDunderAndDescriptorInlining(unittest.TestCase):

    def test_binary_and_add_pymethod_inlining_and_pea(self):
        out, err = run_dump(
            """
            class Vec:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z

                def mustBeVec(self):
                    return self

                def dot(self, other):
                    other.mustBeVec()
                    return self.x * other.x + self.y * other.y + self.z * other.z

                def scale(self, f):
                    return Vec(f * self.x, f * self.y, f * self.z)

                def __sub__(self, other):
                    other.mustBeVec()
                    return Vec(self.x - other.x, self.y - other.y, self.z - other.z)

                def __add__(self, k):
                    return self.x + self.y + self.z + k

                def __mul__(self, f):
                    return self.x * f + self.y * f + self.z * f

            def reflect(v, n):
                d = n.scale(v.dot(n))
                return v - d.scale(2.0)

            def add_int_and_mul_float(v, k, f):
                return (v + k) + (v * f)

            v = Vec(1.0, 2.0, 3.0)
            n = Vec(0.0, 1.0, 0.0)
            for _ in range(3500):
                r = reflect(v, n)
                assert r.x == 1.0 and r.y == -2.0 and r.z == 3.0
                assert add_int_and_mul_float(v, 4, 0.5) == 13.0
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertIn("kind=4", err)
        self.assertIn("Vec.__sub__", err)
        self.assertIn("Vec.__add__", err)
        self.assertIn("Vec.__mul__", err)

        out2, err2 = run_dump(
            """
            class Vec:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z

                def mustBeVec(self):
                    return self

                def dot(self, other):
                    other.mustBeVec()
                    return self.x * other.x + self.y * other.y + self.z * other.z

                def scale(self, f):
                    return Vec(f * self.x, f * self.y, f * self.z)

                def __sub__(self, other):
                    other.mustBeVec()
                    return Vec(self.x - other.x, self.y - other.y, self.z - other.z)

            def reflect(v, n):
                d = n.scale(v.dot(n))
                return v - d.scale(2.0)

            v = Vec(1.0, 2.0, 3.0)
            n = Vec(0.0, 1.0, 0.0)
            for _ in range(3500):
                r = reflect(v, n)
                assert r.x == 1.0 and r.y == -2.0 and r.z == 3.0
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out2, "OK")
        self.assertTrue(
            any("reflect " in l and "pea_tuples=2" in l for l in err2.splitlines()),
            f"expected chained PEA-2A (pea_tuples=2) on reflect:\n{err2}",
        )

    def test_binary_notimplemented_reflection_errors_and_refcounts(self):
        import traceback

        class Payload:
            pass

        class LeftPure:
            def __init__(self, v):
                self.v = v

            def __add__(self, other):
                if other is None:
                    return NotImplemented
                return self.v + other.v

            def __sub__(self, other):
                if other is None:
                    return NotImplemented
                return self.v - other.v

        class RightReflect:
            def __init__(self, v):
                self.v = v

            def __radd__(self, other):
                return other.v * 100 + self.v

            def __rsub__(self, other):
                return other.v * 100 - self.v

        class LeftMode1:
            def __init__(self, v, log):
                self.v = v
                self.log = log

            def __sub__(self, other):
                self.log.append(1)
                if type(other) is RightReflect or other is None:
                    return NotImplemented
                if other.v < 0:
                    raise ValueError("neg")
                return self.v - other.v

            def __add__(self, other):
                self.log.append(1)
                if type(other) is RightReflect or other is None:
                    return NotImplemented
                return self.v + other.v

        def run_pure(a, b):
            return (a + b) + (a - b)

        def run_mode1_sub(a, b):
            return a - b

        def run_mode1_add(a, b):
            return a + b

        def run_temp_sub(log, x, y):
            return LeftMode1(x, log) - LeftMode1(y, log)

        log = []
        lp1, lp2 = LeftPure(10), LeftPure(3)
        lm1, lm2 = LeftMode1(20, log), LeftMode1(5, log)
        rr = RightReflect(7)
        p_none = Payload()

        rc_lm1 = sys.getrefcount(lm1)
        rc_rr = sys.getrefcount(rr)

        for _ in range(3500):
            self.assertEqual(run_pure(lp1, lp2), 20)
            self.assertEqual(run_mode1_sub(lm1, lm2), 15)
            self.assertEqual(run_mode1_add(lm1, lm2), 25)
            self.assertEqual(run_temp_sub(log, 9, 4), 5)

        # NotImplemented -> reflected __rsub__ / __radd__
        self.assertEqual(run_mode1_sub(lm1, rr), 1993)
        self.assertEqual(run_mode1_add(lm1, rr), 2007)

        # Both return NotImplemented -> TypeError (no leak)
        with self.assertRaises(TypeError):
            run_mode1_sub(lm1, None)
        with self.assertRaises(TypeError):
            run_mode1_add(lm1, None)
        with self.assertRaises(TypeError):
            run_pure(lp1, None)

        # Exception inside Mode-1 dunder -> full traceback
        try:
            run_mode1_sub(lm1, LeftMode1(-1, log))
            self.fail("expected ValueError")
        except ValueError as exc:
            self.assertEqual(str(exc), "neg")
            frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
            self.assertIn("run_mode1_sub", frames)
            self.assertIn("__sub__", frames)

        # Monkey-patch guard miss
        orig_sub = LeftPure.__sub__
        try:
            LeftPure.__sub__ = lambda self, other: 999
            self.assertEqual(run_pure(lp1, lp2), 13 + 999)
        finally:
            LeftPure.__sub__ = orig_sub

        # Guard miss on different type
        with self.assertRaises(AttributeError):
            run_mode1_sub(lm1, p_none)

        self.assertEqual(sys.getrefcount(lm1), rc_lm1)
        self.assertEqual(sys.getrefcount(rr), rc_rr)

    def test_property_and_getitem_inlining(self):
        import traceback

        out, err = run_dump(
            """
            class Box:
                def __init__(self, x, items):
                    self._x = x
                    self._items = items

                @property
                def val(self):
                    return self._x

                @property
                def doubled(self):
                    return self.val + self.val

                def __getitem__(self, idx):
                    return self._items[idx]

            def read_props_and_item(b, idx):
                return b.val + b.doubled + b[idx]

            b = Box(7, [10, 20, 30])
            for i in range(3500):
                assert read_props_and_item(b, i % 3) == 21 + (i % 3 + 1) * 10
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertIn("kind=5", err)
        self.assertIn("kind=6", err)

        # Correctness, guard misses, mutations, exceptions, and refcounts
        boom = False

        class Container:
            def __init__(self, x, data, log):
                self._x = x
                self._data = data
                self._log = log

            @property
            def val(self):
                return self._x

            @property
            def logged_val(self):
                self._log.append(1)
                if boom:
                    raise RuntimeError("prop-boom")
                return self._x + 1

            def __getitem__(self, key):
                self._log.append(2)
                return self._data[key]

        class Sub(Container):
            @property
            def val(self):
                return self._x * 10

        def use_all(c, k):
            return c.val + c.logged_val + c[k]

        log = []
        c = Container(5, {"a": 100, "b": 200}, log)
        sub = Sub(5, {"a": 100}, log)
        k = "a"
        rc_c = sys.getrefcount(c)
        rc_k = sys.getrefcount(k)

        for _ in range(3500):
            self.assertEqual(use_all(c, k), 5 + 6 + 100)

        # Subclass override guard miss
        self.assertEqual(use_all(sub, "a"), 50 + 6 + 100)

        # KeyError inside inlined __getitem__ -> traceback
        try:
            use_all(c, "missing")
            self.fail("expected KeyError")
        except KeyError as exc:
            frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
            self.assertIn("use_all", frames)
            self.assertIn("__getitem__", frames)

        # Exception inside Mode-1 property -> traceback
        boom = True
        try:
            use_all(c, "a")
            self.fail("expected RuntimeError")
        except RuntimeError as exc:
            self.assertEqual(str(exc), "prop-boom")
            frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
            self.assertIn("use_all", frames)
            self.assertIn("logged_val", frames)
        finally:
            boom = False

        # Property & __getitem__ monkey-patch guard miss
        orig_val = Container.val
        orig_gi = Container.__getitem__
        try:
            Container.val = property(lambda self: self._x * 3)
            Container.__getitem__ = lambda self, key: 777
            self.assertEqual(use_all(c, "a"), 15 + 6 + 777)
        finally:
            Container.val = orig_val
            Container.__getitem__ = orig_gi

        self.assertEqual(sys.getrefcount(c), rc_c)
        self.assertEqual(sys.getrefcount(k), rc_k)

    def test_depth1_leaf_loop_inlining_and_materialization(self):
        import traceback

        out, err = run_dump(
            """
            class Node:
                def __init__(self, v, nxt=None):
                    self.v = v
                    self.nxt = nxt

            def walk_tail(head):
                cur = head
                total = 0
                while cur is not None:
                    total += cur.v
                    cur = cur.nxt
                return total

            def mid_walk(head, bias):
                return walk_tail(head) + bias

            def outer_walk(head):
                return mid_walk(head, 5)

            h = Node(1, Node(2, Node(3, Node(4))))
            for _ in range(3500):
                assert outer_walk(h) == 15
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("outer_walk " in l and "-> mid_walk" in l and "depth=2" in l
                for l in err.splitlines()),
            f"expected depth-2 leaf-loop inlining in outer_walk:\n{err}",
        )

        # Materialization on exception inside depth-1 leaf loop -> 3-frame traceback
        class Node:
            def __init__(self, v, nxt=None):
                self.v = v
                self.nxt = nxt

        def walk_tail(head):
            cur = head
            total = 0
            while cur is not None:
                total += cur.v
                cur = cur.nxt
            return total

        def mid_walk(head, bias):
            return walk_tail(head) + bias

        def outer_walk(head):
            return mid_walk(head, 5)

        good = Node(1, Node(2, Node(3)))
        for _ in range(3500):
            self.assertEqual(outer_walk(good), 11)

        bad = Node(1, Node("not-an-int", Node(3)))
        try:
            outer_walk(bad)
            self.fail("expected TypeError")
        except TypeError as exc:
            frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
            self.assertIn("outer_walk", frames)
            self.assertIn("mid_walk", frames)
            self.assertIn("walk_tail", frames)

    def test_pea2a_alias_cold_materialization_and_refcounts(self):
        class Payload:
            pass

        class Vec2:
            def __init__(self, x, y):
                self.x = x
                self.y = y

            def sum_with(self, other):
                return self.x + other.x + self.y + other.y

            def __sub__(self, other):
                return Vec2(self.x - other.x, self.y - other.y)

        class Trigger:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def compute(a, b, c):
            r = a - b
            s = r.sum_with(c)
            r = None
            return s

        a, b, c = Vec2(10, 20), Vec2(3, 5), Vec2(1, 2)
        rc_a = sys.getrefcount(a)
        rc_b = sys.getrefcount(b)
        rc_c = sys.getrefcount(c)
        for _ in range(3500):
            self.assertEqual(compute(a, b, c), 25)

        # Guard-miss inside inlined r.sum_with(c) while alias of r is live
        self.assertEqual(compute(a, b, Trigger(100, 200)), 322)
        self.assertEqual(sys.getrefcount(a), rc_a)
        self.assertEqual(sys.getrefcount(b), rc_b)
        self.assertEqual(sys.getrefcount(c), rc_c)

    def test_pea_no_clone_body_gate_join_deopt(self):
        # P0-3 regression: PEA must never clone a non-dominated join block
        # carrying a body gate and hoist that gate away from the uncloned
        # external predecessor path (which would run stale specialized code
        # after deopt/invalidation).
        class Holder:
            def __init__(self, v):
                self.v = v

        class Box:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def merge_after_branch(flag, h, x, y):
            if flag:
                b = Box(x, y)
                s = b.x + b.y
            else:
                b = None
                s = 10
            # Non-dominated join block with specialized attr read (body gate)
            # while `b` is still live on the `if flag:` path.
            val = h.v
            b = None
            return s + val

        h = Holder(5)
        for i in range(3500):
            self.assertEqual(merge_after_branch(i % 2 == 0, h, 2, 3),
                             10 if i % 2 == 0 else 15)

        # Invalidate Holder.v specialization by installing a property descriptor
        # and enter the join block via the uncloned `flag=False` path.
        Holder.v = property(lambda self: 1000)
        try:
            self.assertEqual(merge_after_branch(False, h, 2, 3), 1010)
            self.assertEqual(merge_after_branch(True, h, 2, 3), 1005)
        finally:
            del Holder.v

        # Also test with tuple/list virtual objects across a watched-global join.
        ns = {}
        exec(
            """
G = 7
def merge_list_global(flag, x, y):
    if flag:
        arr = [x, y]
        s = arr[0] + arr[1]
    else:
        arr = None
        s = 20
    g = G
    arr = None
    return s + g
""",
            ns,
        )
        fn = ns["merge_list_global"]
        for i in range(3500):
            self.assertEqual(fn(i % 2 == 0, 3, 4), 14 if i % 2 == 0 else 27)
        ns["G"] = 999
        self.assertEqual(fn(False, 3, 4), 1019)
        self.assertEqual(fn(True, 3, 4), 1006)

    def test_pea_overwritten_owned_alias_generation_and_refcounts(self):
        # P1-4 regression: multiple aliases & overwrites of a virtual object
        # must track per-alias generation tokens so duplicate loads of an
        # overwritten owned alias can never steal another pending_dup token
        # or double-close / leak refcounts across hot and cold-deopt paths.
        class Pair:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        class Trigger:
            def __add__(self, other):
                return 500
            def __radd__(self, other):
                return 500

        def alias_churn(x, y, z):
            p = Pair(x, y)
            a = p
            b = p
            v1 = a.x + b.y
            a = None
            c = b
            v2 = c.x + p.y
            b = None
            c = None
            v3 = p.x + z
            p = None
            return v1 + v2 + v3

        def alias_overwrite_with_tuple(x, y, z):
            t = (x, y)
            a = t
            b = t
            s = a[0] + b[1]
            a = 1
            b = 2
            r = t[0] + z
            t = None
            return s + r + a + b

        x = object()
        y = object()
        # Use ints for arithmetic and track refcounts on container args.
        for i in range(3500):
            self.assertEqual(alias_churn(i, i + 1, 3), 5 * i + 5)
            self.assertEqual(alias_overwrite_with_tuple(i, i + 2, 4), 3 * i + 9)

        # Trigger guard-miss cold materialization with live aliases
        self.assertEqual(alias_churn(10, 20, Trigger()), 560)
        self.assertEqual(alias_overwrite_with_tuple(10, 20, Trigger()), 533)
        del x, y

    def test_property_lazy_init_truth_plain_and_error_block_inlining(self):
        # Lever 10B-1: properties with cold error blocks (> 4 words), 1-exec
        # FB_COLD lazy-init branches, and Truth.Plain / BranchTruth.Plain
        # inside Mode-1 inlined callees.
        out, err = run_dump(
            """
            class Marker:
                pass

            class Holder:
                def __init__(self, v, marker):
                    self._v = v
                    self._cache = None
                    self._marker = marker

                def _compute(self):
                    return self._v * 3 + 1

                @property
                def cached(self):
                    if self._cache is None:
                        self._cache = self._compute()
                    return self._cache

                @property
                def checked(self):
                    if self._v < 0:
                        msg = "bad value " + str(self._v)
                        raise ValueError(msg)
                    return self._v + 10

                @property
                def has_marker(self):
                    return not self._marker

                def choose(self):
                    if self._marker:
                        return self._v + 1
                    return self._v - 1

            def driver(h):
                return h.cached + h.checked + (0 if h.has_marker else 1) + h.choose()

            m = Marker()
            h1 = Holder(5, m)
            h2 = Holder(5, None)
            # Trigger lazy init once on h1 and warm both marker states
            assert driver(h1) == 16 + 15 + 1 + 6
            assert driver(h2) == 16 + 15 + 0 + 4
            for i in range(3500):
                assert driver(h1) == 38
                assert driver(h2) == 35
            # Guard miss on Truth.Plain / BranchTruth.Plain (different type)
            h3 = Holder(5, 0)
            assert driver(h3) == 35
            h4 = Holder(5, [1])
            assert driver(h4) == 38
            # Cold error path on checked property
            h_bad = Holder(-2, m)
            try:
                driver(h_bad)
                assert False
            except ValueError:
                pass
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertIn("Holder.cached", err)
        self.assertIn("Holder.checked", err)
        self.assertIn("Holder.has_marker", err)
        self.assertIn("Holder.choose", err)

    def test_bound_general_bind_plan_lead_and_3way_poly_inlining(self):
        # Lever 10B-2: Call.PyGeneral / CallKw.Plan with _Py_CALL_BIND_LEAD,
        # Call.BoundGeneral with defaults/kwonly defaults, and 3-way Call.PolyExact.
        out, err = run_dump(
            """
            class A:
                def __init__(self, x):
                    self.x = x
                def f(self, y=10, *, z=2):
                    return self.x + y + z
                def tag(self):
                    return self.x + 1

            class B:
                def __init__(self, x):
                    self.x = x
                def tag(self):
                    return self.x + 2

            class C:
                def __init__(self, x):
                    self.x = x
                def tag(self):
                    return self.x + 3

            class D:
                def __init__(self, x):
                    self.x = x
                def tag(self):
                    return self.x + 4

            def call_bound_kw(bm):
                return bm(z=5) + bm(3) + bm()

            def call_poly3(objs):
                s = 0
                for o in objs:
                    s += o.tag()
                return s

            a = A(7)
            bm = a.f
            objs = [A(1), B(2), C(3)] * 4
            for _ in range(3500):
                assert call_bound_kw(bm) == (7 + 10 + 5) + (7 + 3 + 2) + (7 + 10 + 2)
                assert call_poly3(objs) == 4 * (2 + 4 + 6)
            # 4th-arm fallback on 3-way poly site
            assert call_poly3([A(1), B(2), C(3), D(4)]) == 2 + 4 + 6 + 8
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertIn("A.f", err)
        self.assertIn("(poly ", err)
        self.assertIn("A.tag", err)
        self.assertIn("B.tag", err)
        self.assertIn("C.tag", err)

    def test_pea_tuple_across_len_mode1_callee_and_is_none(self):
        # Lever 10B-3: virtual tuples survive across len(), Mode-1 inlined
        # callees, is-None checks, and Return.Empty (frame.MarkDeparture).
        out, err = run_dump(
            """
            import sys

            class Box:
                def __init__(self, v):
                    self.v = v

            def helper_mode1(x):
                if x < 0:
                    raise ValueError("neg")
                return x + 1

            def pair_single(a, b):
                return (a, b)

            def use_len(a, b):
                t = (a, b)
                return len(t) + t[0].v + t[1].v

            def use_mode1(a, b, k):
                t = (a, b)
                r = helper_mode1(k)
                return t[0].v + t[1].v + r

            def use_is_none(a, b):
                p = pair_single(a, b)
                if p is not None:
                    return p[0].v + p[1].v
                return -1

            ba = Box(10)
            bb = Box(20)
            rc_a0 = sys.getrefcount(ba)
            rc_b0 = sys.getrefcount(bb)
            for i in range(3500):
                assert use_len(ba, bb) == 32
                assert use_mode1(ba, bb, i & 7) == 30 + (i & 7) + 1
                assert use_is_none(ba, bb) == 30
            # Trigger cold materialization / exception inside Mode-1 callee
            try:
                use_mode1(ba, bb, -1)
                assert False
            except ValueError:
                pass
            assert sys.getrefcount(ba) == rc_a0
            assert sys.getrefcount(bb) == rc_b0
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        for fn in ("use_len ", "use_mode1 ", "use_is_none "):
            self.assertTrue(
                any(fn in l and "pea_tuples=1" in l for l in err.splitlines()),
                f"expected PEA on {fn.strip()}:\n{err}",
            )

    def test_getitem_non_slice_fastpath_inlining_and_slice_materialization(self):
        out, err = run_dump(
            """
            import sys, traceback

            class Seq:
                def __init__(self, data):
                    self.data = list(data)

                def __getitem__(self, index):
                    if isinstance(index, slice):
                        return Seq(self.data[index])
                    return self.data[index]

            def fetch(seq, key):
                return seq[key]

            s = Seq([10, 20, 30, 40])
            # Warm slice branch once so feedback is non-cold on the slow arm.
            assert fetch(s, slice(1, 3)).data == [20, 30]
            rc_s0 = sys.getrefcount(s)
            for i in range(3500):
                assert fetch(s, i & 3) == (i & 3) * 10 + 10
            # Cold slice materialization after Tier-2 compilation.
            sl = fetch(s, slice(0, 2))
            assert isinstance(sl, Seq) and sl.data == [10, 20]
            # Exception inside __getitem__ preserves traceback.
            try:
                fetch(s, 99)
                assert False
            except IndexError as exc:
                frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                assert "fetch" in frames and "__getitem__" in frames, frames
            # Type monkey-patch invalidates inlined guard.
            orig = Seq.__getitem__
            try:
                Seq.__getitem__ = lambda self, idx: 777
                assert fetch(s, 0) == 777
            finally:
                Seq.__getitem__ = orig
            assert fetch(s, 2) == 30
            assert sys.getrefcount(s) == rc_s0
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("fetch " in l and "Seq.__getitem__" in l and "kind=6" in l
                for l in err.splitlines()),
            f"expected GetItem.Getitem (kind=6) inlining on fetch:\n{err}",
        )

    def test_property_fastpath_inlining_and_slow_arm_materialization(self):
        out, err = run_dump(
            """
            import sys, traceback

            class Cached:
                def __init__(self, x):
                    self.x = x
                    self._cache = None

                @property
                def val(self):
                    if self._cache is None:
                        if self.x < 0:
                            raise ValueError("neg")
                        self._cache = self.x * 10 + 1
                    return self._cache

            def read_val(obj):
                return obj.val

            c1 = Cached(5)
            # Populate cache once so slow arm was reached during warmup.
            assert read_val(c1) == 51
            rc0 = sys.getrefcount(c1)
            for _ in range(3500):
                assert read_val(c1) == 51
            # Slow-arm materialization on fresh uncached object.
            c2 = Cached(7)
            assert read_val(c2) == 71 and c2._cache == 71
            # Exception inside slow arm preserves traceback.
            c_bad = Cached(-1)
            try:
                read_val(c_bad)
                assert False
            except ValueError as exc:
                frames = [f.name for f in traceback.extract_tb(exc.__traceback__)]
                assert "read_val" in frames and "val" in frames, frames
            assert sys.getrefcount(c1) == rc0
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("read_val " in l and "Cached.val" in l and "kind=5" in l
                for l in err.splitlines()),
            f"expected GetAttr.Property (kind=5) inlining on read_val:\n{err}",
        )

    def test_callee_with_cellvar_start_w_inlining(self):
        # Regression test: callees with co_ncellvars > 0 have CellMake.Wrap at
        # words[1] before Resume.Poll; inlining must start at words[1] rather
        # than jumping to Start.Frame's static target (which skips CellMake.Wrap).
        out, err = run_dump(
            """
            import sys

            class Box:
                def __init__(self, v):
                    self.v = v

            def with_cell(x, make_closure):
                if make_closure:
                    return (lambda: x.v + 100)()
                return x.v + 1

            def caller(b, flag):
                return with_cell(b, flag)

            b = Box(42)
            rc0 = sys.getrefcount(b)
            for _ in range(3500):
                assert caller(b, False) == 43
            assert caller(b, True) == 142
            assert caller(b, False) == 43
            assert sys.getrefcount(b) == rc0
            print("OK")
            """,
            dump="inline",
        )
        self.assertEqual(out, "OK")
        self.assertIn("with_cell", err)

    def test_pea_1tuple_nested_alloc_and_local_inst_across_alloc_init(self):
        out, err = run_dump(
            """
            import sys

            class Box:
                def __init__(self, v):
                    self.v = v

            class Pt:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def sink_one_tuple(a):
                t = (a,)
                return t[0].v + 1

            def sink_two_tuples_nested(a, b, c):
                t1 = (a, b)
                t2 = (b, c)
                return t1[0].v + t1[1].v + t2[0].v + t2[1].v

            def sink_local_pt_across_alloc(x, y):
                p = Pt(x, y)
                q = Pt(p.x + 1, p.y + 2)
                return q

            ba, bb, bc = Box(3), Box(5), Box(7)
            rc_a0 = sys.getrefcount(ba)
            rc_b0 = sys.getrefcount(bb)
            rc_c0 = sys.getrefcount(bc)
            for i in range(3500):
                assert sink_one_tuple(ba) == 4
                assert sink_two_tuples_nested(ba, bb, bc) == 20
                r = sink_local_pt_across_alloc(i, i + 10)
                assert r.x == i + 1 and r.y == i + 12
            # Trigger cold exit (type guard miss) on sink_one_tuple / sink_two_tuples_nested
            class Other:
                def __init__(self, v):
                    self.v = v
            ob = Other(99)
            assert sink_one_tuple(ob) == 100
            assert sink_two_tuples_nested(ob, bb, bc) == 116
            assert sys.getrefcount(ba) == rc_a0
            assert sys.getrefcount(bb) == rc_b0
            assert sys.getrefcount(bc) == rc_c0
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("sink_one_tuple " in l and "pea_tuples=1" in l
                for l in err.splitlines()),
            f"expected 1-tuple PEA on sink_one_tuple:\n{err}",
        )
        self.assertTrue(
            any("sink_two_tuples_nested " in l and "pea_tuples=2" in l
                for l in err.splitlines()),
            f"expected 2-tuple nested PEA on sink_two_tuples_nested:\n{err}",
        )
        self.assertTrue(
            any("sink_local_pt_across_alloc " in l and "pea_tuples=1" in l
                for l in err.splitlines()),
            f"expected local shaped-instance PEA across alloc_init:\n{err}",
        )

    def test_isinstance_dynamic_tuple_pea(self):
        out, err = run_dump(
            """
            import sys

            class BaseA:
                pass

            class SubA(BaseA):
                pass

            class BaseB:
                pass

            class Other:
                pass

            def check_pair(x, t1, t2):
                return isinstance(x, (t1, t2))

            a = BaseA()
            sa = SubA()
            b = BaseB()
            o = Other()
            rc_t1 = sys.getrefcount(BaseA)
            rc_t2 = sys.getrefcount(BaseB)

            for _ in range(3500):
                assert check_pair(a, BaseA, BaseB) is True
                assert check_pair(sa, BaseA, BaseB) is True
                assert check_pair(b, BaseA, BaseB) is True
                assert check_pair(o, BaseA, BaseB) is False

            # Cold fallback: non-object inline int and invalid non-type element
            assert check_pair(42, int, BaseB) is True
            assert check_pair(42, BaseA, BaseB) is False
            try:
                check_pair(a, 123, BaseB)
            except TypeError:
                pass
            else:
                raise AssertionError("expected TypeError for non-type tuple elem")

            assert sys.getrefcount(BaseA) == rc_t1
            assert sys.getrefcount(BaseB) == rc_t2
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("check_pair " in l and "pea_tuples=1" in l
                for l in err.splitlines()),
            f"expected isinstance 2-tuple PEA on check_pair:\n{err}",
        )

    def test_inlined_return_identity_transfer_pea(self):
        out, err = run_dump(
            """
            import sys

            class Vec:
                def __init__(self, x, y, z):
                    self.x = x
                    self.y = y
                    self.z = z

                def __mul__(self, s):
                    return Vec(self.x * s, self.y * s, self.z * s)

                def __add__(self, other):
                    if isinstance(other, Vec):
                        return Vec(self.x + other.x, self.y + other.y, self.z + other.z)
                    raise TypeError("expected Vec")

                def __sub__(self, other):
                    return self + other * -1

            v1 = Vec(10, 20, 30)
            v2 = Vec(3, 5, 7)
            for _ in range(3500):
                r = v1 - v2
                assert r.x == 7 and r.y == 15 and r.z == 23

            # Cold materialization paths (bigint overflow & float)
            vb = Vec(10**30, 2, 3)
            r = vb - v2
            assert r.x == 10**30 - 3 and r.y == -3 and r.z == -4
            vf = Vec(1.5, 2.5, 3.5)
            rf = vf - v2
            assert rf.x == -1.5 and rf.y == -2.5 and rf.z == -3.5
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("Vec.__sub__ " in l and "pea_tuples=1" in l
                for l in err.splitlines()),
            f"expected inlined-return shaped-instance PEA on Vec.__sub__:\n{err}",
        )

    def test_pea_clone_skips_post_retire_succ_and_pre_start_guards(self):
        """Regression test for PEA clone edge rewriting:
        - A retired block whose successor targets a cloned block must keep
          pointing to the original (uncloned) block, not the clone.
        - A guard before start_k or after retirement targeting a cloned block
          must not be redirected into the clone."""
        out, err = run_dump(
            """
            import gc
            import sys
            import weakref

            class Box:
                def __init__(self, v):
                    self.v = v

            # Post-retire successor sharing a cloned join block:
            # - flag=False enters the join block with a real tuple (so init_bid
            #   does not dominate the join block -> PEA clones the join block).
            # - flag=True, mode>0 enters the join block with the virtual tuple live.
            # - flag=True, mode<=0 retires t=None BEFORE jumping to the same join
            #   block; its successor MUST stay on the original join block!
            def post_retire_join(flag, mode, a, b):
                if flag:
                    t = (a, b)
                    if mode > 0:
                        res = t[0].v + t[1].v
                    else:
                        res = t[0].v - t[1].v
                        t = None
                else:
                    t = (a, b)
                    res = 100
                if t is None:
                    return res
                return res + t[0].v * 10 + t[1].v

            # Pre-start_k guard and post-retire guard/branch sharing targets:
            # guards before tuple creation (x > 0 / type check) and after
            # retirement (t = None; z = y + 1) must not be rewritten to clones.
            def pre_start_and_post_retire_guards(flag, x, y, a, b):
                acc = x + 1
                if acc < 0:
                    t = None
                    res = -1
                elif flag:
                    t = (a, b)
                    if y > 0:
                        res = t[0].v + acc
                    else:
                        res = t[1].v + acc
                        t = None
                        acc = acc + y
                else:
                    t = (a, b)
                    res = acc * 2
                if t is None:
                    return res + acc
                return res + t[0].v + t[1].v

            ba, bb = Box(7), Box(3)
            rc_a0 = sys.getrefcount(ba)
            rc_b0 = sys.getrefcount(bb)

            for i in range(4000):
                # Warm up all paths so blocks stay hot and PEA clones the join.
                assert post_retire_join(True, 1, ba, bb) == (7 + 3) + 70 + 3
                assert post_retire_join(True, 0, ba, bb) == (7 - 3)
                assert post_retire_join(False, 0, ba, bb) == 100 + 70 + 3

                assert pre_start_and_post_retire_guards(True, 5, 2, ba, bb) == (7 + 6) + 7 + 3
                assert pre_start_and_post_retire_guards(True, 5, -2, ba, bb) == (3 + 6) + (6 - 2)
                assert pre_start_and_post_retire_guards(False, 5, 2, ba, bb) == 12 + 7 + 3
                assert pre_start_and_post_retire_guards(True, -5, 2, ba, bb) == -1 + (-4)

            # Trigger guard misses before start_k and after retire (bigint overflow)
            big = 10**30
            assert pre_start_and_post_retire_guards(True, big, 2, ba, bb) == (7 + big + 1) + 7 + 3
            assert pre_start_and_post_retire_guards(True, 5, -big, ba, bb) == (3 + 6) + (6 - big)
            assert pre_start_and_post_retire_guards(True, -big, 2, ba, bb) == -1 + (-big + 1)

            assert sys.getrefcount(ba) == rc_a0, (sys.getrefcount(ba), rc_a0)
            assert sys.getrefcount(bb) == rc_b0, (sys.getrefcount(bb), rc_b0)
            ra, rb = weakref.ref(ba), weakref.ref(bb)
            del ba, bb
            gc.collect()
            assert ra() is None and rb() is None
            print("OK")
            """,
            dump="summary",
        )
        self.assertEqual(out, "OK")
        self.assertTrue(
            any("post_retire_join " in l and "pea_tuples=" in l and "pea_tuples=0" not in l
                for l in err.splitlines()),
            f"expected tuple PEA with block cloning on post_retire_join:\n{err}",
        )

    def test_escaping_small_tuples_freelist_and_gc_untrack(self):
        out, err = run_dump(
            """
            import gc, sys, weakref

            class Node:
                pass

            def build_all(a, b, c, d):
                t1 = (a,)
                t2 = ("const_key", a)
                t3 = (a, b, c)
                t4 = (a, b, c, d)
                return t1, t2, t3, t4

            # Exercise empty freelist (mi_heap pop) + warm freelist + GC/atomic mix
            kept = []
            for i in range(3000):
                t1, t2, t3, t4 = build_all(i, f"s{i & 7}", None, float(i))
                assert not gc.is_tracked(t1), f"t1 tracked at {i}"
                assert not gc.is_tracked(t2), f"t2 tracked at {i}"
                assert not gc.is_tracked(t3), f"t3 tracked at {i}"
                assert not gc.is_tracked(t4), f"t4 tracked at {i}"
                assert t1 == (i,) and t2 == ("const_key", i)
                assert t3 == (i, f"s{i & 7}", None)
                assert t4 == (i, f"s{i & 7}", None, float(i))
                if i < 64:
                    kept.append((t1, t2, t3, t4))
            kept.clear()

            # Dynamic counted non-GC objects (str, bytes, object()) stay untracked
            o = object()
            for i in range(200):
                t1, t2, t3, t4 = build_all(b"abc", o, True, "hello")
                assert not gc.is_tracked(t1)
                assert not gc.is_tracked(t2)
                assert not gc.is_tracked(t3)
                assert not gc.is_tracked(t4)

            # GC-container elements must be tracked inline and stay cycle-collectable
            refs = []
            for i in range(200):
                n = Node()
                refs.append(weakref.ref(n))
                t1, t2, t3, t4 = build_all(n, "x", None, i)
                assert gc.is_tracked(t1)
                assert gc.is_tracked(t2)
                assert gc.is_tracked(t3)
                assert gc.is_tracked(t4)
                # Reference cycle through tuple must be collected by GC
                box = [t4]
                n.back = box
                del n, box, t1, t2, t3, t4

            gc.collect()
            assert sum(1 for r in refs if r() is not None) == 0
            print("OK")
            """,
            dump="ir",
        )
        self.assertEqual(out, "OK")
        in_fn = False
        in_cold = False
        hot_alloc_tuples = []
        hot_tuple_tracks = []
        for line in err.splitlines():
            if line.startswith("[method-jit] "):
                in_fn = "build_all " in line
                in_cold = False
            elif in_fn:
                if line.startswith("  B"):
                    in_cold = "[cold]" in line
                if "obj.AllocTuple" in line and not in_cold:
                    hot_alloc_tuples.append(line)
                if "obj.TupleTrack" in line and not in_cold:
                    hot_tuple_tracks.append(line)
        self.assertEqual(hot_alloc_tuples, [], f"unexpected hot obj.AllocTuple:\n{hot_alloc_tuples}")
        self.assertEqual(hot_tuple_tracks, [], f"unexpected hot obj.TupleTrack C call:\n{hot_tuple_tracks}")

    def test_pea_conditional_2tuple_merge_sinking(self):
        code = """
            import sys

            def cond_pair(a, b, flag):
                if flag:
                    p = (a + 1, b + 2)
                else:
                    p = (a + 3, b + 4)
                x, y = p
                return x + y

            def cond_pair_obj(a, b, flag):
                if flag:
                    p = (a, b)
                else:
                    p = (b, a)
                x, y = p
                return x

            s1 = "alpha" + "_1"
            s2 = "beta" + "_22"
            l1 = [1, 2, 3]
            l2 = [4, 5]
            for i in range(3000):
                flag = (i & 1) == 0
                r1 = cond_pair(i, i + 10, flag)
                assert r1 == (2 * i + 13 if flag else 2 * i + 17)
                r2 = cond_pair_obj(s1, s2, flag)
                assert r2 is (s1 if flag else s2)
                r3 = cond_pair_obj(l1, l2, flag)
                assert r3 is (l1 if flag else l2)

            # Cold-exit materialization check: trigger non-int Add fallback
            assert cond_pair(1.5, 2.5, True) == 7.0
            assert cond_pair(1.5, 2.5, False) == 11.0
            # Verify refcounts did not leak on string/list args
            rc_s1 = sys.getrefcount(s1)
            rc_l1 = sys.getrefcount(l1)
            for i in range(100):
                cond_pair_obj(s1, s2, (i & 1) == 0)
                cond_pair_obj(l1, l2, (i & 1) == 0)
            assert sys.getrefcount(s1) == rc_s1
            assert sys.getrefcount(l1) == rc_l1
            print("OK")
            """
        out, err = run_dump(code, dump="summary")
        self.assertEqual(out, "OK")
        cp_lines = [l for l in err.splitlines() if "cond_pair " in l and "pea_tuples=" in l]
        self.assertTrue(
            any("pea_tuples=2" in l for l in cp_lines),
            f"expected both conditional 2-tuples sunk in cond_pair:\n{cp_lines}",
        )
        cpo_lines = [l for l in err.splitlines() if "cond_pair_obj " in l and "pea_tuples=" in l]
        self.assertTrue(
            any("pea_tuples=2" in l for l in cpo_lines),
            f"expected both conditional 2-tuples sunk in cond_pair_obj:\n{cpo_lines}",
        )


if __name__ == "__main__":
    unittest.main()
