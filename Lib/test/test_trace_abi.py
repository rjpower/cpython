"""Tests of the trace backend's calling-convention layer: the SysV x86-64
classifier (Python/trace_abi.c) over C signatures given as data, and
kernels that call the test externs (trace.TestArgs7, TestArgs8, TestMixed,
TestStructs) through the call sequence (Python/trace_backend.c), with
stack arguments, a double past the integer registers and structs by value.

A C scalar is ("int", width, signed), ("ptr",), ("f64",) or ("agg", size,
f64_words); a part of a layout is (where, register or slot, class, argument,
word, words).
"""

import ctypes
import platform
import struct
import unittest

from test import test_tools
from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_abi_classify") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")
test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_trace_ops

IS_AARCH64 = platform.machine().lower() in ("aarch64", "arm64")
GPRS = (
    tuple(f"x{i}" for i in range(32)) if IS_AARCH64 else
    ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
     "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15")
)
FPR_PREFIX = "d" if IS_AARCH64 else "xmm"
MASK = (1 << 64) - 1

I8 = ("int", 8, 1)
U8 = ("int", 8, 0)
I4 = ("int", 4, 1)
B1 = ("int", 1, 0)
PTR = ("ptr",)
F64 = ("f64",)


def agg(size, f64_words=0):
    return ("agg", size, f64_words)


def where(part):
    """A part's place: a register's name, ("stack", slot, words), or
    ("memory", word) for a result written through the caller's pointer"""
    kind, n, _cls, _arg, word, words = part
    if kind == "gpr":
        return GPRS[n]
    if kind == "fpr":
        return f"{FPR_PREFIX}{n}"
    if kind == "stack":
        return ("stack", n, words)
    return ("memory", word)


def classify(args, result=()):
    layout = capi.trace_abi_classify((tuple(args), tuple(result)))
    if layout is None:
        return None
    return dict(layout, args=[where(p) for p in layout["args"]],
                result=[where(p) for p in layout["result"]])


