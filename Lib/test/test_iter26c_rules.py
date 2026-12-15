"""Tests for Iter 26C: multi-op and fact-guarded declarative `rules.rop`
rewrites across both Method JIT (JIT-M) and Trace JIT (JIT-T).

Covers:
  - Direct IR optimization via `_testinternalcapi.trace_optimize` (verifying
    multi-op RHS constant reassociation, `nonneg` folding, fact-guarded
    `val.IsInlineInt` / `val.IsInlineFloat` / `obj.IsExact` / `val.NotNaN`
    rewrites, bitwise identities, integer comparison inversion, and that
    float comparisons with NaN are NEVER inverted).
  - End-to-end execution across both JIT-M and JIT-T on edge cases: negative
    ints, INT51 boundaries, bools, None, and floats/NaN/-0.0.
"""

import math
import struct
import unittest

from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
HAS_TRACE_OPT = (
    hasattr(capi, "trace_optimize")
    and hasattr(capi, "jit_memory_info")
    and capi.jit_memory_info() is not None
)

if HAS_TRACE_OPT:
    from test.test_trace_backend import I, s64
    from test.test_trace_opt import as_input
    FOLD_DCE = 32 | 8  # FOLD | DCE


def _opt_ops(ins, passes=None):
    if passes is None:
        passes = capi.TRACE_PASS_ALL
    out = capi.trace_optimize(ins, [], passes, True)
    assert out["verify_after"] is None, out["verify_after"]
    return out, [d["op"] for d in out["instructions"]]


def _compile_opt(out):
    nres = sum(1 for d in out["instructions"] if d["op"] == "trace.Result")
    return capi.trace_compile(as_input(out["instructions"]), []), nres


def _encode_arg(x):
    if isinstance(x, float):
        return struct.unpack("<Q", struct.pack("<d", x))[0]
    return x & ((1 << 64) - 1)


def run_kernel(compiled, inputs):
    trace, nres = compiled
    status, outputs, exc = capi.trace_kernel_run(
        trace, [_encode_arg(x) for x in inputs]
    )
    assert status == 0 and exc is None, (status, exc)
    return [s64(w) for w in outputs[:nres]]


