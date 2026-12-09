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
    res = script_helper.assert_python_ok(
        "-X",
        f"method_dump={dump}",
        "-c",
        textwrap.dedent(code),
        PYTHON_JIT=jit,
        PYTHON_TRACE=trace,
        __isolated=False,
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
            any("use_slotted " in l and "pea_tuples=0" in l for l in lines),
            f"Slotted should NOT be sunk:\n{err}",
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


if __name__ == "__main__":
    unittest.main()