class LayoutTests(unittest.TestCase):
    """C ABI layouts of signatures (SysV x86-64 or AAPCS64), as data"""

    def test_scalars(self):
        layout = classify([PTR, I8, I4, B1, F64, PTR], [I8])
        if IS_AARCH64:
            self.assertEqual(layout["args"], ["x0", "x1", "x2", "x3", "d0", "x4"])
            self.assertEqual(layout["result"], ["x0"])
        else:
            self.assertEqual(layout["args"], ["rdi", "rsi", "rdx", "rcx", "xmm0", "r8"])
            self.assertEqual(layout["result"], ["rax"])
        self.assertEqual((layout["slots"], layout["stack_bytes"]), (0, 0))
        self.assertFalse(layout["memory"])

    def test_void_and_double_results(self):
        self.assertEqual(classify([I8])["result"], [])
        self.assertEqual(classify([F64, F64], [F64])["result"], [f"{FPR_PREFIX}0"])

    def test_integers_past_six_take_stack_slots(self):
        if IS_AARCH64:
            regs = [f"x{i}" for i in range(8)]
            for n in (6, 7, 8):
                with self.subTest(n=n):
                    layout = classify([I8] * n, [I8])
                    self.assertEqual(layout["args"], regs[:n])
                    self.assertEqual((layout["slots"], layout["stack_bytes"]), (0, 0))
            return
        regs = ["rdi", "rsi", "rdx", "rcx", "r8", "r9"]
        for n, slots, nbytes in ((6, 0, 0), (7, 1, 16), (8, 2, 16)):
            with self.subTest(n=n):
                layout = classify([I8] * n, [I8])
                want = regs[:n] + [("stack", k, 1) for k in range(n - 6)]
                self.assertEqual(layout["args"], want)
                self.assertEqual((layout["slots"], layout["stack_bytes"]), (slots, nbytes))

    def test_doubles_past_eight_take_stack_slots(self):
        "The double-argument check: past fp7 a double takes a stack slot"
        g0 = "x0" if IS_AARCH64 else "rdi"
        layout = classify([F64] * 7 + [I8], [F64])
        self.assertEqual(layout["args"], [f"{FPR_PREFIX}{k}" for k in range(7)] + [g0])
        # Three pairs of doubles take fp0-5
        layout = classify([agg(16, 0b11)] * 3 + [F64, I8, F64, F64])
        self.assertEqual(layout["args"],
                         [f"{FPR_PREFIX}{k}" for k in range(7)] +
                         [g0, f"{FPR_PREFIX}7", ("stack", 0, 1)])
        self.assertEqual(layout["stack_bytes"], 16)

    def test_classes_are_counted_apart(self):
        "Doubles keep their registers while integers fill theirs, in argument order"
        layout = classify([I8, F64, *[I8] * 6], [F64])
        if IS_AARCH64:
            self.assertEqual(layout["args"],
                             ["x0", "d0", "x1", "x2", "x3", "x4", "x5", "x6"])
            self.assertEqual(layout["result"], ["d0"])
        else:
            self.assertEqual(layout["args"], ["rdi", "xmm0", "rsi", "rdx", "rcx", "r8", "r9",
                                              ("stack", 0, 1)])
            self.assertEqual(layout["result"], ["xmm0"])

    def test_pair_results(self):
        if IS_AARCH64:
            cases = (([I8, U8], ["x0", "x1"]),
                     ([I8, F64], ["x0", "x1"]),
                     ([F64, I8], ["x0", "x1"]),
                     ([F64, F64], ["d0", "d1"]),
                     ([I4, I8], ["x0", "x1"]))
            arg0 = ["x0"]
        else:
            cases = (([I8, U8], ["rax", "rdx"]),
                     ([I8, F64], ["rax", "xmm0"]),
                     ([F64, I8], ["xmm0", "rax"]),
                     ([F64, F64], ["xmm0", "xmm1"]),
                     ([I4, I8], ["rax", "rdx"]))
            arg0 = ["rdi"]
        for result, want in cases:
            with self.subTest(result=result):
                layout = classify([PTR], result)
                self.assertEqual(layout["result"], want)
                self.assertEqual(layout["args"], arg0)
                self.assertFalse(layout["memory"])

    def test_three_word_result_in_memory(self):
        "A result over two words: written through caller's hidden sret pointer"
        layout = classify([PTR, I8], [PTR, PTR, I8])
        self.assertTrue(layout["memory"])
        self.assertEqual(layout["result"], [("memory", 0), ("memory", 1), ("memory", 2)])
        self.assertEqual(layout["args"], ["x0", "x1"] if IS_AARCH64 else ["rsi", "rdx"])

    def test_structs_in_registers(self):
        if IS_AARCH64:
            cases = ((8, 0, ["x0"]), (8, 1, ["d0"]),
                     (16, 0, ["x0", "x1"]), (16, 0b10, ["x0", "x1"]),
                     (16, 0b01, ["x0", "x1"]), (16, 0b11, ["d0", "d1"]),
                     (12, 0, ["x0", "x1"]))
            next_gprs = ["x0", "x1", "x2"]
        else:
            cases = ((8, 0, ["rdi"]), (8, 1, ["xmm0"]),
                     (16, 0, ["rdi", "rsi"]), (16, 0b10, ["rdi", "xmm0"]),
                     (16, 0b01, ["xmm0", "rdi"]), (16, 0b11, ["xmm0", "xmm1"]),
                     (12, 0, ["rdi", "rsi"]))
            next_gprs = ["rdi", "rsi", "rdx"]
        for size, f64, want in cases:
            with self.subTest(size=size, f64=f64):
                parts = capi.trace_abi_classify(((agg(size, f64), I8), (I8,)))["args"]
                self.assertEqual([where(p) for p in parts[:-1]], want)
                self.assertEqual([(p[3], p[4]) for p in parts[:-1]],
                                 [(0, w) for w in range(len(want))])
                self.assertEqual(parts[-1][3], 1)
                ngpr = sum(not r.startswith(FPR_PREFIX) for r in want)
                self.assertEqual(where(parts[-1]), next_gprs[ngpr])

    def test_struct_that_does_not_fit_goes_to_memory(self):
        if IS_AARCH64:
            # AAPCS64: 1 GPR left -> 16B struct spills to stack and sets NGRN=8
            layout = classify([I8] * 7 + [agg(16)], [I8])
            self.assertEqual(layout["args"],
                             [f"x{i}" for i in range(7)] + [("stack", 0, 2)])
            self.assertEqual((layout["slots"], layout["stack_bytes"]), (2, 16))
            # HFA of 2 doubles with 0 FPRs left spills to stack; GPRs stay free
            layout = classify([agg(16, 0b11)] * 4 + [agg(16, 0b11), I8])
            self.assertEqual(layout["args"][8:], [("stack", 0, 2), "x0"])
            return
        """Two integer eightbytes with one integer register left: the whole
        struct takes stack slots, and the next integer still takes the
        register"""
        layout = classify([I8] * 5 + [agg(16), I8], [I8])
        self.assertEqual(layout["args"], ["rdi", "rsi", "rdx", "rcx", "r8",
                                          ("stack", 0, 2), "r9"])
        self.assertEqual((layout["slots"], layout["stack_bytes"]), (2, 16))
        # A mixed pair needs one of each: with no double register left it
        # goes to memory too
        layout = classify([agg(16, 0b11)] * 4 + [agg(16, 0b10), I8])
        self.assertEqual(layout["args"][8:], [("stack", 0, 2), "rdi"])

    def test_large_struct_in_the_outgoing_area(self):
        layout = classify([PTR, agg(32), I8, agg(24, 0b111)], [I8])
        if IS_AARCH64:
            # agg(32) passed by pointer in x1; agg(24, 0b111) is a 3-double HFA
            self.assertEqual(layout["args"], ["x0", "x1", "x2", "d0", "d1", "d2"])
            self.assertEqual((layout["slots"], layout["stack_bytes"]), (0, 0))
        else:
            self.assertEqual(layout["args"], ["rdi", ("stack", 0, 4), "rsi", ("stack", 4, 3)])
            self.assertEqual((layout["slots"], layout["stack_bytes"]), (7, 64))

    def test_refused(self):
        self.assertIsNone(classify([agg(0)]))
        self.assertIsNone(classify([I8], [I8, I8, agg(8)]))
        with self.assertRaises(ValueError):
            classify([I8] * 9)


