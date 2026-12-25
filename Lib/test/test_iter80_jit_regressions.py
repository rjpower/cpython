"""Regression tests for Iter 80 Method-JIT fixes (Opus Round 29 R29-01/02/03)."""

import gc
import math
import struct
import sys
import unittest


class Iter80JitRegressionTests(unittest.TestCase):

    # ---- R29-01: val.ExactInt must not set MJ_FACT_UNCOUNTED / INT / NUMBER ----

    def test_unary_not_bigint_const_no_leak_or_v66(self):
        # R29-01 exact repro: mortal heap PyLongObject constant in `not (...)`
        def f_neg():
            return not (-(1 << 50) - 1)

        def f_pos():
            return not ((1 << 50) + 1)

        def f_bool():
            return bool(-(1 << 50) - 1)

        c_neg = f_neg.__code__.co_consts[1]
        c_pos = f_pos.__code__.co_consts[1]
        self.assertEqual(c_neg, -(1 << 50) - 1)
        self.assertEqual(c_pos, (1 << 50) + 1)

        # Warm up first so JIT compiles, then verify zero refcount growth.
        for _ in range(3000):
            self.assertIs(f_neg(), False)
            self.assertIs(f_pos(), False)
            self.assertIs(f_bool(), True)

        gc.collect()
        rc_neg_before = sys.getrefcount(c_neg)
        rc_pos_before = sys.getrefcount(c_pos)
        for _ in range(5000):
            self.assertIs(f_neg(), False)
            self.assertIs(f_pos(), False)
            self.assertIs(f_bool(), True)
        gc.collect()
        self.assertEqual(sys.getrefcount(c_neg), rc_neg_before)
        self.assertEqual(sys.getrefcount(c_pos), rc_pos_before)

    def test_exact_int_followed_by_arithmetic_and_isinstance_same_ebb(self):
        # Ensure val.ExactInt does not poison MJ_FACT_INT / MJ_FACT_NUMBER so
        # subsequent ops in the same EBB handle mortal heap bigints accurately.
        big = -(1 << 50) - 1
        big2 = (1 << 65) + 7

        def f(x):
            b = not x
            y = x + 1
            z = int(x)
            is_i = isinstance(x, int)
            return b, y, z, is_i

        for _ in range(5000):
            self.assertEqual(f(big), (False, big + 1, big, True))
            self.assertEqual(f(big2), (False, big2 + 1, big2, True))
            self.assertEqual(f(0), (True, 1, 0, True))
            self.assertEqual(f(42), (False, 43, 42, True))

    def test_nan_float_truth_and_ops_no_leak(self):
        # Verify heap NaN PyFloatObject (with custom payload) is never treated
        # as uncounted or inline float across truth/arithmetic/comparisons.
        payload_nan = struct.unpack("d", struct.pack("Q", 0x7FF8000000001234))[0]
        self.assertTrue(math.isnan(payload_nan))

        def f_not(x):
            return not x

        def f_ops(x):
            b = not x
            eq = (x == x)
            y = x + 1.0
            return b, eq, math.isnan(y), isinstance(x, float)

        for _ in range(3000):
            self.assertIs(f_not(payload_nan), False)
            self.assertEqual(f_ops(payload_nan), (False, False, True, True))
            self.assertEqual(f_ops(1.5), (False, True, False, True))

        gc.collect()
        rc_before = sys.getrefcount(payload_nan)
        for _ in range(5000):
            self.assertIs(f_not(payload_nan), False)
            self.assertEqual(f_ops(payload_nan), (False, False, True, True))
        gc.collect()
        self.assertEqual(sys.getrefcount(payload_nan), rc_before)

    def test_exact_float_int_result_followed_by_inline_check(self):
        # Sibling ebb.c:1202: ops ensuring obj.IsExact(res, float/int) must not
        # falsely mark inline float/int results as MJ_FACT_OBJECT.
        def f(x):
            y = math.sin(x)
            return y + 1.0, isinstance(y, float)

        for _ in range(5000):
            res, is_f = f(0.0)
            self.assertEqual(res, 1.0)
            self.assertIs(is_f, True)

    # ---- R29-02: inline_plan vs inline_vframe BothInlineInt const-fold ----

    def test_inline_vframe_borrowed_cases_unary_neg_const_str(self):
        # R29-02 exact repro: caller-propagated "" folds val.BothInlineInt to 0
        # inside Mode-0 borrowed callee `return -x`.
        def bad(x):
            return -x

        def caller(n):
            c = 0
            for _ in range(n):
                try:
                    bad("")
                except TypeError:
                    c += 1
            return c

        self.assertEqual(caller(5000), 5000)

    def test_inline_vframe_const_fold_unary_and_binary_variants(self):
        def neg(x):
            return -x

        def inv(x):
            return ~x

        def pos(x):
            return +x

        def add(a, b):
            return a + b

        def sub(a, b):
            return a - b

        def caller_const_mismatches():
            errs = 0
            try:
                neg(b"abc")
            except TypeError:
                errs += 1
            try:
                inv("")
            except TypeError:
                errs += 1
            try:
                inv(1.5)
            except TypeError:
                errs += 1
            try:
                pos("")
            except TypeError:
                errs += 1
            try:
                sub("", "")
            except TypeError:
                errs += 1
            s = add("a", "b")
            return errs, s

        def caller_ebb_object_fact(n):
            # Operand is not a literal constant, but carries MJ_FACT_OBJECT
            # from list construction so rules.rop folds val.BothInlineInt -> 0.
            c = 0
            for _ in range(n):
                x = [1]
                try:
                    neg(x)
                except TypeError:
                    c += 1
            return c

        def caller_hot_int_plus_cold_nonint(n):
            tot = 0
            for i in range(n):
                tot += neg(i) + add(i, 1)
            self.assertEqual(add("x", "y"), "xy")
            with self.assertRaises(TypeError):
                neg("")
            return tot

        for _ in range(5000):
            self.assertEqual(caller_const_mismatches(), (5, "ab"))
        self.assertEqual(caller_ebb_object_fact(5000), 5000)
        self.assertEqual(caller_hot_int_plus_cold_nonint(5000), 5000)

    def test_inline_vframe_owned_mode_const_fold_both_inline_int(self):
        # Mode-1 (owned) callee containing a BothInlineInt branch reached with
        # caller-known non-int constants.
        def owned_neg(x):
            t = [x]
            return -t[0]

        def caller(n):
            c = 0
            for _ in range(n):
                try:
                    owned_neg("")
                except TypeError:
                    c += 1
            return c

        self.assertEqual(caller(5000), 5000)

    # ---- R29-03: stage2_temps / guard fixup trampoline V68 word provenance ----

    def test_slice_stage2_temps_v68_observer_fence(self):
        # R29-03 exact repro: mortal slice constant in subscript across
        # MJ_TERM_CASES (drain_after=1) with cold error edge.
        def f(x):
            return x[0:2:1]

        for _ in range(3000):
            self.assertEqual(f(b"xy"), b"xy")
            try:
                f({"k": 1})
            except KeyError:
                pass

    def test_mortal_const_subscript_cases_v68_variants(self):
        # Mortal co_consts (slice, bytes, heap bigint, tuple) used in subscript
        # with both succeeding and raising paths, verifying V68 and refcounts.
        def f_slice2(x):
            return x[0:2]

        def f_bytes_key(x):
            return x[b"hello_world_12345"]

        def f_bigint_key(x):
            return x[(1 << 60) + 123]

        def f_multi_words(x, y):
            a = x[0:2:1]
            b = y[b"hello_world_12345"]
            return a, b

        d_bytes = {b"hello_world_12345": 99}
        d_bigint = {(1 << 60) + 123: 77}
        empty = {}

        for _ in range(3000):
            self.assertEqual(f_slice2(b"xyz"), b"xy")
            try:
                f_slice2(empty)
            except KeyError:
                pass

            self.assertEqual(f_bytes_key(d_bytes), 99)
            try:
                f_bytes_key(empty)
            except KeyError:
                pass

            self.assertEqual(f_bigint_key(d_bigint), 77)
            try:
                f_bigint_key(empty)
            except KeyError:
                pass

            self.assertEqual(f_multi_words(b"abcd", d_bytes), (b"ab", 99))
            try:
                f_multi_words(b"abcd", empty)
            except KeyError:
                pass

        # Verify no refcount leak on mortal co_consts across error edges.
        b_key = b"hello_world_12345"
        for c in f_bytes_key.__code__.co_consts:
            if c == b_key and type(c) is bytes:
                b_const = c
                break
        else:
            b_const = None
        if b_const is not None:
            gc.collect()
            rc_before = sys.getrefcount(b_const)
            for _ in range(2000):
                self.assertEqual(f_bytes_key(d_bytes), 99)
                try:
                    f_bytes_key(empty)
                except KeyError:
                    pass
            gc.collect()
            self.assertEqual(sys.getrefcount(b_const), rc_before)


if __name__ == "__main__":
    unittest.main()