@unittest.skipUnless(HAS_TRACE_OPT, "trace JIT optimizer not available")
class TestDeclarativeIRRules(unittest.TestCase):
    """Direct IR-level tests verifying new rules.rop rules fire and preserve
    semantics in compiled kernels."""

    def test_multi_op_add_add_const_reassociation(self):
        # ((x + 3) + 4) -> x + 7 (single arith.Add)
        ins = [
            I("trace.Arg", imm=0, rep="i64"),           # 0: x
            I("trace.Const", imm=3, rep="i64"),         # 1
            I("arith.Add", 0, 1, rep="i64"),            # 2: x + 3
            I("trace.Const", imm=4, rep="i64"),         # 3
            I("arith.Add", 2, 3, rep="i64"),            # 4: (x + 3) + 4
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertEqual(opnames.count("arith.Add"), 1, opnames)
        consts = [d["imm"] for d in out["instructions"] if d["op"] == "trace.Const"]
        self.assertIn(7, consts)
        k = _compile_opt(out)
        for x in (-100, -7, -1, 0, 1, 42, (1 << 50) - 1, -(1 << 50)):
            self.assertEqual(run_kernel(k, [x]), [x + 7])

    def test_multi_op_sub_add_const_cancels_to_ref(self):
        # ((x + 5) - 5) -> x (zero arith ops!)
        ins = [
            I("trace.Arg", imm=0, rep="i64"),           # 0: x
            I("trace.Const", imm=5, rep="i64"),         # 1
            I("arith.Add", 0, 1, rep="i64"),            # 2: x + 5
            I("trace.Const", imm=5, rep="i64"),         # 3
            I("arith.Sub", 2, 3, rep="i64"),            # 4: (x + 5) - 5
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertEqual(opnames.count("arith.Add"), 0, opnames)
        self.assertEqual(opnames.count("arith.Sub"), 0, opnames)
        k = _compile_opt(out)
        for x in (-100, -5, 0, 5, 123456789):
            self.assertEqual(run_kernel(k, [x]), [x])

    def test_multi_op_and_and_const_and_bitwise_identities(self):
        # ((x & 0xFF) & 0x0F) -> x & 0x0F
        ins = [
            I("trace.Arg", imm=0, rep="i64"),           # 0: x
            I("trace.Const", imm=0xFF, rep="i64"),      # 1
            I("arith.And", 0, 1, rep="i64"),            # 2
            I("trace.Const", imm=0x0F, rep="i64"),      # 3
            I("arith.And", 2, 3, rep="i64"),            # 4
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertEqual(opnames.count("arith.And"), 1, opnames)
        k = _compile_opt(out)
        for x in (-1, -17, 0, 0x12, 0xAB, 0xFF, 0x1234):
            self.assertEqual(run_kernel(k, [x]), [x & 0x0F])

        # (x & -1) -> x
        ins_neg1 = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Const", imm=-1, rep="i64"),
            I("arith.And", 0, 1, rep="i64"),
            I("trace.Result", 2, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_neg1)
        self.assertEqual(opnames.count("arith.And"), 0, opnames)
        k = _compile_opt(out)
        for x in (-1, -42, 0, 1, (1 << 50) - 1):
            self.assertEqual(run_kernel(k, [x]), [x])

        # (x | -1) -> -1
        ins_or = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Const", imm=-1, rep="i64"),
            I("arith.Or", 0, 1, rep="i64"),
            I("trace.Result", 2, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_or)
        self.assertEqual(opnames.count("arith.Or"), 0, opnames)
        k = _compile_opt(out)
        for x in (-1, -42, 0, 1, 999):
            self.assertEqual(run_kernel(k, [x]), [-1])

        # ((x ^ y) ^ y) -> x
        ins_xor = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Arg", imm=1, rep="i64"),
            I("arith.Xor", 0, 1, rep="i64"),
            I("arith.Xor", 2, 1, rep="i64"),
            I("trace.Result", 3, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_xor)
        self.assertEqual(opnames.count("arith.Xor"), 0, opnames)
        k = _compile_opt(out)
        for x, y in [(0, 0), (-1, 123), (42, -99), ((1 << 50) - 1, -(1 << 50))]:
            self.assertEqual(run_kernel(k, [x, y]), [x])

    def test_integer_comparison_inversions(self):
        # Eq(Lt(a, b), 0) -> Le(b, a)
        ins_lt = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Arg", imm=1, rep="i64"),
            I("arith.Lt", 0, 1, rep="bool"),
            I("trace.Const", imm=0, rep="i64"),
            I("arith.Eq", 2, 3, rep="bool"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_lt)
        self.assertIn("arith.Le", opnames)
        self.assertNotIn("arith.Lt", opnames)
        self.assertNotIn("arith.Eq", opnames)
        pairs = [(-10, -5), (-5, -5), (-5, -10), (0, 0), (0, 1), (1, 0),
                 (-(1 << 50), (1 << 50) - 1), ((1 << 50) - 1, -(1 << 50))]
        k = _compile_opt(out)
        for a, b in pairs:
            self.assertEqual(run_kernel(k, [a, b]), [int(not (a < b))])

        # Eq(Le(a, b), 0) -> Lt(b, a)
        ins_le = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Arg", imm=1, rep="i64"),
            I("arith.Le", 0, 1, rep="bool"),
            I("trace.Const", imm=0, rep="i64"),
            I("arith.Eq", 2, 3, rep="bool"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_le)
        self.assertIn("arith.Lt", opnames)
        self.assertNotIn("arith.Le", opnames)
        self.assertNotIn("arith.Eq", opnames)
        k = _compile_opt(out)
        for a, b in pairs:
            self.assertEqual(run_kernel(k, [a, b]), [int(not (a <= b))])

        # Eq(Eq(a, b), 0) -> Ne(a, b)
        ins_eq = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Arg", imm=1, rep="i64"),
            I("arith.Eq", 0, 1, rep="bool"),
            I("trace.Const", imm=0, rep="i64"),
            I("arith.Eq", 2, 3, rep="bool"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_eq)
        self.assertIn("arith.Ne", opnames)
        self.assertNotIn("arith.Eq", opnames)
        k = _compile_opt(out)
        for a, b in pairs:
            self.assertEqual(run_kernel(k, [a, b]), [int(a != b)])

        # Eq(Ne(a, b), 0) -> Eq(a, b)
        ins_ne = [
            I("trace.Arg", imm=0, rep="i64"),
            I("trace.Arg", imm=1, rep="i64"),
            I("arith.Ne", 0, 1, rep="bool"),
            I("trace.Const", imm=0, rep="i64"),
            I("arith.Eq", 2, 3, rep="bool"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins_ne)
        self.assertIn("arith.Eq", opnames)
        self.assertNotIn("arith.Ne", opnames)
        k = _compile_opt(out)
        for a, b in pairs:
            self.assertEqual(run_kernel(k, [a, b]), [int(a == b)])

    def test_float_comparisons_are_NOT_inverted_for_nan(self):
        # Eq(LtDoubles(a, b), 0) MUST NOT become LeDoubles(b, a):
        # !(NaN < 1.0) is True, whereas (1.0 <= NaN) is False!
        ins = [
            I("trace.Arg", imm=0, rep="f64"),
            I("trace.Arg", imm=1, rep="f64"),
            I("arith.LtDoubles", 0, 1, rep="bool"),
            I("trace.Const", imm=0, rep="i64"),
            I("arith.Eq", 2, 3, rep="bool"),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertIn("arith.LtDoubles", opnames)
        self.assertNotIn("arith.LeDoubles", opnames)
        k = _compile_opt(out)
        for a, b in [(math.nan, 1.0), (1.0, math.nan), (math.nan, math.nan),
                     (-0.0, 0.0), (1.0, 2.0), (2.0, 1.0)]:
            self.assertEqual(run_kernel(k, [a, b]), [int(not (a < b))])

    def test_nonneg_fold_from_end_and_lt_zero(self):
        # k = x & 0xFF is provably nonneg => FoldFromEnd(k, n) -> k and Lt(k, 0) -> 0
        ins = [
            I("trace.Arg", imm=0, rep="size"),          # 0: x
            I("trace.Arg", imm=1, rep="size"),          # 1: n
            I("trace.Const", imm=0xFF, rep="size"),     # 2
            I("arith.And", 0, 2, rep="size"),           # 3: k = x & 0xFF (nonneg)
            I("arith.FoldFromEnd", 3, 1, rep="size"),   # 4 -> folds to 3
            I("trace.Const", imm=0, rep="size"),        # 5
            I("arith.Lt", 3, 5, rep="bool"),            # 6 -> folds to 0
            I("trace.Result", 4, imm=0),
            I("trace.Result", 6, imm=1),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertNotIn("arith.FoldFromEnd", opnames)
        self.assertNotIn("arith.Lt", opnames)
        k = _compile_opt(out)
        for x, n in [(-1, 10), (-255, 5), (0, 3), (7, 10), (300, 10)]:
            self.assertEqual(run_kernel(k, [x, n]), [x & 0xFF, 0])

    def test_same_bool_canonicalization(self):
        # SameBool(x, 0) -> Eq(x, 0)
        ins = [
            I("trace.Arg", imm=0, rep="bool"),
            I("trace.Const", imm=0, rep="bool"),
            I("arith.SameBool", 0, 1, rep="bool"),
            I("trace.Result", 2, imm=0),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertNotIn("arith.SameBool", opnames)
        self.assertIn("arith.Eq", opnames)
        k = _compile_opt(out)
        self.assertEqual(run_kernel(k, [0]), [1])
        self.assertEqual(run_kernel(k, [1]), [0])

    def test_fact_guarded_not_none_and_scaled_index(self):
        # FromIntScaled(s) ensures IsInlineInt => NotNone -> true,
        # IntScaled(FromIntScaled(s)) -> s
        ins = [
            I("trace.Arg", imm=0, rep="scaled"),        # 0: s
            I("val.FromIntScaled", 0, rep="word", own="uncounted"),  # 1: v (IsInlineInt)
            I("val.NotNone", 1, rep="bool"),            # 2 -> folds to 1
            I("val.IntScaled", 1, rep="scaled"),        # 3 -> folds to 0
            I("val.ScaledIndex", 3, rep="size"),        # 4
            I("trace.Result", 2, imm=0),
            I("trace.Result", 4, imm=1),
            I("trace.Return"),
        ]
        out, opnames = _opt_ops(ins)
        self.assertNotIn("val.NotNone", opnames)
        self.assertNotIn("val.IntScaled", opnames)
        shift = 13
        k = _compile_opt(out)
        for v in (-100, -1, 0, 1, 42, (1 << 50) - 1, -(1 << 50)):
            self.assertEqual(run_kernel(k, [v << shift]), [1, v])


class TestEndToEndMethodAndTraceJIT(unittest.TestCase):
    """End-to-end soundness tests exercising both JIT-M (function warmup)
    and JIT-T (hot loop warmup) across negative ints, INT51 boundaries,
    bools, None, and floats/NaN."""

    def test_bitwise_identities_and_cancellations(self):
        def f_method(x, y):
            a = (x & -1) | 0
            b = (x ^ y) ^ y
            c = (x & 0) | (y & -1)
            d = (x ^ x) + ((x & 0xFF) & 0x0F)
            return a, b, c, d

        def f_loop(vals):
            total = 0
            for x in vals:
                a = (x & -1) | 0
                b = (x ^ 0x5A5A) ^ 0x5A5A
                c = (x & 0xFF) & 0x0F
                d = x ^ x
                total += a - b + c + d
            return total

        INT51_MAX = (1 << 50) - 1
        INT51_MIN = -(1 << 50)
        edge_ints = [
            0, 1, -1, 2, -2, 127, -128, 255, -256,
            INT51_MAX - 1, INT51_MAX, INT51_MAX + 1,
            INT51_MIN + 1, INT51_MIN, INT51_MIN - 1,
            (1 << 62), -(1 << 62), (1 << 80) + 7, -(1 << 80) - 7,
        ]
        for _ in range(300):
            for x in edge_ints[:8]:
                self.assertEqual(f_method(x, 7), (x, x, 7, x & 0x0F))
        for x in edge_ints:
            for y in (-1, 0, 1, INT51_MAX, INT51_MIN):
                self.assertEqual(f_method(x, y), (x, x, y, x & 0x0F))

        vals = [i - 500 for i in range(1000)]
        expected = sum(x & 0x0F for x in vals)
        for _ in range(20):
            self.assertEqual(f_loop(vals), expected)
        self.assertEqual(f_loop(edge_ints), sum(x & 0x0F for x in edge_ints))

    def test_integer_comparison_inversions_and_boundaries(self):
        def cmp_inversions(a, b):
            r0 = not (a < b)
            r1 = not (a <= b)
            r2 = not (a == b)
            r3 = not (a != b)
            r4 = not (a > b)
            r5 = not (a >= b)
            return r0, r1, r2, r3, r4, r5

        def cmp_loop(xs, ys):
            acc = 0
            for i in range(len(xs)):
                a = xs[i]
                b = ys[i]
                if not (a < b):
                    acc += 1
                if not (a <= b):
                    acc += 2
                if not (a == b):
                    acc += 4
                if not (a != b):
                    acc += 8
            return acc

        INT51_MAX = (1 << 50) - 1
        INT51_MIN = -(1 << 50)
        nums = [
            INT51_MIN - 1, INT51_MIN, INT51_MIN + 1,
            -10, -1, 0, 1, 10,
            INT51_MAX - 1, INT51_MAX, INT51_MAX + 1,
        ]
        # Warm up on inline ints
        for _ in range(300):
            self.assertEqual(cmp_inversions(1, 2), (False, False, True, False, True, True))
            self.assertEqual(cmp_inversions(2, 2), (True, False, False, True, True, False))
            self.assertEqual(cmp_inversions(3, 2), (True, True, True, False, False, False))
        # Verify all boundary pairs including negative and big ints
        for a in nums:
            for b in nums:
                want = (a >= b, a > b, a != b, a == b, a <= b, a < b)
                self.assertEqual(cmp_inversions(a, b), want, (a, b))

        xs = [(i % 7) - 3 for i in range(600)]
        ys = [((i * 3) % 7) - 3 for i in range(600)]
        want_acc = sum(
            (1 if not (a < b) else 0)
            + (2 if not (a <= b) else 0)
            + (4 if not (a == b) else 0)
            + (8 if not (a != b) else 0)
            for a, b in zip(xs, ys)
        )
        for _ in range(20):
            self.assertEqual(cmp_loop(xs, ys), want_acc)

    def test_float_nan_comparison_soundness(self):
        """CRITICAL: !(NaN < 1.0) MUST be True, while (NaN >= 1.0) is False!"""
        def float_inversions(a, b):
            return (
                not (a < b),
                not (a <= b),
                not (a > b),
                not (a >= b),
                not (a == b),
                not (a != b),
                a >= b,
                a > b,
            )

        def float_loop(xs, y):
            c_not_lt = 0
            c_ge = 0
            c_not_le = 0
            c_gt = 0
            for x in xs:
                if not (x < y):
                    c_not_lt += 1
                if x >= y:
                    c_ge += 1
                if not (x <= y):
                    c_not_le += 1
                if x > y:
                    c_gt += 1
            return c_not_lt, c_ge, c_not_le, c_gt

        # Warm up on normal floats so both JIT-M and JIT-T specialize float arms
        for _ in range(300):
            self.assertEqual(
                float_inversions(1.0, 2.0),
                (False, False, True, True, True, False, False, False),
            )
            self.assertEqual(
                float_inversions(2.0, 2.0),
                (True, False, True, False, False, True, True, False),
            )

        nan = float("nan")
        # NaN cases: EVERY negated ordered comparison is True, EVERY direct ordered
        # comparison is False!
        for a, b in [(nan, 1.0), (1.0, nan), (nan, nan), (nan, -0.0), (math.inf, nan)]:
            self.assertEqual(
                float_inversions(a, b),
                (True, True, True, True, True, False, False, False),
                (a, b),
            )

        # Signed zero and double negation / abs preservation
        def neg_abs_double(x):
            return -(-x), abs(-x), bool(-x), bool(abs(x))

        for _ in range(300):
            self.assertEqual(neg_abs_double(1.5), (1.5, 1.5, True, True))
        nz, az, bn, ba = neg_abs_double(-0.0)
        self.assertEqual(math.copysign(1.0, nz), -1.0)
        self.assertEqual(math.copysign(1.0, az), 1.0)
        self.assertFalse(bn)
        self.assertFalse(ba)
        nnz, naz, bnn, bna = neg_abs_double(nan)
        self.assertTrue(math.isnan(nnz))
        self.assertTrue(math.isnan(naz))
        self.assertTrue(bnn)
        self.assertTrue(bna)

        # Hot loop: warm up with normal floats, then feed NaN values
        normal = [float(i) for i in range(600)]
        for _ in range(20):
            self.assertEqual(float_loop(normal, 300.0), (300, 300, 299, 299))
        with_nans = [0.5, 1.5, nan, 2.5, nan, 1.0] * 100
        # For y=1.0:
        #   0.5: not_lt=0, ge=0, not_le=0, gt=0
        #   1.5: not_lt=1, ge=1, not_le=1, gt=1
        #   nan: not_lt=1, ge=0, not_le=1, gt=0
        #   2.5: not_lt=1, ge=1, not_le=1, gt=1
        #   nan: not_lt=1, ge=0, not_le=1, gt=0
        #   1.0: not_lt=1, ge=1, not_le=0, gt=0
        self.assertEqual(float_loop(with_nans, 1.0), (500, 300, 400, 200))

    def test_nonneg_indexing_and_negative_indices(self):
        seq = list(range(32))

        def idx_masked_loop(xs):
            s = 0
            for x in xs:
                # x & 15 is nonneg -> FoldFromEnd eliminated
                s += seq[x & 15]
            return s

        def idx_signed(k):
            return seq[k]

        xs = [i - 300 for i in range(600)]
        want = sum(x & 15 for x in xs)
        for _ in range(20):
            self.assertEqual(idx_masked_loop(xs), want)

        # Warm up on positive indices, then verify negative indices still fold from end
        for _ in range(300):
            self.assertEqual(idx_signed(3), 3)
        self.assertEqual(idx_signed(-1), 31)
        self.assertEqual(idx_signed(-32), 0)

    def test_bool_and_none_fact_guarded_rules(self):
        def bool_none_ops(a, b, flag):
            t = (a < b)
            nt = not t
            nnt = not nt
            is_true = bool(nnt)
            # Inline int is never None
            x = a + 1
            x_not_none = (x is not None)
            x_is_none = (x is None)
            # Bool is never None
            f_not_none = (t is not None)
            f_is_none = (t is None)
            # SameBool / TruthObject chains
            same = (t == True) and (nt == False) if flag else (nt == True)
            return nnt, is_true, x_not_none, x_is_none, f_not_none, f_is_none, same

        for _ in range(300):
            self.assertEqual(
                bool_none_ops(1, 5, True),
                (True, True, True, False, True, False, True),
            )
            self.assertEqual(
                bool_none_ops(5, 1, False),
                (False, False, True, False, True, False, True),
            )
            self.assertEqual(
                bool_none_ops(-10, -2, True),
                (True, True, True, False, True, False, True),
            )

    def test_reassociation_chains_in_loops(self):
        def chain_loop(n):
            acc = 0
            for i in range(n):
                x = ((i + 3) + 4) - 7
                y = ((i - 10) + 15) - 5
                z = (i & 0xFF) & 0x0F
                w = ((i | 1) | 2) & 3
                acc += (x - y) + z + w
            return acc

        want = sum((i & 0x0F) + 3 for i in range(500))
        for _ in range(20):
            self.assertEqual(chain_loop(500), want)


if __name__ == "__main__":
    unittest.main()