class OpSignatureTests(unittest.TestCase):
    """The C signatures of the op table: what the backend calls"""

    @classmethod
    def setUpClass(cls):
        program = rop_check.load(sorted(rop_check.ROP_DIR.rglob("*.rop")))
        cls.entries = rop_trace_ops.table(program)[0]

    def called(self):
        return [e for e in self.entries if e.lowering is rop_trace_ops.Lowering.CALL]

    def test_calls_take_their_c_functions_signatures(self):
        """Each called op's layout is its C function's: an argument per
        operand, then the result area's address for an out parameter that
        is not its slot; a result of three words in memory, else in rax,
        rdx or xmm0"""
        for e in self.called():
            with self.subTest(op=e.name):
                layout = classify_op(e.name)
                self.assertIsNotNone(layout)
                nargs = len(e.args) + (e.out_kind is rop_trace_ops.OutKind.AREA)
                self.assertEqual(len({p[3] for p in capi.trace_abi_classify(e.name)["args"]}),
                                 nargs)
                if layout["memory"]:
                    self.assertEqual(layout["result"], [("memory", 0), ("memory", 1),
                                                        ("memory", 2)])
                else:
                    allowed = {"x0", "x1", "d0", "d1"} if IS_AARCH64 else {"rax", "rdx", "xmm0"}
                    self.assertLessEqual(set(layout["result"]), allowed)

    def test_results(self):
        if IS_AARCH64:
            self.assertEqual(classify_op("val.IsNone")["result"], ["x0"])
            self.assertEqual(classify_op("arith.FloatPower")["result"], ["x0", "x1"])
            self.assertEqual(classify_op("obj.OpenIter")["result"], ["x0", "x1"])
        else:
            self.assertEqual(classify_op("val.IsNone")["result"], ["rax"])
            self.assertEqual(classify_op("arith.FloatPower")["result"], ["rax", "xmm0"])
            self.assertEqual(classify_op("obj.OpenIter")["result"], ["rax", "rdx"])
        self.assertTrue(classify_op("obj.TupleSpan")["memory"])
        self.assertEqual(classify_op("own.RetireFrame")["result"], [])

    def test_rows_over_six_integer_arguments(self):
        """The rows that take seven or eight integer arguments: the extra
        ones go to the outgoing area on x86-64, or stay in x6-x7 on AAPCS64"""
        stacked = {}
        for e in self.called():
            if not e.test_only and not e.structs:
                layout = classify_op(e.name)
                if layout["slots"]:
                    stacked[e.name] = layout["slots"]
        if IS_AARCH64:
            self.assertEqual(stacked, {})
        else:
            self.assertEqual(len(stacked), 10, stacked)
            self.assertLessEqual(set(stacked.values()), {1, 2})

    def test_recipes_by_value_in_the_outgoing_area(self):
        """A recipe operand, held in a slot, is passed by value: over two
        words, so its words go to the outgoing area (SysV) or by pointer (AAPCS64)"""
        rows = {e.name: e for e in self.called() if e.structs}
        self.assertEqual(len(rows), 9, sorted(rows))
        for name, e in rows.items():
            with self.subTest(op=name):
                layout = capi.trace_abi_classify(name)
                k = e.structs.bit_length() - 1
                part = next(p for p in layout["args"] if p[3] == k)
                self.assertEqual(part[0], "gpr" if IS_AARCH64 else "stack")
                self.assertEqual(part[5], 4)

    def test_struct_by_value(self):
        layout = classify_op("trace.TestStructs")
        if IS_AARCH64:
            self.assertEqual(layout["args"], ["x0", "x1", "x2",
                                              "x3", "x4", "x5", "x6", "x7",
                                              ("stack", 0, 1)])
            self.assertEqual(layout["stack_bytes"], 16)
        else:
            self.assertEqual(layout["args"], ["rdi", "xmm0", ("stack", 0, 4),
                                              "rsi", "rdx", "rcx", "r8", "r9", ("stack", 4, 1)])
            self.assertEqual(layout["stack_bytes"], 48)


def classify_op(name):
    layout = capi.trace_abi_classify(name)
    if layout is None:
        return None
    return dict(layout, args=[where(p) for p in layout["args"]],
                result=[where(p) for p in layout["result"]])


def I(op, *args, **kw):
    "One instruction"
    return dict(op=op, args=args, **kw)


def kernel(ins, snaps=()):
    return capi.trace_compile(ins, list(snaps))


def run_kernel(trace, *inputs):
    return capi.trace_kernel_run(trace, list(inputs))


def s64(w):
    w &= MASK
    return w - (1 << 64) if w >> 63 else w


def f64(bits):
    return struct.unpack("<d", struct.pack("<Q", bits & MASK))[0]


def args7(*a):
    return sum((k + 1) * v for k, v in enumerate(a))


def wrap(v):
    return s64(v)


class Pair(ctypes.Structure):
    _fields_ = [("i", ctypes.c_int64), ("x", ctypes.c_double)]


class Quad(ctypes.Structure):
    _fields_ = [("w", ctypes.c_int64 * 4)]


VALUES = ((0, 0, 0, 0, 0, 0, 0, 0), (1, 2, 3, 4, 5, 6, 7, 8),
          (-1, 1 << 40, -(1 << 33), 7, 0x7fffffff, -3, 11, 1 << 62),
          (9, 8, 7, 6, 5, 4, 3, 2))


class KernelTests(unittest.TestCase):
    """Kernels calling the test externs"""

    def straight(self, op, reps):
        "out[0] = op(in[0], ..., in[n - 1])"
        ins = [I("trace.Arg", imm=k, rep=r) for k, r in enumerate(reps)]
        ins += [I(op, *range(len(reps))), I("trace.Result", len(reps), imm=0),
                I("trace.Return")]
        return kernel(ins)

    def test_seven_and_eight_integers(self):
        for op, n in (("trace.TestArgs7", 7), ("trace.TestArgs8", 8)):
            t = self.straight(op, ["i64"] * n)
            for values in VALUES:
                with self.subTest(op=op, values=values):
                    status, out, exc = run_kernel(t, *values[:n])
                    self.assertEqual((status, exc), (0, None))
                    self.assertEqual(s64(out[0]), wrap(args7(*values[:n])))

    def test_a_double_past_the_integer_registers(self):
        t = self.straight("trace.TestMixed", ["i64", "f64"] + ["i64"] * 6)
        for values, x in zip(VALUES, (0.0, 1.5, -2.25, 1e10)):
            with self.subTest(values=values, x=x):
                ints = values[:7]
                status, out, _ = run_kernel(t, ints[0], x, *ints[1:])
                self.assertEqual(status, 0)
                self.assertEqual(f64(out[0]), x * 0.5 + float(args7(*ints)))

    def test_structs_by_value(self):
        "A pair in rdi and xmm0, a quad in the outgoing area, six integers"
        t = self.straight("trace.TestStructs", ["ptr", "ptr"] + ["i64"] * 6)
        for values, (i, x) in zip(VALUES, ((0, 0.0), (5, 2.25), (-7, -1.5), (1 << 40, 8.0))):
            with self.subTest(values=values):
                pair = Pair(i, x)
                quad = Quad((ctypes.c_int64 * 4)(*values[4:8]))
                ints = values[:6]
                status, out, _ = run_kernel(t, ctypes.addressof(pair), ctypes.addressof(quad),
                                            *ints)
                self.assertEqual(status, 0)
                want = (i + int(x * 4.0) + 3 * values[4] + 5 * values[5] + 7 * values[6]
                        + 11 * values[7] + 13 * args7(*ints, 0))
                self.assertEqual(s64(out[0]), wrap(want))

    def test_calls_in_a_loop(self):
        """out[0] = the sum over i < n of TestArgs8(i, in[1..7]): the call's
        arguments come from a phi, the loop's inputs and a constant, its
        stack arguments are stored on every iteration"""
        ins = [I("trace.Arg", imm=k, rep="i64") for k in range(8)]    # 0..7; 0 is n
        ins += [I("trace.Const", imm=0, rep="i64"),                    # 8
                I("trace.Const", imm=1, rep="i64"),                    # 9
                I("trace.Loop")]                                       # 10
        ins += [I("trace.Phi", 8, 18),                                 # 11 i
                I("trace.Phi", 8, 17),                                 # 12 acc
                I("trace.Result", 12, imm=0),                          # 13
                I("arith.Lt", 11, 0),                                  # 14
                I("trace.Guard", 14, snap=0),                          # 15
                I("trace.TestArgs8", 11, 1, 2, 3, 4, 5, 6, 9),         # 16
                I("arith.Add", 12, 16),                                # 17 acc'
                I("arith.Add", 11, 9)]                                 # 18 i'
        t = kernel(ins, [dict(word=0)])
        for n, rest in ((0, VALUES[1][1:]), (1, VALUES[1][1:]), (10, VALUES[2][1:]),
                        (100, VALUES[3][1:])):
            with self.subTest(n=n):
                status, out, _ = run_kernel(t, n, *rest[:7])
                self.assertEqual(status, 1)
                want = sum(args7(i, *rest[:6]) + 8 for i in range(n))
                self.assertEqual(s64(out[0]), wrap(want))

    def test_spilled_arguments(self):
        """More live values than registers across the call: the arguments
        come from spill slots and callee-saved registers, in reverse order"""
        n = 8
        ins = [I("trace.Arg", imm=k, rep="i64") for k in range(n)]    # 0..7
        ins.append(I("trace.Const", imm=100, rep="i64"))              # 8
        vs = []
        for k in range(n):
            ins.append(I("arith.Add", k, 8))
            vs.append(len(ins) - 1)
        extra = []
        for k in range(12):
            ins.append(I("arith.Add", vs[k % n], vs[(k + 3) % n]))
            extra.append(len(ins) - 1)
        ins.append(I("trace.TestArgs8", *reversed(vs)))
        acc = len(ins) - 1
        for e in extra:
            ins.append(I("arith.Add", acc, e))
            acc = len(ins) - 1
        ins += [I("trace.Result", acc, imm=0), I("trace.Return")]
        t = kernel(ins)
        for values in VALUES:
            with self.subTest(values=values):
                v = [a + 100 for a in values]
                want = args7(*reversed(v[1:])) + 8 * v[0]
                want += sum(v[k % n] + v[(k + 3) % n] for k in range(12))
                status, out, _ = run_kernel(t, *values)
                self.assertEqual(status, 0)
                self.assertEqual(s64(out[0]), wrap(want))

    def test_kernel_ops_are_test_only(self):
        for name in ("trace.TestArgs7", "trace.TestArgs8", "trace.TestMixed",
                     "trace.TestStructs"):
            with self.subTest(op=name):
                self.assertEqual(capi.trace_op(name)[:2], ("call", 1))


if __name__ == "__main__":
    unittest.main()
