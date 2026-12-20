"""Tests of the tracing JIT's backend: the trace IR and its verifier
(Python/trace_ir.c), the backend (Python/trace_backend.c, the allocator
Python/trace_alloc.c and the x86-64 target Python/trace_x64.c) and the exits
(Python/trace_exit.c).

Traces are built by hand through _testinternalcapi (trace_compile).  A
kernel is the frameless test form, int fn(in, out), with trace.Arg,
trace.Result and trace.Return; a frame trace is entered from a function's
backward jump in its baseline unit (trace_run) and leaves through its exits
into the evaluator or, under PYTHON_JIT=always, the unit.
"""

import itertools
import math
import os
import random
import sys
import textwrap
import unittest

from test import support, test_tools
from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_compile") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")
test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_differential
    import rop_eval
    import rop_machine
    import rop_jit_ops
    from rop_catalog import Scalar
    from rop_eval import Cases
    from rop_model import HandleType, ScalarType, WrapType

PROGRAM = rop_check.load(rop_check.source_files())
HARNESS = rop_differential.Harness(capi, PROGRAM)
K = HARNESS.cx.k
SHIFT = K("Py_INT_SHIFT")
MASK = (1 << 64) - 1
INT51 = 1 << 50


def I(op, *args, **kw):
    "One instruction"
    return dict(op=op, args=args, **kw)


def s64(w):
    w &= MASK
    return w - (1 << 64) if w >> 63 else w


def kernel(ins, snaps=()):
    return capi.trace_compile(ins, list(snaps))


def run_kernel(trace, *inputs):
    status, outputs, exc = capi.trace_kernel_run(trace, list(inputs))
    return status, outputs, exc


def f64(bits):
    import struct
    return struct.unpack("<d", struct.pack("<Q", bits & MASK))[0]


class GeneratorTests(unittest.TestCase):
    def test_machine_rows_are_declared_consistently(self):
        self.assertEqual(rop_machine.check(PROGRAM), ())

    def test_kernel_ops_are_test_only(self):
        for name in ("trace.Arg", "trace.Result", "trace.Return"):
            with self.subTest(op=name):
                self.assertEqual(capi.trace_op(name)[1], 1)
        self.assertEqual(capi.trace_op("trace.Guard")[1], 0)

    def test_table_matches_the_generator(self):
        entries, _, _ = rop_jit_ops.table(PROGRAM)
        for e in entries:
            with self.subTest(op=e.name):
                info = capi.trace_op(e.name)
                self.assertIsNotNone(info)
                self.assertEqual(info[0], e.lowering.name.lower())


# The backend verifies a trace before it compiles it in an assert build only;
# capi.trace_verify refuses the same traces in every build.
VERIFIES_IN_COMPILE = unittest.skipUnless(
    hasattr(capi, "honesty_run"), "the backend verifies in an assert build")


class VerifierTests(unittest.TestCase):
    def refuse(self, ins, snaps=(), kernel=True):
        msg = capi.trace_verify(ins, list(snaps), kernel)
        self.assertIsNotNone(msg)
        return msg

    def test_accepts_a_loop(self):
        self.assertIsNone(capi.trace_verify(INT_LOOP, [dict(word=0)], True))

    def test_refuses_a_call_that_runs_python_or_polls(self):
        """A row that runs Python or polls is called out of line only after a
        trace.Flush: the dirty homes would be read"""
        refused = 0
        for name, x in sorted(PROGRAM.externs.items()):
            info = capi.trace_op(name)
            if info is None or info[0] != "call" or not info[4] & (32 | 64):
                continue
            nargs = len(info[2])
            args = [I("trace.Const", imm=0, rep=r if r != "any" else "i64")
                    for r in info[2]]
            ins = args + [I(name,
                            *range(nargs), snap=0),
                          I("trace.Return")]
            with self.subTest(row=name):
                msg = self.refuse(ins, [dict(word=0)])
                self.assertIn("reads the frame with no trace.Flush before it", msg)
            refused += 1
        self.assertGreater(refused, 10)

    @VERIFIES_IN_COMPILE
    def test_refuses_kernel_ops_in_a_frame_trace(self):
        ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Return")]
        self.assertIsNone(capi.trace_verify(ins, [], True))
        self.assertIn("test-only", self.refuse(ins, kernel=False))
        def f():
            pass
        with self.assertRaisesRegex(ValueError, "test-only"):
            capi.trace_compile(ins, [], f.__code__, 0)

    def test_refuses_frame_ops_in_a_kernel(self):
        for op in ("trace.Frame", "trace.Thread"):
            with self.subTest(op=op):
                self.assertIn("needs a frame", self.refuse([I(op), I("trace.Return")]))

    @VERIFIES_IN_COMPILE
    def test_refuses_a_home_of_a_frame_the_snapshot_lacks(self):
        def f():
            a = 1
        ins = [I("trace.Frame"), I("trace.Const", imm=S, rep="scaled"),
               I("trace.Exit", snap=0)]
        snaps = [dict(word=0, homes=[(0, 1, 1)])]
        with self.assertRaisesRegex(ValueError, "names no frame of its snapshot"):
            capi.trace_compile(ins, snaps, f.__code__, 0)
        snaps = [dict(word=0, homes=[(0, 1)])]
        capi.trace_compile(ins, snaps, f.__code__, 0)

    @VERIFIES_IN_COMPILE
    def test_refuses_a_frame_trace_snapshot_without_its_root(self):
        def f():
            pass
        ins = [I("trace.Exit", snap=0)]
        with self.assertRaisesRegex(ValueError, "a snapshot of 0 frames"):
            capi.trace_compile(ins, [dict(word=0)], f.__code__, 0)

    def test_refuses_a_close_of_a_borrow(self):
        ins = [I("trace.Arg", imm=0, rep="word", own="owned"),
               I("trace.Arg", imm=1, rep="word", own="borrowed", keeper=0),
               I("own.Close", 1, snap=0),
               I("trace.Return")]
        self.assertIn("borrow", self.refuse(ins, [dict(word=0)]))

    def test_refuses_a_guard_without_a_snapshot(self):
        ins = [I("trace.Const", imm=1, rep="bool"), I("trace.Guard", 0),
               I("trace.Return")]
        self.refuse(ins)

    def test_refuses_an_operand_defined_later(self):
        ins = [I("arith.Add", 1, 1), I("trace.Const", imm=1), I("trace.Return")]
        self.refuse(ins)

    def test_refuses_an_out_of_bounds_keeper(self):
        for bad_keeper in (0, 1, 65523):
            ins = [
                I("trace.Arg", imm=0, rep="word", own="borrowed", keeper=bad_keeper),
                I("trace.Return"),
            ]
            with self.subTest(keeper=bad_keeper):
                msg = self.refuse(ins)
                self.assertIn("keeper", msg)

    def test_too_many_instructions(self):
        "A value is 16 bits: a trace of more than 65,535 instructions fails"
        ins = [I("trace.Const", imm=0)] * 65_536 + [I("trace.Return")]
        with self.assertRaises(ValueError):
            capi.trace_compile(ins, [])


# A counted loop: out[0] = sum(range(in[0]))
INT_LOOP = [
    I("trace.Arg", imm=0, rep="i64"),          # 0 n
    I("trace.Const", imm=0, rep="i64"),        # 1
    I("trace.Const", imm=1, rep="i64"),        # 2
    I("trace.Loop"),                           # 3
    I("trace.Phi", 1, 9),                      # 4 i
    I("trace.Phi", 1, 10),                     # 5 total
    I("trace.Result", 5, imm=0),               # 6
    I("arith.Lt", 4, 0),                       # 7
    I("trace.Guard", 7, snap=0),               # 8
    I("arith.Add", 4, 2),                      # 9
    I("arith.Add", 5, 4),                      # 10
]


class KernelTests(unittest.TestCase):
    def test_counted_int_loop(self):
        t = kernel(INT_LOOP, [dict(word=0)])
        for n in (0, 1, 2, 7, 1000):
            status, out, _ = run_kernel(t, n)
            self.assertEqual(status, 1)         # exit 0
            self.assertEqual(out[0], sum(range(n)))

    def test_as_double_lowers_by_facts(self):
        """val.AsDouble of a word whose facts prove an inline float is the
        decode alone, with no int branch; of an inline number it keeps the
        branch (jit.md 4.6)"""
        def build(test, as_double):
            # out[0] = the double of in[0], or 0.0; test guards in[0] first
            ins = [I("trace.Arg", imm=0, rep="word"),
                   I(test, 0, 0),
                   I("trace.Guard", 1, snap=0),
                   I("val.AsDouble", 0) if as_double
                   else I("trace.Const", imm=0.0, rep="f64"),
                   I("trace.Result", 3, imm=0),
                   I("trace.Return")]
            t = kernel(ins, [dict(word=0)])
            return t, capi.trace_code_info(t)["size"]

        sizes = {}
        for test in ("val.BothInlineFloat", "val.FloatOperands"):
            t, with_unbox = build(test, True)
            _, without = build(test, False)
            sizes[test] = with_unbox - without
            for x in (1.5, -0.0, math.inf, -1e-310):
                with self.subTest(test=test, x=x):
                    status, out, _ = run_kernel(t, HARNESS.float_word(x))
                    self.assertEqual(status, 0)
                    self.assertEqual(f64(out[0]), x)
                    self.assertEqual(math.copysign(1, f64(out[0])), math.copysign(1, x))
        # The int branch alone is a compare, two jumps, two shifts and a
        # conversion
        self.assertLess(sizes["val.BothInlineFloat"] + 20, sizes["val.FloatOperands"], sizes)

    def test_doubles_in_xmm(self):
        "A loop carrying a double: out[0] = x added n times, as bits"
        ins = [
            I("trace.Arg", imm=0, rep="i64"),          # 0 n
            I("trace.Arg", imm=1, rep="f64"),          # 1 x
            I("trace.Const", imm=0.0, rep="f64"),      # 2
            I("trace.Const", imm=0, rep="i64"),        # 3
            I("trace.Const", imm=1, rep="i64"),        # 4
            I("trace.Loop"),                           # 5
            I("trace.Phi", 3, 11),                     # 6 i
            I("trace.Phi", 2, 12),                     # 7 acc
            I("trace.Result", 7, imm=0),               # 8
            I("arith.Lt", 6, 0),                       # 9
            I("trace.Guard", 9, snap=0),               # 10
            I("arith.Add", 6, 4),                      # 11
            I("arith.AddDoubles", 7, 1),               # 12
        ]
        t = kernel(ins, [dict(word=0)])
        for n, x in ((0, 1.5), (3, 0.25), (100, -2.5), (10, math.inf)):
            want = 0.0
            for _ in range(n):
                want += x
            status, out, _ = run_kernel(t, n, x)
            self.assertEqual(status, 1)
            self.assertEqual(f64(out[0]), want)

    def test_list_items_with_dup_and_close(self):
        """A loop over a list's items: each item is loaded, duplicated and
        closed again; out[0] counts the items that are the marker"""
        marker = object()
        items = [marker, 1, marker, "x", 2.5, marker, None] * 5
        before = sys.getrefcount(marker)
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                     # 0 list
            I("trace.Arg", imm=1, rep="word",
              own="borrowed", keeper=0),                           # 1 marker
            I("obj.LoadField", 0, field="List.size"),             # 2 size
            I("trace.Const", imm=0, rep="size"),                  # 3
            I("trace.Const", imm=1, rep="size"),                  # 4
            I("trace.Loop"),                                      # 5
            I("trace.Phi", 3, 15),                                # 6 i
            I("trace.Phi", 3, 16),                                # 7 count
            I("trace.Result", 7, imm=0),                          # 8
            I("arith.Lt", 6, 2),                                  # 9
            I("trace.Guard", 9, snap=0),                          # 10
            I("obj.LoadField", 0, 6, field="List.items",
              own="borrowed", keeper=0),                           # 11 item
            I("own.Dup", 11, own="owned"),                        # 12
            I("val.Same", 12, 1),                                 # 13
            I("own.Close", 12, snap=0),                           # 14
            I("arith.Add", 6, 4),                                 # 15
            I("arith.Add", 7, 13),                                # 16
        ]
        t = kernel(ins, [dict(word=0)])
        for _ in range(3):
            status, out, _ = run_kernel(t, id(items), HARNESS.object_word(marker))
            self.assertEqual(status, 1)
            self.assertEqual(out[0], items.count(marker))
        self.assertEqual(sys.getrefcount(marker), before)

    def test_dup_of_a_value_that_dies_there(self):
        """own.Dup of a borrow whose interval ends at the dup, in each
        caller-saved register in turn: out[0] is the duplicate's word.  In
        a build that counts references the dup is a call, which clobbers
        the operand's register"""
        item = object()
        items = [item]
        before = sys.getrefcount(item)
        for nfill in range(8):
            with self.subTest(fillers=nfill):
                # The fillers live until after the load, so the item takes
                # the register after theirs; their sum outlives the dup
                ins = [I("trace.Arg", imm=0, rep="ptr")]
                ins += [I("trace.Arg", imm=1 + f, rep="i64") for f in range(nfill)]
                ins += [I("trace.Const", imm=0, rep="size"),
                        I("obj.LoadField", 0, nfill + 1, field="List.items",
                          own="borrowed", keeper=0)]
                item_ref = len(ins) - 1
                acc = 1 if nfill else None
                for f in range(2, nfill + 1):
                    ins.append(I("arith.Add", acc, f))
                    acc = len(ins) - 1
                ins.append(I("own.Dup", item_ref, own="owned"))
                dup = len(ins) - 1
                ins.append(I("trace.Result", dup, imm=0))
                if acc is not None:
                    ins.append(I("trace.Result", acc, imm=1))
                ins += [I("own.Close", dup, snap=0), I("trace.Return")]
                t = kernel(ins, [dict(word=0)])
                fills = [3 * f + 1 for f in range(nfill)]
                status, out, exc = run_kernel(t, id(items), *fills)
                self.assertEqual((status, exc), (0, None))
                self.assertEqual(out[0], HARNESS.object_word(item))
                if nfill:
                    self.assertEqual(out[1], sum(fills))
                self.assertEqual(sys.getrefcount(item), before)

    def test_leaf_called_out_of_line(self):
        """A loop calling a row's C function, arith.BoxI64, which allocates;
        the loop's values stay live across the call, and own.Close of the
        new int deallocates it through the close's cold path"""
        ins = [
            I("trace.Arg", imm=0, rep="i64"),                      # 0 n
            I("trace.Const", imm=0, rep="i64"),                    # 1
            I("trace.Const", imm=1, rep="i64"),                    # 2
            I("trace.Const", imm=2**60, rep="i64"),                # 3
            I("trace.Loop"),                                       # 4
            I("trace.Phi", 1, 13),                                 # 5 i
            I("trace.Phi", 1, 14),                                 # 6 count
            I("trace.Result", 6, imm=0),                           # 7
            I("arith.Lt", 5, 0),                                   # 8
            I("trace.Guard", 8, snap=0),                           # 9
            I("arith.Add", 5, 3),                                  # 10
            I("arith.BoxI64", 10, imm=0, snap=0, own="owned"),  # 11
            I("own.Close", 11, snap=0),                            # 12
            I("arith.Add", 5, 2),                                  # 13
            I("arith.Add", 6, 2),                                  # 14
        ]
        t = kernel(ins, [dict(word=0)])
        run_kernel(t, 100)
        blocks = sys.getallocatedblocks()
        for n in (0, 1, 1000):
            status, out, exc = run_kernel(t, n)
            self.assertEqual((status, out[0], exc), (1, n, None))
        self.assertLess(abs(sys.getallocatedblocks() - blocks), 20)


class AllocationTests(unittest.TestCase):
    """More values than registers: spills, cycles of the backedge's moves,
    and values live across calls"""

    def live_sum(self, n):
        """out[0] = n * (in[0] + 1): n values are live until the sum"""
        ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Const", imm=1, rep="i64")]
        ins += [I("arith.Add", 0, 1) for _ in range(n)]
        acc = 2
        for v in range(3, 2 + n):
            ins.append(I("arith.Add", acc, v))
            acc = len(ins) - 1
        return ins + [I("trace.Result", acc, imm=0), I("trace.Return")]

    def test_spill_slots_are_reused(self):
        """out[0] = 40 * 30 * (in[0] + 1): in 40 rounds, 30 values are live
        together and then summed, so each round reuses the last one's slots"""
        ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Const", imm=1, rep="i64"),
               I("trace.Const", imm=0, rep="i64")]
        total = 2
        for _ in range(40):
            first = len(ins)
            ins += [I("arith.Add", 0, 1) for _ in range(30)]
            acc = first
            for v in range(first + 1, first + 30):
                ins.append(I("arith.Add", acc, v))
                acc = len(ins) - 1
            ins.append(I("arith.Add", total, acc))
            total = len(ins) - 1
        ins += [I("trace.Result", total, imm=0), I("trace.Return")]
        t = kernel(ins)
        self.assertEqual(run_kernel(t, 4)[1][0], 40 * 30 * 5)

    def test_spill_frame_is_bounded_by_max_frame(self):
        t = kernel(self.live_sum(100))
        self.assertEqual(run_kernel(t, 4)[1][0], 100 * 5)
        # > 4 KiB frame: exercises stack-probe prologue without OverflowError
        t_large = kernel(self.live_sum(700))
        self.assertGreater(capi.trace_code_info(t_large)["frame_size"], 4096)
        self.assertEqual(run_kernel(t_large, 4)[1][0], 700 * 5)
        with self.assertRaisesRegex(OverflowError, "the frame is .* bytes"):
            kernel(self.live_sum(8500))

    def test_large_slot_frame_stack_probe(self):
        """Kernel traces with trace.Slot allocations above 4 KiB (both
        unrolled <= 16 KiB and looped > 16 KiB stack probes) compile, run,
        return and exit cleanly; frames above 64 KiB raise OverflowError."""
        for nslots, slot_size in ((6, 1024), (24, 1024)):
            with self.subTest(nslots=nslots, slot_size=slot_size):
                ins = [
                    I("trace.Arg", imm=0, rep="i64"),           # 0 flag
                    I("trace.Arg", imm=1, rep="size"),          # 1 x
                    I("trace.Const", imm=0, rep="i64"),         # 2
                ]
                slot_refs = []
                for _ in range(nslots):
                    slot_refs.append(len(ins))
                    ins.append(I("trace.Slot", imm=slot_size, rep="ptr"))
                # Verify first and last slots are zeroed and live on stack
                first_load = len(ins)
                ins.append(I("obj.LoadField", slot_refs[0], field="List.size"))
                last_load = len(ins)
                ins.append(I("obj.LoadField", slot_refs[-1], field="List.size"))
                sum0 = len(ins)
                ins.append(I("arith.Add", 1, first_load))
                sum1 = len(ins)
                ins.append(I("arith.Add", sum0, last_load))
                ins.append(I("trace.Result", sum1, imm=0))
                cmp_ref = len(ins)
                ins.append(I("arith.Ne", 0, 2))
                ins.append(I("trace.Guard", cmp_ref, snap=0))
                ins.append(I("trace.Return"))
                t = kernel(ins, [dict(word=0)])
                info = capi.trace_code_info(t)
                self.assertGreater(info["frame_size"], nslots * slot_size)
                # Returning path (flag != 0)
                status, out, exc = run_kernel(t, 1, 42)
                self.assertEqual((status, out[0], exc), (0, 42, None))
                # Exiting path (flag == 0)
                status, out, exc = run_kernel(t, 0, 99)
                self.assertEqual((status, out[0], exc), (1, 99, None))

        # Exceeding 64 KiB frame limit still raises OverflowError
        too_big = [I("trace.Slot", imm=1024, rep="ptr") for _ in range(65)]
        too_big.append(I("trace.Return"))
        with self.assertRaisesRegex(OverflowError, "the frame is .* bytes"):
            kernel(too_big)

    def test_shift_of_spilled_operands(self):
        """Both operands of a shift by a variable count are spilled: 30
        values that end sooner take the registers, then out[0] = in[0] <<
        in[1] (and >>), with the count through cl"""
        for op, want in (("arith.Shl", lambda a, b: a << b),
                         ("arith.Shr", lambda a, b: a >> b)):
            with self.subTest(op=op):
                ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Arg", imm=1, rep="i64"),
                       I("trace.Const", imm=1, rep="i64")]
                ins += [I("arith.Add", 0, 2) for _ in range(30)]
                acc = 3
                for v in range(4, 33):
                    ins.append(I("arith.Add", acc, v))
                    acc = len(ins) - 1
                ins += [I(op, 0, 1), I("trace.Result", len(ins), imm=0),
                        I("trace.Result", acc, imm=1), I("trace.Return")]
                t = kernel(ins)
                for a, b in ((3, 5), (0x1234, 7), (1 << 40, 9)):
                    out = run_kernel(t, a, b)[1]
                    self.assertEqual((out[0], out[1]), (want(a, b), 30 * (a + 1)))

    def test_gpr_rotation(self):
        "14 integers rotate each iteration: a cycle of moves through spills"
        m = 14
        ins = [I("trace.Arg", imm=k, rep="i64") for k in range(m)]   # 0..13
        ins += [I("trace.Arg", imm=m, rep="i64"),                     # 14 n
                I("trace.Const", imm=0, rep="i64"),                   # 15
                I("trace.Const", imm=1, rep="i64"),                   # 16
                I("trace.Loop")]                                      # 17
        phis = list(range(18, 18 + m))
        counter = 18 + m
        ins += [I("trace.Phi", k, phis[(k + 1) % m]) for k in range(m)]
        inc = counter + 3 + m
        ins += [I("trace.Phi", 15, inc)]
        ins += [I("trace.Result", phis[k], imm=k) for k in range(m)]
        ins += [I("arith.Lt", counter, 14), I("trace.Guard", len(ins), snap=0),
                I("arith.Add", counter, 16)]
        self.assertEqual(ins[inc]["op"], "arith.Add")
        t = kernel(ins, [dict(word=0)])
        args = [1000 + 7 * k for k in range(m)]
        for n in (0, 1, 5, 14, 33):
            status, out, _ = run_kernel(t, *args, n)
            self.assertEqual(status, 1)
            self.assertEqual(list(out[:m]), [args[(k + n) % m] for k in range(m)])

    def test_doubles_live_across_calls(self):
        """15 doubles rotate while each iteration calls a row's C function:
        every double crosses the call, so none keeps a register"""
        m = 15
        ins = [I("trace.Arg", imm=k, rep="f64") for k in range(m)]   # 0..14
        ins += [I("trace.Const", imm=0.5, rep="f64"),                 # 15 acc0
                I("trace.Const", imm=0, rep="i64"),                   # 16
                I("trace.Const", imm=1, rep="i64"),                   # 17
                I("trace.Const", imm=0, rep="i64"),                   # 18
                I("trace.Const", imm=3, rep="i64"),                   # 19 n
                I("trace.Loop")]                                      # 20
        phis = list(range(21, 21 + m))
        acc, counter = 21 + m, 22 + m
        call, inc = counter + 1 + m + 3, counter + 1 + m + 4
        ins += [I("trace.Phi", k, phis[(k + 1) % m]) for k in range(m)]
        ins += [I("trace.Phi", 15, call), I("trace.Phi", 16, inc)]
        ins += [I("trace.Result", phis[k], imm=k) for k in range(m)]
        ins += [I("trace.Result", acc, imm=m),
                I("arith.Lt", counter, 19),
                I("trace.Guard", counter + 1 + m + 1, snap=0),
                I("arith.FloatPower", acc, phis[0], imm=0, snap=0),
                I("arith.Add", counter, 17)]
        self.assertEqual(ins[call]["op"], "arith.FloatPower")
        t = kernel(ins, [dict(word=0)])
        args = [1.5 * k - 4 for k in range(m)]
        status, out, _ = run_kernel(t, *args)
        self.assertEqual(status, 1)
        n = 3
        self.assertEqual([f64(w) for w in out[:m]], [args[(k + n) % m] for k in range(m)])
        x = PROGRAM.externs["arith.FloatPower"]
        want = 0.5
        for k in range(n):
            want = HARNESS.leaves.call(x, [want, args[k]])[1][0]
        self.assertNotEqual(want, 0.5)
        self.assertEqual(f64(out[m]), want)


class RegisterManagerTests(unittest.TestCase):
    """Values that cross calls keep a slot and take registers in holds;
    constants take no location; fixed registers (Python/trace_alloc.c)"""

    def power(self, x, y):
        return HARNESS.leaves.call(PROGRAM.externs["arith.FloatPower"], [x, y])[1][0]

    def test_doubles_used_around_calls(self):
        """Doubles cross two calls and are used several times in each
        stretch between them"""
        ins = [I("trace.Arg", imm=0, rep="f64"),                 # 0 a
               I("trace.Arg", imm=1, rep="f64"),                 # 1 b
               I("arith.AddDoubles", 0, 1),                      # 2 c = a + b
               I("arith.MulDoubles", 2, 2),                      # 3 c * c
               I("arith.SubDoubles", 3, 0),                      # 4 d = c * c - a
               I("arith.FloatPower", 2, 1, imm=0, snap=0),       # 5 p = c ** b
               I("arith.AddDoubles", 5, 2),                      # 6 p + c
               I("arith.MulDoubles", 6, 0),                      # 7 (p + c) * a
               I("arith.SubDoubles", 7, 1),                      # 8 ... - b
               I("arith.AddDoubles", 8, 4),                      # 9 ... + d
               I("arith.FloatPower", 9, 1, imm=0, snap=0),       # 10 q
               I("arith.AddDoubles", 10, 2),                     # 11 q + c
               I("arith.MulDoubles", 4, 0),                      # 12 d * a
               I("trace.Result", 11, imm=0),
               I("trace.Result", 2, imm=1),
               I("trace.Result", 12, imm=2),
               I("trace.Return")]
        t = kernel(ins, [dict(word=0)])
        for a, b in ((1.5, 2.0), (0.25, 3.0), (2.0, 0.5)):
            with self.subTest(a=a, b=b):
                c = a + b
                d = c * c - a
                q = self.power((self.power(c, b) + c) * a - b + d, b)
                status, out, _ = run_kernel(t, a, b)
                self.assertEqual(status, 0)
                self.assertEqual([f64(w) for w in out[:3]], [q + c, c, d * a])

    def test_constants_at_uses(self):
        """Constants of every size, as immediates, loaded at their uses and
        moved to phis and call arguments"""
        big = 0x123456789A
        ins = [I("trace.Arg", imm=0, rep="i64"),                 # 0 n
               I("trace.Const", imm=0, rep="i64"),               # 1
               I("trace.Const", imm=big, rep="i64"),             # 2
               I("trace.Const", imm=1.25, rep="f64"),            # 3
               I("trace.Const", imm=0.5, rep="f64"),             # 4
               I("trace.Const", imm=1, rep="i64"),               # 5
               I("trace.Loop"),                                  # 6
               I("trace.Phi", 1, 14),                            # 7 i
               I("trace.Phi", 2, 15),                            # 8 w
               I("trace.Phi", 3, 17),                            # 9 x
               I("trace.Result", 8, imm=0),                      # 10
               I("trace.Result", 9, imm=1),                      # 11
               I("arith.Lt", 7, 0),                              # 12
               I("trace.Guard", 12, snap=0),                     # 13
               I("arith.Add", 7, 5),                             # 14 i + 1
               I("arith.Add", 8, 2),                             # 15 w + big
               I("arith.FloatPower", 9, 4, imm=0, snap=0),       # 16 x ** 0.5
               I("arith.AddDoubles", 16, 3)]                     # 17 + 1.25
        t = kernel(ins, [dict(word=0)])
        for n in (0, 1, 4):
            with self.subTest(n=n):
                w, x = big, 1.25
                for _ in range(n):
                    w, x = w + big, self.power(x, 0.5) + 1.25
                status, out, _ = run_kernel(t, n)
                self.assertEqual(status, 1)
                self.assertEqual((out[0], f64(out[1])), (w, x))

    def test_fixed_registers_with_live_values(self):
        """idiv and shifts by a count in cl while more values than registers
        live across them: none of those is in rax, rcx or rdx"""
        m = 16
        ins = [I("trace.Arg", imm=0, rep="scaled"),              # 0 a
               I("trace.Arg", imm=1, rep="scaled"),              # 1 b
               I("trace.Arg", imm=2, rep="i64"),                 # 2 base
               I("trace.Arg", imm=3, rep="i64"),                 # 3 count
               I("trace.Const", imm=1, rep="i64")]               # 4
        live = []
        for _ in range(m):
            ins.append(I("arith.Add", live[-1] if live else 2, 4))
            live.append(len(ins) - 1)
        ops = [I("arith.FloorDivChecked", 0, 1, imm=0, snap=0),
               I("arith.ModScaled", 0, 1, imm=0, snap=0),
               I("arith.LshiftChecked", 0, 1, imm=0, snap=0),
               I("arith.RshiftScaled", 0, 1, imm=0, snap=0),
               I("arith.Shl", 2, 3),
               I("arith.Shr", 2, 3)]
        results = []
        for op in ops:
            ins.append(op)
            results.append(len(ins) - 1)
        acc = live[0]
        for v in live[1:]:
            ins.append(I("arith.Add", acc, v))
            acc = len(ins) - 1
        for k, r in enumerate(results + [acc]):
            ins.append(I("trace.Result", r, imm=k))
        ins.append(I("trace.Return"))
        t = kernel(ins, [dict(word=0)])
        for a, b, base, count in ((100, 7, 3, 5), (-100, 7, -9, 2), (13, 3, 1 << 40, 9),
                                  (-5, 3, 77, 0)):
            with self.subTest(a=a, b=b, base=base, count=count):
                status, out, _ = run_kernel(t, a << SHIFT, b << SHIFT, base, count)
                self.assertEqual(status, 0)
                self.assertEqual([s64(w) for w in out[:len(ops) + 1]],
                                 [(a // b) << SHIFT, (a % b) << SHIFT, (a << b) << SHIFT,
                                  (a >> b) << SHIFT, s64(base << count), base >> count,
                                  m * base + m * (m + 1) // 2])


class FieldTests(unittest.TestCase):
    """Every declared field's offset and size is the build's, and obj.LoadField
    and obj.StoreField reach it with its width and signedness"""

    PATTERN = 0x8899AABBCCDDEEFF
    VALUE = 0x1122334455667788

    def fields(self):
        for path in sorted(HARNESS.build.offsets):
            info = capi.trace_field(path)
            if info is not None:
                yield path, info

    def test_offsets_are_the_builds(self):
        n = 0
        for path, (offset, size, shape, rep, signed, owned) in self.fields():
            with self.subTest(field=path):
                self.assertEqual(offset, HARNESS.build.offsets[path])
                if shape == "scalar":
                    self.assertEqual(size, HARNESS.build.sizes[path])
            n += 1
        self.assertGreater(n, 50)

    @staticmethod
    def extend(v, size, signed):
        v &= (1 << 8 * size) - 1
        if signed and v >> (8 * size - 1):
            v -= 1 << 8 * size
        return v & MASK

    def test_scalar_loads_and_stores(self):
        import ctypes
        checked = 0
        for path, (offset, size, shape, rep, signed, owned) in self.fields():
            if shape != "scalar" or rep in ("f64", "any", "none"):
                continue
            buf = ctypes.create_string_buffer(offset + 24)
            base = ctypes.addressof(buf)
            pattern = self.PATTERN & ((1 << 8 * size) - 1)
            buf[offset:offset + size] = pattern.to_bytes(size, "little")
            load = kernel([I("trace.Arg", imm=0, rep="ptr"),
                           I("obj.LoadField", 0, field=path),
                           I("trace.Result", 1, imm=0),
                           I("trace.Return")])
            with self.subTest(field=path, op="load"):
                self.assertEqual(run_kernel(load, base)[1][0],
                                 self.extend(pattern, size, signed))
            store = [I("trace.Arg", imm=0, rep="ptr"),
                     I("trace.Arg", imm=1, rep=rep),
                     I("obj.StoreField", 0, 1, field=path)]
            if owned:
                store.append(I("trace.Result", 2, imm=0))
            store.append(I("trace.Return"))
            status, out, _ = run_kernel(kernel(store), base, self.VALUE)
            with self.subTest(field=path, op="store"):
                value = self.VALUE & ((1 << 8 * size) - 1)
                self.assertEqual(buf[offset:offset + size], value.to_bytes(size, "little"))
                self.assertEqual(buf[offset + size:offset + size + 8], bytes(8))
                if owned:
                    self.assertEqual(out[0], pattern)
            checked += 1
        self.assertGreater(checked, 40)

    def test_array_elements(self):
        "A pointed array's and an inline array's elements, by constant and by index"
        import ctypes
        checked = 0
        for path, (offset, size, shape, rep, signed, owned) in self.fields():
            if shape == "scalar" or rep in ("f64", "any", "none") or size not in (1, 2, 4, 8):
                continue
            elems = ctypes.create_string_buffer(8 * size + 8)
            obj = ctypes.create_string_buffer(offset + 8 * size + 8)
            array = ctypes.addressof(elems) if shape == "pointed" else ctypes.addressof(obj) + offset
            if shape == "pointed":
                obj[offset:offset + 8] = array.to_bytes(8, "little")
            data = (ctypes.c_char * (8 * size)).from_address(array)
            for i in range(8):
                data[i * size:(i + 1) * size] = ((0x80 + i) * 0x0101010101010101 & (
                    (1 << 8 * size) - 1)).to_bytes(size, "little")
            ins = [I("trace.Arg", imm=0, rep="ptr"),
                   I("trace.Arg", imm=1, rep="size"),
                   I("obj.LoadField", 0, field=path, imm=3),
                   I("obj.LoadField", 0, 1, field=path),
                   I("obj.LoadField", 0, field=path, imm=-1),
                   I("trace.Result", 2, imm=0),
                   I("trace.Result", 3, imm=1),
                   I("trace.Result", 4, imm=2),
                   I("obj.StoreField", 0, 1, 2, field=path),
                   I("trace.Return")]
            status, out, _ = run_kernel(kernel(ins), ctypes.addressof(obj), 5)
            elem = lambda i: self.extend((0x80 + i) * 0x0101010101010101, size, signed)
            with self.subTest(field=path):
                self.assertEqual(out[0], elem(3))
                self.assertEqual(out[1], elem(5))
                self.assertEqual(out[2], array)
                # Element 5 now holds element 3's value
                self.assertEqual(data[5 * size:6 * size], data[3 * size:4 * size])
            checked += 1
        self.assertGreater(checked, 2)


def is_tagged_index(w):
    return 0 <= w - K("Py_INDEX_BASE") < 1 << 48


# Preconditions that a row's C function asserts and its declaration does not
# state as requires
UNDECLARED = {"val.UntagIndex": is_tagged_index,
              "val.FromInlineInt": lambda v: -INT51 <= v < INT51,
              "val.ScaleInt": lambda v: -INT51 <= v < INT51}


def raw_word(t, v):
    "The word of a pool value of type t, as the kernel's input"
    if isinstance(t, ScalarType) and t.scalar is Scalar.F64:
        return float(v)
    return int(v) & MASK


# The called rows that the pools drive: their C functions take any word of
# their parameters' types, or state what they require
CALLED = (
    'arith.BoxFloat', 'arith.BoxI64', 'arith.ConcatText', 'arith.FloatPower',
    'arith.MultiplyWide', 'call.NotPyCallableEx',
    'call.NotPythonCallable', 'call.PyCallableEx', 'frame.GoesBack',
    'obj.DictAssignSlot', 'obj.DictFirstProbe', 'obj.DictSubscriptSlot',
    'obj.ExactAnyDict', 'obj.ExactAnySet',
    'obj.ExactGeneratorIter', 'obj.ExactRangeIter', 'obj.ExactSequence',
    'obj.GeneratorReceiver', 'obj.HasIternextValue', 'obj.IterByIndex', 'obj.IterSelf',
    'obj.SuperBuiltinReady', 'val.ExactInt',
    'val.IntNonzero', 'val.IsNone', 'val.StrNonempty',
    'math.AtanDouble', 'math.ExpDouble',
    'math.IsFiniteDouble', 'math.Log2Double', 'math.LogDouble', 'math.SinDouble',
)


class LoweringTests(unittest.TestCase):
    """Every machine lowering, and the out-of-line path, against the row's C
    function in the build on the reference evaluator's pools"""

    def words(self):
        keep = self.keep = []

        def obj(o):
            keep.append(o)
            return HARNESS.object_word(o)

        rng = random.Random(5)
        return [
            0, *(HARNESS.int_word(i) for i in (0, 1, -1, 5, 2**49, -2**50)),
            *(HARNESS.float_word(f) for f in (0.0, -0.0, 1.5, 1e300, math.inf)),
            obj([1]), obj((1,)), obj("s"), obj(2**70), obj(math.nan), obj(None),
            obj(True), obj(False), obj({}), obj(object()),
            *((rng.getrandbits(48) | 0xFFF3 << 48) for _ in range(3)),
            *(K("Py_INDEX_BASE") | (i & ((1 << 48) - 1)) for i in (0, 1, 5, 2**40, -1)),
        ]

    def pool(self, t, words):
        if isinstance(t, WrapType):
            return words
        if isinstance(t, HandleType):
            return [w for w in words if w]
        if not isinstance(t, ScalarType):
            return None
        return {
            Scalar.Bool: [False, True],
            Scalar.F64: [0.0, -0.0, 1.5, -2.5, 1e300, math.inf, math.nan],
            # Overflow, a zero divisor, negative counts and counts past the width
            Scalar.Scaled51: [i << SHIFT for i in (0, 1, -1, -7, 5, 13, 51, 63, 64, 2**49,
                                                   -2**50, INT51 - 1, -INT51)],
            Scalar.Size: [-1, 0, 1, 5, 2**40],
            Scalar.I64: [0, 1, -1, 5, 2**62, -2**63],
        }.get(t.scalar)

    def kernel_for(self, name, x, case):
        info = capi.trace_op(name)
        reps = [r if r != "any" else "i64" for r in info[2]]
        ins = [I("trace.Arg", imm=k, rep=r) for k, r in enumerate(reps)]
        n = len(ins)
        ins.append(I(name, *range(n), imm=case, snap=0))
        payload = info[3][case]
        if payload != "none":
            ins.append(I("trace.Result", n, imm=0))
        ins.append(I("trace.Return"))
        return kernel(ins, [dict(word=0)])

    def check_row(self, name, x, cases_to_follow):
        words = self.words()
        wired = [p for p in x.params if not rop_eval.is_unwired(p.type)]
        pools = [self.pool(p.type, words) for p in wired]
        if any(p is None for p in pools):
            return False
        traces = {c: self.kernel_for(name, x, c) for c in cases_to_follow}
        checked = 0
        for args in itertools.product(*pools):
            if not rop_eval.requires_hold(HARNESS.cx, x, list(args)):
                continue
            if name in UNDECLARED and not UNDECLARED[name](*args):
                continue
            want = HARNESS.leaves.call(x, list(args))
            capi.rop_take_exception()
            inputs = [raw_word(p.type, a) for p, a in zip(wired, args)]
            for c, t in traces.items():
                status, out, exc = run_kernel(t, *inputs)
                if isinstance(x.result, Cases):
                    case = x.result.cases[c]
                    followed = want[0] == case.name
                    with self.subTest(row=name, args=args, case=case.name):
                        self.assertEqual(status == 0, followed, (want, status))
                        if followed and case.params:
                            self.compare(case.params[0].type, want[1][0], out[0])
                else:
                    with self.subTest(row=name, args=args):
                        self.assertEqual(status, 0)
                        self.compare(x.result.type, want[1][0], out[0])
            checked += 1
        self.assertGreater(checked, 0, name)
        return True

    def compare(self, t, want, word):
        "The C function's payload and the trace's, an object by its value"
        if (isinstance(t, HandleType) and t.handle.name == "O"
                and 0 < want < 1 << 48 and 0 < word < 1 << 48):
            want, got = capi.trace_take_word(want), capi.trace_take_word(word)
        else:
            got = rop_eval.from_word(t, word)
        self.assertTrue(LoweringTests.same(want, got), f"C {want!r}, trace {got!r}")

    @staticmethod
    def same(a, b):
        if isinstance(a, float) and isinstance(b, float):
            return a == b and math.copysign(1, a) == math.copysign(1, b) or (
                math.isnan(a) and math.isnan(b))
        return a == b

    def test_machine_lowerings(self):
        checked = []
        for name in sorted(rop_jit_ops.machine_ops(PROGRAM)):
            x = PROGRAM.externs.get(name)
            # obj.ListEnsureRoom / obj.ListPlaceItem take a raw Obj<List>
            # pointer (with ListPlaceItem writing past ob_size) and
            # obj.AsciiCharAt takes a raw Obj<Unicode> pointer + in-bounds
            # Size; all three are exercised in trace/method tests.
            if x is None or not HARNESS.leaves.has(x) or name in (
                "obj.ListEnsureRoom", "obj.ListPlaceItem", "obj.AsciiCharAt",
            ):
                continue
            with self.subTest(op=name):
                self.assertTrue(self.check_row(name, x, [0]), name)
            checked.append(name)
        # Every val and arith row the backend lowers in machine code
        self.assertGreaterEqual(len(checked), 43, checked)
        self.assertLessEqual({"arith.FoldFromEnd", "val.CursorIsVacant", "arith.FloorDivChecked",
                              "arith.ModScaled", "arith.LshiftChecked", "arith.RshiftScaled"},
                             set(checked))

    def test_out_of_line_rows(self):
        "The out-of-line path, following each case of rows with cases"
        checked = []
        for row in ("arith.BoxI64", "arith.BoxFloat", "val.IsNone", "arith.AbsChecked"):
            x = PROGRAM.externs[row]
            ncases = len(x.result.cases) if isinstance(x.result, Cases) else 1
            name = row
            with self.subTest(row=row):
                if self.check_row(name, x, range(ncases)):
                    checked.append(row)
        self.assertEqual(len(checked), 4, checked)

    def test_direct_calls(self):
        """Rows called under their C functions' own signatures, each case
        followed: scalar and narrow results, two-word results, an out
        parameter in the result area (obj.DictFirstProbe) and a case's
        index with its payload (arith.FloatPower)"""
        for row in CALLED:
            x = PROGRAM.externs[row]
            self.assertEqual(capi.trace_op(row)[0], "call", row)
            ncases = len(x.result.cases) if isinstance(x.result, Cases) else 1
            with self.subTest(row=row):
                self.assertTrue(self.check_row(row, x, range(ncases)), row)

    def span_kernel(self, row, rep, case):
        ins = [I("trace.Arg", imm=0, rep=rep), I("trace.Arg", imm=1, rep="size"),
               I(row, 0, 1, imm=case, snap=0)]
        if capi.trace_op(row)[3][case] != "none":
            ins.append(I("trace.Result", 2, imm=0))
        ins.append(I("trace.Return"))
        return kernel(ins, [dict(word=0)])

    def test_spans_in_both_cases(self):
        """A span comes back in three words, by value (a result in memory)
        or through an out parameter in the result area; its hold (the
        second word) tells the case that holds its container from the one
        that holds nothing"""
        t = tuple(range(20))
        items = id(t) + tuple.__basicsize__
        word = HARNESS.object_word(t)
        # obj.TupleSpan: the tuple's own items, nothing held
        follow, held = (self.span_kernel("obj.TupleSpan", "ptr", c) for c in (0, 1))
        status, out, _ = run_kernel(follow, id(t), 20)
        self.assertEqual((status, out[0]), (0, items))
        self.assertEqual(run_kernel(held, id(t), 20)[0], 1)
        # obj.TupleItemsHeld: held by a count of the tuple, the payload
        follow, declared = (self.span_kernel("obj.TupleItemsHeld", "word", c) for c in (1, 0))
        count = sys.getrefcount(t)
        status, out, _ = run_kernel(follow, word, 20)
        self.assertEqual(status, 0)
        self.assertEqual(sys.getrefcount(t), count + 1)
        self.assertIs(capi.trace_take_word(out[0]), t)
        self.assertEqual(sys.getrefcount(t), count)
        # The case not followed holds an owner, which the exit drops
        for _ in range(100):
            self.assertEqual(run_kernel(declared, word, 20)[0], 1)
        self.assertEqual(sys.getrefcount(t), count)
        # obj.ListCopyItems: through its out parameter, a copy it holds
        items17 = [object() for _ in range(17)]
        word = HARNESS.object_word(items17)
        held, changed, ok = (self.span_kernel("obj.ListCopyItems", "word", c) for c in (3, 1, 0))
        status, out, _ = run_kernel(held, word, 17)
        self.assertEqual(status, 0)
        self.assertEqual(capi.trace_take_word(out[0]), tuple(items17))
        self.assertEqual(run_kernel(held, word, 16)[0], 1)
        self.assertEqual(run_kernel(changed, word, 16)[0], 0)
        self.assertEqual(run_kernel(changed, word, 17)[0], 1)
        count = sys.getrefcount(items17[0])
        for _ in range(100):
            self.assertEqual(run_kernel(ok, word, 17)[0], 1)
        self.assertEqual(sys.getrefcount(items17[0]), count)

    def test_narrow_result_with_dirty_upper_bits(self):
        """trace.TestBoolDirty's C function returns a bool in al with the
        rest of rax set: the payload is extended from its width and a case
        is tested at it"""
        ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.TestBoolDirty", 0),
               I("trace.Result", 1, imm=0), I("trace.Return")]
        t = kernel(ins)
        for a, want in ((0, 0), (1, 1), (-1, 1), (1 << 40, 1)):
            with self.subTest(a=a):
                status, out, _ = run_kernel(t, a)
                self.assertEqual((status, out[0]), (0, want))
        for case in (0, 1):
            ins = [I("trace.Arg", imm=0, rep="i64"),
                   I("trace.TestBoolCases", 0, imm=case, snap=0), I("trace.Return")]
            t = kernel(ins, [dict(word=0)])
            for a in (0, 1, 1 << 40):
                with self.subTest(case=case, a=a):
                    self.assertEqual(run_kernel(t, a)[0] == 0, (a != 0) == (case == 0))

    @unittest.skipUnless(hasattr(capi, "honesty_run"), "honesty scopes need an assert build")
    def test_a_call_runs_under_its_honesty_scope(self):
        """A trace sets each extern call's honesty scope (pycore_honesty.h)
        around it: trace.TestDishonest allocates when its operand is not 0,
        which its scope forbids; the scope ends with the call"""
        code = textwrap.dedent("""
            import _testinternalcapi as capi
            ins = [dict(op="trace.Arg", args=(), imm=0, rep="i64"),
                   dict(op="trace.TestDishonest", args=(0,)),
                   dict(op="trace.Result", args=(1,), imm=0), dict(op="trace.Return", args=())]
            t = capi.trace_compile(ins, [])
            status, out, _ = capi.trace_kernel_run(t, [0])
            assert (status, out[0]) == (0, 0)
            print([object() for _ in range(3)] and "honest", flush=True)
            capi.trace_kernel_run(t, [1])
        """)
        rc, out, err = script_helper.assert_python_failure("-c", code, PYTHONHONESTY="")
        self.assertIn(b"honest", out)
        self.assertIn(b"dishonest extern trace.TestDishonest", err)

    def test_unfollowed_owner_is_dropped(self):
        """A row that takes a case the trace does not follow leaves through
        the guard, and the exit closes that case's owner"""
        ins = [I("trace.Arg", imm=0, rep="i64"),
               I("arith.BoxI64", 0, imm=1, snap=0),
               I("trace.Return")]
        t = kernel(ins, [dict(word=0)])
        run_kernel(t, 2**62)
        blocks = sys.getallocatedblocks()
        for _ in range(1000):
            self.assertEqual(run_kernel(t, 2**62)[0], 1)
        self.assertLess(abs(sys.getallocatedblocks() - blocks), 20)

    def test_truth_object_of_a_constant_invert(self):
        true, false = HARNESS.object_word(True), HARNESS.object_word(False)
        for invert in (0, 1):
            ins = [I("trace.Arg", imm=0, rep="bool"),
                   I("trace.Const", imm=invert, rep="bool"),
                   I("val.TruthObject", 0, 1), I("trace.Result", 2, imm=0),
                   I("trace.Return")]
            t = kernel(ins)
            for test in (0, 1):
                with self.subTest(test=test, invert=invert):
                    status, out, _ = run_kernel(t, test)
                    self.assertEqual(status, 0)
                    self.assertEqual(out[0], true if test != invert else false)

    def binary(self, op, a, b, const):
        ins = [I("trace.Arg", imm=0, rep="i64")]
        if const:
            ins.append(I("trace.Const", imm=b, rep="i64"))
        else:
            ins.append(I("trace.Arg", imm=1, rep="i64"))
        ins += [I(op, 0, 1), I("trace.Result", 2, imm=0), I("trace.Return")]
        status, out, _ = run_kernel(kernel(ins), a, b)
        self.assertEqual(status, 0)
        return out[0]

    def test_builtin_arithmetic(self):
        models = {
            "arith.Add": lambda a, b: a + b,
            "arith.Sub": lambda a, b: a - b,
            "arith.Mul": lambda a, b: a * b,
            "arith.And": lambda a, b: a & b,
            "arith.Or": lambda a, b: a | b,
            "arith.Xor": lambda a, b: a ^ b,
            "arith.Shl": lambda a, b: a << b,
            "arith.Shr": lambda a, b: a >> b,
            "arith.Eq": lambda a, b: int(a == b),
            "arith.Ne": lambda a, b: int(a != b),
            "arith.Lt": lambda a, b: int(a < b),
            "arith.Le": lambda a, b: int(a <= b),
            "arith.LtU": lambda a, b: int((a & MASK) < (b & MASK)),
        }
        values = [0, 1, -1, 3, 13, 63, 2**31 - 1, -2**31, 2**40 + 5, -2**63, 2**63 - 1]
        for op, model in models.items():
            for a in values:
                for b in values:
                    if op in ("arith.Shl", "arith.Shr") and not 0 <= b < 64:
                        continue
                    for const in (False, True):
                        with self.subTest(op=op, a=a, b=b, const=const):
                            self.assertEqual(self.binary(op, a, b, const),
                                             model(a, b) & MASK)


# Frame traces.  h's loop counts i up to n; the trace enters at the backward
# jump, runs the loop, and its exits write i and a, which the function
# returns.
def h(n, obj, x):
    i = 0
    a = None
    while i < n:
        i += 1
    return i, a


def words_of(func):
    for _ in range(3):
        func(3, None, 1.0)
    words = [w[0] for w in capi.get_ir(func.__code__, True)]
    head = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
    add = next(k for k, w in enumerate(words) if w.startswith("Binary."))
    jump = next(k for k, w in enumerate(words) if w.startswith("Jump."))
    return head, add, jump


SLOT = {name: k for k, name in enumerate(h.__code__.co_varnames)}
S = 1 << SHIFT


def loop_trace(a_ins, a_home="home"):
    """The instructions and snapshots of h's loop, with a_ins computing the
    value a before the trace's first guard (its last instruction is a);
    a_home "home" homes it at every exit, "release" closes it there"""
    head, add, jump = words_of(h)
    ins = [
        I("trace.Frame"),                                                  # 0
        I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["i"],
          own="uncounted"),                                                # 1
        I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["n"],
          own="uncounted"),                                                # 2
    ]
    ins += a_ins                    # numbered from 3; snapshot 4 has no homes
    a = len(ins) - 1 if a_ins else None
    b = len(ins)
    ins += [
        I("val.BothInlineInt", 1, 2),                                      # b
        I("trace.Guard", b, snap=0),
        I("val.IntScaled", 1),                                             # b + 2
        I("val.IntScaled", 2),                                             # b + 3
        I("trace.Const", imm=S, rep="scaled"),                             # b + 4
    ]
    loop = len(ins)
    phi, lt, guard, inc, poll = loop + 1, loop + 2, loop + 3, loop + 4, loop + 5
    ins += [
        I("trace.Loop"),
        I("trace.Phi", b + 2, inc),
        I("arith.Lt", phi, b + 3),
        I("trace.Guard", lt, snap=1),
        I("arith.AddChecked", phi, b + 4, imm=0, snap=2),
        I("trace.PollGuard", snap=3),
    ]

    def snap(word, i):
        d = dict(kind="before", word=word, homes=[] if i is None else [(SLOT["i"], i)])
        if a is not None and a_home == "home":
            d["homes"].append((SLOT["a"], a))
        elif a is not None and a_home == "release":
            d["releases"] = [a]
        return d
    snaps = [snap(head, None), snap(head, phi), snap(add, phi), snap(jump, inc),
             dict(kind="before", word=head)]
    return ins, snaps, head, jump


class FactProofTests(unittest.TestCase):
    """The verifier proves every fact a frame trace relies on from the trace
    alone (Python/trace_facts.c): a guard, a row's result or a constant's
    bits, never an annotation"""

    def verify(self, a_ins):
        ins, snaps, _, _ = loop_trace(a_ins)
        return capi.trace_verify(ins, snaps, False)

    def test_required_fact_needs_a_proof(self):
        x = I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["x"], own="borrowed",
              keeper=0)
        msg = self.verify([x, I("val.IntScaled", 3)])
        self.assertIsNotNone(msg)
        self.assertIn("val.IntScaled needs val.IsInlineInt(%3)", msg)
        # The guard of the row's test proves it
        self.assertIsNone(self.verify([x, I("val.BothInlineInt", 3, 3),
                                       I("trace.Guard", 4, snap=4), I("val.IntScaled", 3)]))
        # A guard of another fact does not
        msg = self.verify([x, I("val.IsObject", 3), I("trace.Guard", 4, snap=4),
                           I("val.IntScaled", 3)])
        self.assertIn("val.IntScaled needs val.IsInlineInt(%3)", msg)

    def test_result_fact_is_a_proof(self):
        # val.FromIntScaled ensures an inline int
        self.assertIsNone(self.verify([
            I("trace.Const", imm=5 * S, rep="scaled"),
            I("val.FromIntScaled", 3, own="uncounted"),
            I("val.IntScaled", 4),
        ]))

    def test_fact_holds_after_its_guard_only(self):
        x = I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["x"], own="borrowed",
              keeper=0)
        msg = self.verify([x, I("val.BothInlineInt", 3, 3), I("val.IntScaled", 3),
                           I("trace.Guard", 4, snap=4), I("trace.Const", imm=S, rep="scaled")])
        self.assertIn("val.IntScaled needs val.IsInlineInt(%3)", msg)

    def phi_loop(self, back_guard):
        """A loop carrying a word phi, an inline int on entry; its back value
        is a home load, guarded or not"""
        ins = [
            I("trace.Frame"),                                                  # 0
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["i"],
              own="uncounted"),                                                # 1
            I("val.BothInlineInt", 1, 1),                                      # 2
            I("trace.Guard", 2, snap=0),                                       # 3
            I("trace.Loop"),                                                   # 4
            I("trace.Phi", 1, 7 if back_guard else 6, rep="word",
              own="uncounted"),                                                # 5
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["n"],
              own="uncounted"),                                                # 6
        ]
        if back_guard:
            ins[5]["args"] = (1, 6)
            ins += [I("val.BothInlineInt", 6, 6), I("trace.Guard", 7, snap=0)]
        ins.append(I("trace.PollGuard", snap=0))
        head, _, _ = words_of(h)
        return capi.trace_verify(ins, [dict(kind="before", word=head)], False)

    def test_phi_back_value_keeps_its_class(self):
        msg = self.phi_loop(back_guard=False)
        self.assertIsNotNone(msg)
        self.assertIn("the phi %5's back value %6 is not val.IsInlineInt", msg)
        self.assertIsNone(self.phi_loop(back_guard=True))

    def test_exact_type_from_its_definition(self):
        """obj.IsExact(v, T)'s definition, a compare of Object.type with a
        static type, proves the fact a row requires"""
        x = I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["obj"], own="borrowed",
              keeper=0)
        exact = [x, I("val.IsObject", 3), I("trace.Guard", 4, snap=4),
                 I("val.AsObject", 3), I("obj.LoadField", 6, field="Object.type", imm=-1),
                 I("trace.Const", imm=id(bool), rep="ptr"), I("arith.Eq", 7, 8),
                 I("trace.Guard", 9, snap=4)]
        use = I("val.BoolIsTrue", 3)
        self.assertIsNone(self.verify(exact + [use]))
        msg = self.verify(exact[:3] + [use])
        self.assertIn("val.BoolIsTrue needs obj.IsExact(%3) of bool", msg)

    def test_uncounted_claim_needs_a_proof(self):
        """A word that claims to own no count does, by its facts, where the
        backend and pass 7 leave it uncounted"""
        x = I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["x"], own="uncounted")
        close = [I("own.Close", 3, snap=4), I("trace.Const", imm=S, rep="scaled")]
        msg = self.verify([x] + close)
        self.assertIsNotNone(msg)
        self.assertIn("%4: %3 claims no count where it is counted", msg)
        guard = [I("val.BothInlineInt", 3, 3), I("trace.Guard", 4, snap=4)]
        self.assertIsNone(self.verify([x] + guard + [I("own.Close", 3, snap=4),
                                                      I("trace.Const", imm=S, rep="scaled")]))
        # A constant's claim is its bits': None is immortal, a new list is not
        def homed(obj):
            return self.verify([I("trace.Const", imm=HARNESS.object_word(obj), rep="word",
                                  own="uncounted")])
        self.assertIsNone(homed(None))
        keep = []
        msg = homed(keep)
        self.assertIsNotNone(msg)
        self.assertIn("%3 claims no count in a snapshot's home", msg)


class FrameTraceTests(unittest.TestCase):
    def run_h(self, a_ins, a_home="home", n=10, obj=None, x=1.0):
        ins, snaps, head, jump = loop_trace(a_ins, a_home)
        t = capi.trace_compile(ins, snaps, h.__code__, head)
        result, entered = capi.trace_run(t, h, jump, (n, obj, x))
        self.assertEqual(entered, 1)
        return result, t

    def test_counted_loop(self):
        for n in (1, 2, 10, 1000):
            with self.subTest(n=n):
                result, t = self.run_h([], n=n)
                self.assertEqual(result, (n, None))
                self.assertEqual(sum(capi.trace_code_info(t)["exits"]), 1)

    def test_inline_int_home(self):
        result, _ = self.run_h([I("trace.Const", imm=-7 * S, rep="scaled")])
        self.assertEqual(result, (10, -7))

    def test_constant_homes(self):
        """An exit reads a constant from the trace's constants: a double, a
        pointer-size word and an immediate-size int"""
        cases = [(I("trace.Const", imm=2.5, rep="f64"), 2.5),
                 (I("trace.Const", imm=HARNESS.object_word(True), rep="word",
                    own="uncounted"), True),
                 (I("trace.Const", imm=3 * S, rep="scaled"), 3)]
        for const, want in cases:
            with self.subTest(want=want):
                result, _ = self.run_h([const])
                self.assertEqual(result, (10, want))
                self.assertIs(type(result[1]), type(want))

    def test_exit_after_a_call_reads_a_slot(self):
        """A double that each iteration carries across a call is split: it
        keeps a slot, which the loop's exits read"""
        head, add, jump = words_of(h)
        x_slot = SLOT["x"]
        ins = [
            I("trace.Frame"),                                                  # 0
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["i"],
              own="uncounted"),                                                # 1
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["n"],
              own="uncounted"),                                                # 2
            I("obj.LoadField", 0, field="Frame.slots", imm=x_slot,
              own="uncounted"),                                                # 3
            I("val.BothInlineFloat", 3, 3),                                    # 4
            I("trace.Guard", 4, snap=0),                                       # 5
            I("val.AsDouble", 3),                                              # 6 x
            I("val.BothInlineInt", 1, 2),                                      # 7
            I("trace.Guard", 7, snap=0),                                       # 8
            I("val.IntScaled", 1),                                             # 9
            I("val.IntScaled", 2),                                             # 10
            I("trace.Const", imm=S, rep="scaled"),                             # 11
            I("trace.Const", imm=0.5, rep="f64"),                              # 12
            I("trace.Loop"),                                                   # 13
            I("trace.Phi", 9, 18),                                             # 14 i
            I("trace.Phi", 12, 20),                                            # 15 acc
            I("arith.Lt", 14, 10),                                             # 16
            I("trace.Guard", 16, snap=1),                                      # 17
            I("arith.AddChecked", 14, 11, imm=0, snap=2),                      # 18
            I("arith.FloatPower", 15, 6, imm=0, snap=2),                       # 19
            I("arith.AddDoubles", 19, 15),                                     # 20
            I("trace.PollGuard", snap=3),                                      # 21
        ]
        a = SLOT["a"]
        snaps = [dict(kind="before", word=head, homes=[]),
                 dict(kind="before", word=head, homes=[(SLOT["i"], 14), (a, 15)]),
                 dict(kind="before", word=add, homes=[(SLOT["i"], 14), (a, 15)]),
                 dict(kind="before", word=jump, homes=[(SLOT["i"], 18), (a, 20)])]
        t = capi.trace_compile(ins, snaps, h.__code__, head)
        n, x = 6, 0.75
        result, entered = capi.trace_run(t, h, jump, (n, None, x))
        self.assertEqual(entered, 1)
        self.assertEqual(result[0], n)
        exits = capi.trace_code_info(t)["exits"]
        if exits[2] == sum(exits) == 1:
            # Only the loop's end (exit 2, after the two entry guards') left: every iteration after the first,
            # which ran before the trace was entered, ran in the trace
            acc = 0.5
            for _ in range(n - 1):
                acc = HARNESS.leaves.call(PROGRAM.externs["arith.FloatPower"],
                                          [acc, x])[1][0] + acc
            self.assertEqual(result[1], acc)
        else:
            # A stress mode's exit: before the loop, with no home, or in it
            self.assertIsInstance(result[1], (float, type(None)))

    def test_double_boxed_back(self):
        """A double an inline number gives is not NaN: an exit stores it as
        the inline float word, allocating nothing"""
        x_slot = SLOT["x"]
        result, t = self.run_h([
            I("obj.LoadField", 0, field="Frame.slots", imm=x_slot, own="uncounted"),
            I("val.BothInlineFloat", 3, 3),
            I("trace.Guard", 4, snap=4),
            I("val.AsDouble", 3),
        ], x=1.25)
        # A stress mode may take the guard's exit (exit 0), before the loop
        stored = capi.trace_code_info(t)["exits"][0] == 0
        self.assertEqual(result, (10, 1.25 if stored else None))

    def computed(self, x, y):
        "x + y, made a word before any snapshot stores it"
        return [
            I("trace.Const", imm=x, rep="f64"),
            I("trace.Const", imm=y, rep="f64"),
            I("arith.AddDoubles", 3, 4),
            I("val.FloatWord", 5, imm=0, snap=4, own="uncounted"),
        ]

    def test_computed_double_is_made_a_word(self):
        result, t = self.run_h(self.computed(1.5, 2.25))
        stored = capi.trace_code_info(t)["exits"][0] == 0
        self.assertEqual(result, (10, 3.75 if stored else None))

    def test_computed_nan_leaves_before_the_word(self):
        """inf - inf is NaN, which only a box holds: val.FloatWord's cold
        case leaves before the loop writes the home, so no exit boxes it"""
        result, t = self.run_h(self.computed(math.inf, -math.inf))
        self.assertEqual(result, (10, None))
        self.assertEqual(capi.trace_code_info(t)["exits"][0], 1)

    NAN_SUM = [
        I("trace.Const", imm=math.inf, rep="f64"),
        I("trace.Const", imm=-math.inf, rep="f64"),
        I("arith.AddDoubles", 3, 4),
    ]

    def test_an_exit_at_a_word_restores_a_nan_home(self):
        """A double that may be NaN is checked where it becomes a word: an
        exit restores a NaN home as a distinct NaN float with matching sign"""
        result, t = self.run_h(self.NAN_SUM)
        want = math.inf + -math.inf
        self.assertEqual(result[0], 10)
        self.assertTrue(math.isnan(result[1]))
        self.assertEqual(math.copysign(1.0, result[1]), math.copysign(1.0, want))
        self.assertIsNot(result[1], want)

    def test_any_snapshot_may_store_a_nan_double(self):
        """A snapshot that goes on inside a word (RAISE, CONT) may store a
        double that may be NaN: its restore cannot fail"""
        ins, snaps, _, _ = loop_trace(self.NAN_SUM)
        self.assertIsNone(capi.trace_verify(ins, snaps, False))
        for s in snaps:
            s["kind"] = "raise"
        self.assertIsNone(capi.trace_verify(ins, snaps, False))

    def test_borrowed_object_duplicated(self):
        obj = object()
        before = sys.getrefcount(obj)
        result, _ = self.run_h([
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["obj"],
              own="borrowed", keeper=0),
        ], obj=obj)
        self.assertIs(result[1], obj)
        del result
        self.assertEqual(sys.getrefcount(obj), before)

    def test_owned_stored(self):
        result, t = self.run_h([
            I("trace.Const", imm=2**62, rep="i64"),
            I("arith.BoxI64", 3, imm=0, snap=4, own="owned"),
        ])
        # A stress mode may take the call's exit (exit 0), before the int
        # exists
        boxed = capi.trace_code_info(t)["exits"][0] == 0
        self.assertEqual(result, (10, 2**62 if boxed else None))

    def test_compare_in_a_snapshot_is_not_fused_with_its_guard(self):
        """A compare whose Bool a snapshot names is materialized, though the
        guard that follows is its only operand use"""
        for left, right in ((5, 3), (3, 5)):
            with self.subTest(left=left, right=right):
                ins, snaps, head, jump = loop_trace([
                    I("trace.Const", imm=left, rep="i64"),
                    I("trace.Const", imm=right, rep="i64"),
                    I("arith.Lt", 3, 4),
                ])
                lt = 5
                # The guard on the compare follows it at once; its exit
                # (snapshot 0) restores the Bool to its slot
                at = lt + 1
                shifted = []
                for d in ins[at:]:
                    d = dict(d)
                    d["args"] = tuple(a + 1 if a >= at else a for a in d.get("args", ()))
                    shifted.append(d)
                ins[at:] = [I("trace.Guard", lt, snap=0)] + shifted
                for snap in snaps:
                    snap["homes"] = [(slot, v + 1 if v >= at else v)
                                     for slot, v in snap.get("homes", ())]
                t = capi.trace_compile(ins, snaps, h.__code__, head)
                result, entered = capi.trace_run(t, h, jump, (10, None, 1.0))
                self.assertEqual(entered, 1)
                self.assertEqual(result, (10, left < right))

    def test_release_closed(self):
        "An owner the interpreter state does not hold is closed at the exit"
        result, _ = self.run_h([
            I("trace.Const", imm=2**62, rep="i64"),
            I("arith.BoxI64", 3, imm=0, snap=4, own="owned"),
        ], a_home="release")
        self.assertEqual(result, (10, None))

    def test_raise_exit(self):
        """A row that raises leaves through a raise exit: the exception is set
        and the function's handler runs"""
        def g(n, bad):
            i = 0
            try:
                while i < n:
                    i += 1
            except TypeError as e:
                return "caught", i, str(e)
            return i
        for _ in range(3):
            g(3, 5)
        words = [w[0] for w in capi.get_ir(g.__code__, True)]
        head = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
        jump = next(k for k, w in enumerate(words) if w.startswith("Jump."))
        add = next(k for k, w in enumerate(words) if w.startswith("Binary."))
        slot = {name: k for k, name in enumerate(g.__code__.co_varnames)}
        ins = [
            I("trace.Thread"),                                             # 0
            I("trace.Frame"),                                              # 1
            I("obj.LoadField", 1, field="Frame.slots", imm=slot["bad"],
              own="borrowed", keeper=1),                                   # 2
            I("trace.Const", imm=S * 42, rep="scaled"),                    # 3
            I("obj.CheckExceptType", 0, 2, imm=0, snap=0),              # 4
            I("trace.Return"),
        ]
        snaps = [dict(kind="raise", word=add, homes=[(slot["i"], 3)])]
        # A frame trace ends in a loop or an exit
        ins[-1] = I("trace.Exit", snap=1)
        snaps.append(dict(kind="before", word=head))
        t = capi.trace_compile(ins, snaps, g.__code__, head)
        result, entered = capi.trace_run(t, g, jump, (10, 5))
        self.assertEqual(entered, 1)
        self.assertEqual(result[:2], ("caught", 42))
        self.assertIn("BaseException", result[2])
        self.assertEqual(capi.trace_code_info(t)["exits"], [1, 0])


# Inlined frames.  A hand-built trace pushes real callee frames with
# frame.PushGetitem (a class's cached __getitem__, the container and the
# subscript moved into its first two slots) and links each as the
# interpreter's enter does: the caller's instr_ptr at its call word (a
# trace.Flush of the caller's level), its return_slot and return_pc; the
# push writes the callee's depth.  Its exits rebuild the stack of frames.
class Leaf:
    def __init__(self, base):
        self.base = base

    def __getitem__(self, k):
        y = k + self.base
        return y


class Mid:
    def __init__(self, inner):
        self.inner = inner

    def __getitem__(self, k):
        inner = self.inner
        y = inner[k]
        return y


# Each call word reads locals only, so that a trace that enters at the call
# word has no temporary to fill; aux is a value the trace can take
def outer(g, n, aux=None):
    t = 0
    i = 0
    while i < n:
        x = g[i]
        t += x
        i += 1
    return t


def collect(g, n, aux=None):
    out = []
    i = 0
    while i < n:
        x = g[i]
        out.append(x)
        i += 1
    return out


def caught(g, n, aux=None):
    t = 0
    i = 0
    try:
        while i < n:
            x = g[i]
            t += x
            i += 1
    except TypeError as e:
        return "caught", t, str(e)
    return t


def word_named(code, prefix):
    words = [w[0] for w in capi.get_ir(code, True)]
    return next(k for k, w in enumerate(words) if w.startswith(prefix))


class FrameStack:
    """The instructions and snapshots of a trace of a frame stack, root
    first: push() adds a callee level"""

    def __init__(self, root):
        self.codes = [root]
        self.ins = [I("trace.Thread"), I("trace.Frame")]
        self.thread = 0
        # [frame instruction, code index, call word] of each level
        self.levels = [[1, 0, None]]
        self.snaps = []

    def add(self, op, *args, **kw):
        self.ins.append(I(op, *args, **kw))
        return len(self.ins) - 1

    def snap(self, kind, word, homes=(), releases=(), **kw):
        frames = [tuple(level) for level in self.levels]
        frames[-1] = (frames[-1][0], frames[-1][1], word)
        self.snaps.append(dict(kind=kind, word=word, frames=frames, homes=list(homes),
                               releases=list(releases), **kw))
        return len(self.snaps) - 1

    def slot(self, level, name):
        return self.codes[self.levels[level][1]].co_varnames.index(name)

    @property
    def frame(self):
        return self.levels[-1][0]

    def load(self, level, name, own="borrowed"):
        f = self.levels[level][0]
        keeper = dict(keeper=f) if own == "borrowed" else {}
        return self.add("obj.LoadField", f, field="Frame.slots", imm=self.slot(level, name),
                        own=own, **keeper)

    def push(self, container, sub, func, homes=()):
        """At the innermost level's call word (its GetItem), as the
        interpreter's enter: the container (that local) dup'd and sub, an
        inline int, moved into a new frame of func's code; homes, the
        level's dirty homes, are stored by the flush that sets the caller's
        instr_ptr"""
        f, c, _ = self.levels[-1]
        code = self.codes[c]
        call = word_named(code, "GetItem.")
        dst = capi.get_ir(code, True)[call][1]
        self.levels[-1][2] = call
        self.add("trace.Flush", snap=self.snap("before", call, homes))
        owner = self.add("own.Dup", self.load(len(self.levels) - 1, container), own="owned")
        k = self.add("val.FromIntScaled",
                     self.add("trace.Const", imm=sub << SHIFT, rep="scaled"),
                     own="uncounted")
        new = self.add("frame.PushGetitem", self.thread, f, owner, k, rep="ptr")
        self.add("obj.StoreField", f, self.add("trace.Const", imm=dst, rep="i64"),
                 field="Frame.return_slot")
        # The word after the call word, where the flush left instr_ptr
        here = self.add("obj.LoadField", f, field="Frame.instr_ptr")
        self.add("obj.StoreField", f,
                 self.add("arith.Add", here, self.add("trace.Const", imm=8, rep="i64"),
                          rep="ptr"),
                 field="Frame.return_pc")
        self.add("obj.StoreField", self.thread, new, field="Thread.current_frame")
        if func.__code__ not in self.codes:
            self.codes.append(func.__code__)
        self.levels.append([new, self.codes.index(func.__code__), None])
        return new

    def compile(self, anchor):
        return capi.trace_compile(self.ins, self.snaps, self.codes[0], anchor,
                                  self.codes[1:])

    def verify(self):
        return capi.trace_verify(self.ins, self.snaps, False, self.codes)


def retire_fixed(fs, frame, code):
    """own.RetireFixed of frame, a frame of code, with the layout its
    return word carries (nlocals, nconst)"""
    ret = capi.get_ir(code, True)[word_named(code, "Return.")]
    nlocals = fs.add("trace.Const", imm=ret[2], rep="i64")
    nconst = fs.add("trace.Const", imm=ret[3], rep="i64")
    return fs.add("own.RetireFixed", fs.thread, frame, nlocals, nconst)


def retire_callee(fs, homes):
    """At the innermost level's return word: a flush that stores homes (the
    callee's dirty homes), the departure (the caller current), and
    own.RetireFixed, which closes the callee's slots
    and pops it; the caller is the innermost level after it"""
    code = fs.codes[fs.levels[-1][1]]
    ret = word_named(code, "Return.")
    fs.add("trace.Flush", snap=fs.snap("before", ret, homes))
    fs.add("obj.StoreField", fs.thread, fs.levels[-2][0], field="Thread.current_frame")
    retire = retire_fixed(fs, fs.frame, code)
    fs.levels.pop()
    return retire


def warm(func, g, *args):
    """Run func, and make the __getitem__ of g and of what it holds the
    cached one that frame.PushGetitem pushes (a site of a fresh code
    specializes for each)"""
    for _ in range(3):
        func(g, *args)
    while g is not None:
        site = eval("lambda o: o[0]")
        for _ in range(100):
            site(g)
        g = getattr(g, "inner", None)


class InlinedFrameTests(unittest.TestCase):
    """Exits inside inlined frames write each frame's homes and resume the
    innermost (Python/trace_exit.c).  Each trace enters at the root's
    backedge after the first iteration (i = 1) and pushes g[7]'s frame."""

    def run_root(self, fs, func, g, n, aux=None):
        code = func.__code__
        t = fs.compile(word_named(code, "TestBranch."))
        before = sys.getrefcount(g)
        result, entered = capi.trace_run(t, func, word_named(code, "Jump."), (g, n, aux))
        self.assertEqual(entered, 1)
        self.assertEqual(sys.getrefcount(g), before)
        return result, t

    def test_exit_at_depth_1(self):
        """The callee resumes at its return with y written (frame 1's home)
        and the caller's t written (frame 0's): the callee returns 100, and
        the loop goes on from i = 2"""
        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        y = fs.add("trace.Const", imm=100 << SHIFT, rep="scaled")
        t = fs.add("trace.Const", imm=1000 << SHIFT, rep="scaled")
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, homes=[
            (fs.slot(1, "y"), y, 1), (fs.slot(0, "t"), t, 0)]))
        result, trace = self.run_root(fs, outer, g, 4)
        self.assertEqual(result, 1000 + 100 + 3 + 4)
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1])

    def test_exit_at_the_callees_first_word(self):
        """Resumed at its first word, the callee computes k + base from the
        subscript the push moved into it"""
        g = Leaf(10)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        fs.add("trace.Exit", snap=fs.snap("before", 0))
        result, _ = self.run_root(fs, outer, g, 4)
        self.assertEqual(result, 10 + 17 + 12 + 13)

    def test_exit_at_depth_2(self):
        """Mid's frame holds inner, which a flush of its level stores (a
        home of frame 1); the leaf's y is frame 2's home; each returns
        to its caller's destination"""
        leaf = Leaf(1)
        g = Mid(leaf)
        warm(outer, g, 3, leaf)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Mid.__getitem__)
        inner = fs.add("own.Dup", fs.load(0, "aux"), own="owned")
        fs.push("inner", 9, Leaf.__getitem__, homes=[(fs.slot(1, "inner"), inner, 1)])
        y = fs.add("trace.Const", imm=100 << SHIFT, rep="scaled")
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, homes=[
            (fs.slot(1, "inner"), inner, 1, "keep"), (fs.slot(2, "y"), y, 2)]))
        result, trace = self.run_root(fs, outer, g, 4, leaf)
        self.assertEqual(result, 1 + 100 + 3 + 4)
        self.assertIsNone(fs.verify())
        # From the leaf's first word: inner[9] = 10
        fs.ins.pop()
        fs.snaps.pop()
        fs.add("trace.Exit", snap=fs.snap("before", 0, homes=[
            (fs.slot(1, "inner"), inner, 1, "keep")]))
        result, _ = self.run_root(fs, outer, g, 4, leaf)
        self.assertEqual(result, 1 + 10 + 3 + 4)

    def restored(self, value_ins, **kw):
        "What the callee returns when an exit restores y from value_ins"
        g = Leaf(1)
        warm(collect, g, 3)
        fs = FrameStack(collect.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        y = value_ins(fs)
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, homes=[(fs.slot(1, "y"), y, 1)]))
        result, _ = self.run_root(fs, collect, g, 3, **kw)
        self.assertEqual(result[0], 1)
        self.assertEqual(result[2], 3)
        return result[1]

    def test_restore_actions(self):
        cases = {
            "int": (lambda fs: fs.add("trace.Const", imm=-5 << SHIFT, rep="scaled"), -5),
            "bool": (lambda fs: fs.add("arith.Lt", fs.add("trace.Const", imm=1, rep="i64"),
                                       fs.add("trace.Const", imm=2, rep="i64")), True),
            "double": (lambda fs: fs.add("trace.Const", imm=2.5, rep="f64"), 2.5),
            "store uncounted": (lambda fs: fs.add(
                "val.FromIntScaled", fs.add("trace.Const", imm=9 << SHIFT, rep="scaled"),
                own="uncounted"), 9),
        }
        for name, (value, want) in cases.items():
            with self.subTest(restore=name):
                self.assertEqual(self.restored(value), want)

    def test_retired_callee_closes_its_committed_homes(self):
        """A flush commits the callee's owner home (a dup of aux) to its
        slot, the retirement closes it, and an exit of the caller alone at
        its call word runs the call again: the counts balance"""
        g = Leaf(1)
        aux = object()
        warm(outer, g, 3, aux)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        owned = fs.add("own.Dup", fs.load(0, "aux"), own="owned")
        retire_callee(fs, [(fs.slot(1, "y"), owned, 1)])
        call = word_named(outer.__code__, "GetItem.")
        fs.add("trace.Exit", snap=fs.snap("before", call))
        self.assertIsNone(fs.verify())
        before = sys.getrefcount(aux)
        result, trace = self.run_root(fs, outer, g, 4, aux=aux)
        self.assertEqual(sys.getrefcount(aux), before)
        self.assertEqual(result, outer(g, 4))
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1])

    def test_owner_restores(self):
        """A borrowed word (the root's aux) is counted as the callee's home
        (DUP); an owner moves into it (STORE)"""
        aux = object()
        for name, value in (("dup", lambda fs: fs.load(0, "aux")),
                            ("store", lambda fs: fs.add("own.Dup", fs.load(0, "aux"),
                                                        own="owned"))):
            with self.subTest(restore=name):
                before = sys.getrefcount(aux)
                self.assertIs(self.restored(value, aux=aux), aux)
                self.assertEqual(sys.getrefcount(aux), before)

    def test_raise_exit_inside_the_callee(self):
        """A row raises inside the callee: the exception unwinds the callee's
        frame (its homes and the moved operands closed) and the caller's
        handler catches it with the caller's home written"""
        g = Leaf(1)
        warm(caught, g, 3)
        fs = FrameStack(caught.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        t = fs.add("trace.Const", imm=1000 << SHIFT, rep="scaled")
        y = fs.add("own.Dup", fs.load(0, "aux"), own="owned")
        add = word_named(Leaf.__getitem__.__code__, "Add.")
        homes = [(fs.slot(0, "t"), t, 0), (fs.slot(1, "y"), y, 1)]
        fs.add("obj.CheckExceptType", fs.thread, fs.load(0, "n"),
               snap=fs.snap("raise", add, homes))
        fs.add("trace.Exit", snap=fs.snap("before", add, homes))
        result, trace = self.run_root(fs, caught, g, 4, aux=object())
        self.assertEqual(result[:2], ("caught", 1000))
        self.assertIn("BaseException", result[2])
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1, 0])

    def test_flush_at_depth_1_before_python(self):
        """A flush inside the callee stores the dirty homes of every frame
        and the callee's instr_ptr; Python that a row then runs sees both
        frames' values through its caller chain, and the exit after it keeps
        the committed homes"""
        seen = []

        class Spy:
            def __str__(self):
                # Names and ints only: the test counts g's references
                f = sys._getframe(1)
                callee, caller = f.f_locals, f.f_back.f_locals
                seen.append((f.f_code.co_name, callee["k"], callee["y"],
                             type(callee["self"]).__name__, f.f_back.f_code.co_name,
                             caller["t"], caller["i"]))
                return "spy"

        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        word = lambda v: fs.add("val.FromIntScaled",
                                fs.add("trace.Const", imm=v << SHIFT, rep="scaled"),
                                own="uncounted")
        y, t = word(55), word(1000)
        add = word_named(Leaf.__getitem__.__code__, "Add.")
        homes = [(fs.slot(1, "y"), y, 1), (fs.slot(0, "t"), t, 0)]
        fs.add("trace.Flush", snap=fs.snap("before", add, homes))
        committed = [h + ("keep",) for h in homes]
        spy = fs.load(0, "aux")
        text = fs.add("call.Str1", spy, own="owned",
                      snap=fs.snap("raise", add, committed))
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Exit", snap=fs.snap("before", ret, committed, releases=[text]))
        self.assertIsNone(fs.verify())
        result, _ = self.run_root(fs, outer, g, 4, Spy())
        self.assertEqual(result, 1000 + 55 + 3 + 4)
        self.assertEqual(seen, [("__getitem__", 7, 55, "Leaf", "outer", 1000, 1)])

    def test_continuation_exit_at_depth_1(self):
        """A continuation exit inside the callee runs the rest of the
        callee's word (Add.Int, from its template's start) on the callee's
        frame with the homes written, then the callee goes on: y = 30 + 100"""
        g = Leaf(1)
        warm(outer, g, 3)
        code = Leaf.__getitem__.__code__
        add = word_named(code, "Add.")
        arm, _, a, b = capi.get_ir(code, True)[add][:4]
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        homes = [(a, fs.add("trace.Const", imm=30 << SHIFT, rep="scaled"), 1),
                 (b, fs.add("trace.Const", imm=100 << SHIFT, rep="scaled"), 1)]
        fs.add("trace.Exit", snap=fs.snap("before", add, homes, cont=(arm, 0, 0)))
        self.assertIsNone(fs.verify())
        result, trace = self.run_root(fs, outer, g, 4)
        self.assertEqual(result, 1 + 130 + 3 + 4)
        self.assertEqual(capi.trace_code_info(trace)["exits"], [1])

    def test_side_inlined_counts_exits_inside_callees(self):
        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        fs.add("trace.Exit", snap=fs.snap("before", 0))
        before = capi.trace_side_stats()["side_inlined"]
        self.run_root(fs, outer, g, 4)
        self.assertEqual(capi.trace_side_stats()["side_inlined"], before + 1)


class InlinedVerifierTests(unittest.TestCase):
    """The verifier's and pass 7's checks of frame stacks
    (Python/trace_verify.c)"""

    def stack(self):
        "A depth-1 trace ending in an exit at the callee's return"
        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        self.y = fs.add("trace.Const", imm=100 << SHIFT, rep="scaled")
        self.ret = word_named(Leaf.__getitem__.__code__, "Return.")
        return fs

    def exit(self, fs, homes=(), frames=None, **kw):
        k = fs.snap("before", self.ret, homes, **kw)
        if frames is not None:
            fs.snaps[k]["frames"] = frames
        fs.add("trace.Exit", snap=k)
        return fs.verify()

    def test_accepts_a_frame_stack(self):
        fs = self.stack()
        self.assertIsNone(self.exit(fs, [(fs.slot(1, "y"), self.y, 1)]))

    def test_refuses_a_home_of_a_frame_not_in_its_snapshot(self):
        fs = self.stack()
        self.assertIn("names no frame of its snapshot",
                      self.exit(fs, [(fs.slot(1, "y"), self.y, 2)]))

    def test_refuses_a_home_past_its_frames_slots(self):
        fs = self.stack()
        nslots = 64
        self.assertIn("is past its frame's slots",
                      self.exit(fs, [(nslots + 1000, self.y, 1)]))

    def test_refuses_a_home_listed_twice(self):
        fs = self.stack()
        slot = fs.slot(1, "y")
        self.assertIn("is listed twice", self.exit(fs, [(slot, self.y, 1), (slot, self.y, 1)]))
        # The same slot of two frames is two homes
        fs = self.stack()
        self.assertIsNone(self.exit(fs, [(slot, self.y, 1), (slot, self.y, 0)]))

    def test_refuses_a_wrong_restore_action(self):
        for action in ("store", "dup", "bool", "double", "index", "keep"):
            with self.subTest(restore=action):
                fs = self.stack()
                msg = self.exit(fs, [(fs.slot(1, "y"), self.y, 1, action)])
                self.assertIsNotNone(msg)
                if action != "keep":
                    self.assertIn("is not restored as its value", msg)
                else:
                    self.assertIn("committed home", msg)

    def test_refuses_a_frame_value_defined_after_its_snapshot(self):
        fs = self.stack()
        frames = [(1, 0, word_named(outer.__code__, "GetItem.")),
                  (len(fs.ins) + 1, 1, self.ret)]
        self.assertIn("frame 1 of its snapshot is not a pushed frame defined before it",
                      self.exit(fs, frames=frames))

    def test_refuses_a_callee_frame_that_no_push_made(self):
        fs = self.stack()
        frames = [(1, 0, word_named(outer.__code__, "GetItem.")), (1, 1, self.ret)]
        self.assertIn("is not a pushed frame", self.exit(fs, frames=frames))
        fs = self.stack()
        frames = [(fs.frame, 0, 0), (fs.frame, 1, self.ret)]
        self.assertIn("frame 0 of its snapshot is not the trace's frame",
                      self.exit(fs, frames=frames))

    def test_refuses_a_caller_that_waits_elsewhere_than_a_call_word(self):
        fs = self.stack()
        head = word_named(outer.__code__, "TestBranch.")
        frames = [(1, 0, head), (fs.frame, 1, self.ret)]
        self.assertIn("not a call word", self.exit(fs, frames=frames))

    def test_committed_home_of_a_callee(self):
        """A committed (KEEP) home of a callee is what the last flush or a
        store of that frame slot put there"""
        fs = self.stack()
        slot = fs.slot(1, "y")
        fs.add("obj.StoreField", fs.frame, self.y, field="Frame.slots", imm=slot)
        self.assertIsNone(self.exit(fs, [(slot, self.y, 1, "keep")]))
        fs = self.stack()
        self.assertIn("committed home", self.exit(fs, [(slot, self.y, 1, "keep")]))
        # A store into another frame's slot of the same index commits nothing
        fs = self.stack()
        fs.add("obj.StoreField", 1, self.y, field="Frame.slots", imm=slot)
        self.assertIn("committed home", self.exit(fs, [(slot, self.y, 1, "keep")]))

    def test_refuses_an_uncovered_owner_at_depth_1(self):
        "An owner held at a callee's exit is a home or a release"
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.assertIn(f"loses the owner %{owned}", self.exit(fs))
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.assertIsNone(self.exit(fs, [(fs.slot(1, "y"), owned, 1)]))
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.assertIsNone(self.exit(fs, releases=[owned]))

    def test_a_callee_slots_owner_stays_in_its_home(self):
        """An owned load of a callee's slot is that home's count while no
        snapshot writes the home (pass 7 by frame value and slot)"""
        fs = self.stack()
        fs.load(1, "self", own="owned")
        self.assertIsNone(self.exit(fs))
        fs = self.stack()
        taken = fs.load(1, "self", own="owned")
        self.assertIn(f"loses the owner %{taken}",
                      self.exit(fs, [(fs.slot(1, "self"), self.y, 1)]))

    def retired(self, flush_homes=None):
        """A depth-1 trace whose callee holds an owner (a dup of self) in
        its y and is retired after a flush of flush_homes (by default, that
        home)"""
        fs = self.stack()
        self.owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.callee = fs.frame
        home = (fs.slot(1, "y"), self.owned, 1)
        self.retire = retire_callee(fs, [home] if flush_homes is None else flush_homes)
        self.call = word_named(outer.__code__, "GetItem.")
        return fs

    def caller_exit(self, fs):
        fs.add("trace.Exit", snap=fs.snap("before", self.call))
        return fs.verify()

    def test_accepts_a_retired_callee(self):
        self.assertIsNone(self.caller_exit(self.retired()))

    def test_refuses_a_dirty_owner_home_at_retirement(self):
        """An owner the last snapshot of the callee lists as a dirty home,
        which no flush stored, would leak at the retirement"""
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        callee = fs.frame
        y = fs.slot(1, "y")
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("trace.Guard", fs.add("trace.Const", imm=1, rep="bool"),
               snap=fs.snap("before", ret, [(y, owned, 1)]))
        fs.levels[-1][2] = ret
        fs.add("obj.StoreField", fs.thread, 1, field="Thread.current_frame")
        retire = retire_fixed(fs, callee, Leaf.__getitem__.__code__)
        fs.levels.pop()
        self.assertIn(f"%{retire}: own.RetireFixed retires %{callee} with the dirty "
                      f"owner home f1.s{y} %{owned}", fs.verify() or "")

    def test_refuses_a_retired_frame_named_after(self):
        "No snapshot frame or operand names the frame after its retirement"
        fs = self.retired()
        fs.levels.append([self.callee, 1, None])
        self.assertIn(f"frame 1 of its snapshot is %{self.callee}, which %{self.retire} "
                      "retired", self.exit(fs) or "")
        fs = self.retired()
        fs.add("obj.LoadField", self.callee, field="Frame.instr_ptr")
        self.assertIn(f"is the frame %{self.callee}, which %{self.retire} retired",
                      self.caller_exit(fs) or "")

    def test_refuses_a_use_of_a_home_the_retirement_closed(self):
        fs = self.retired()
        fs.add("own.Dup", self.owned, own="owned")
        self.assertIn(f"uses %{self.owned}, which the retirement at %{self.retire} closed",
                      self.caller_exit(fs) or "")
        fs = self.retired()
        fs.add("own.Close", self.owned, snap=fs.snap("before", self.call))
        self.assertIn(f"uses %{self.owned}, which the retirement at %{self.retire} closed",
                      self.caller_exit(fs) or "")


class PerfMapTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform.startswith("linux"), "perf maps are Linux files")
    def test_perf_map_lists_the_trace(self):
        code = textwrap.dedent("""
            import os, _testinternalcapi as c
            def I(op, *args, **kw):
                return dict(op=op, args=args, **kw)
            def f():
                pass
            ins = [I("trace.Frame"), I("trace.Exit", snap=0)]
            t = c.trace_compile(ins, [dict(word=0)], f.__code__, 0)
            path = f"/tmp/perf-{os.getpid()}.map"
            with open(path) as fp:
                names = [line.split(" ", 2)[2].strip() for line in fp]
            os.unlink(path)
            print(any(n.startswith("py::trace:f:") for n in names))
        """)
        _, out, _ = script_helper.assert_python_ok("-X", "perf", "-c", code)
        self.assertEqual(out.decode().strip(), "True")


def _has_c_backtrace():
    if not hasattr(capi, "gnu_backtrace_unwind"):
        return False
    try:
        capi.gnu_backtrace_unwind()
        return True
    except RuntimeError:
        return False


@unittest.skipUnless(_has_c_backtrace(), "requires execinfo.h backtrace()")
class UnwindTests(unittest.TestCase):
    def test_fault_unwinds_through_the_trace(self):
        """faulthandler's C stack trace goes from a fault inside a trace,
        through the trace's frame, down to the program's entry"""
        code = textwrap.dedent("""
            import faulthandler, _testinternalcapi as c
            faulthandler.enable()
            def I(op, *args, **kw):
                return dict(op=op, args=args, **kw)
            ins = [I("trace.Arg", imm=0, rep="ptr"),
                   I("obj.LoadField", 0, field="Object.type"),
                   I("trace.Result", 1, imm=0),
                   I("trace.Return")]
            t = c.trace_compile(ins, [])
            c.trace_kernel_run(t, [8])
        """)
        with support.SuppressCrashReport():
            _, _, err = script_helper.assert_python_failure("-c", code)
        lines = err.decode().splitlines()
        trace = [k for k, line in enumerate(lines) if "'<unknown>'" in line]
        self.assertTrue(trace, err)
        self.assertTrue(any("Py_BytesMain" in line for line in lines[trace[0] + 1:]),
                        err)

    def test_fault_unwinds_through_large_probed_frames(self):
        """faulthandler unwinds cleanly through both unrolled (>4 KiB) and
        looped (>16 KiB) stack-probed trace frames."""
        for nslots in (6, 24):
            with self.subTest(nslots=nslots):
                code = textwrap.dedent(f"""
                    import faulthandler, _testinternalcapi as c
                    faulthandler.enable()
                    def I(op, *args, **kw):
                        return dict(op=op, args=args, **kw)
                    ins = [I("trace.Arg", imm=0, rep="ptr")]
                    ins += [I("trace.Slot", imm=1024, rep="ptr") for _ in range({nslots})]
                    ins += [I("obj.LoadField", 0, field="Object.type"),
                            I("trace.Result", len(ins), imm=0),
                            I("trace.Return")]
                    t = c.trace_compile(ins, [])
                    c.trace_kernel_run(t, [8])
                """)
                with support.SuppressCrashReport():
                    _, _, err = script_helper.assert_python_failure("-c", code)
                lines = err.decode().splitlines()
                trace = [k for k, line in enumerate(lines) if "'<unknown>'" in line]
                self.assertTrue(trace, err)
                self.assertTrue(any("Py_BytesMain" in line for line in lines[trace[0] + 1:]),
                                err)


class ExitMetadataTests(unittest.TestCase):
    """Exit metadata skips KEEP homes and deduplicates identical frames,
    homes and releases slices across exits in a compiled trace."""

    def test_dedup_and_keep_homes_correctness_and_savings(self):
        import tracemalloc

        def target_fn(flag):
            a = 1
            b = 2
            c = 3
            d = 4
            e = 5
            if flag:
                return a + b + c + d + e
            return a + b + c + d + e

        code = target_fn.__code__
        slots = {name: code.co_varnames.index(name)
                 for name in ("flag", "a", "b", "c", "d", "e")}
        ret = word_named(code, "Return.")

        def build_multi_exit(unique_homes):
            ins = [
                I("trace.Frame"),                                       # 0
                I("trace.Const", imm=1, rep="bool"),                    # 1
            ]
            words = []
            for k in range(5):
                ci = len(ins)
                ins.append(I("trace.Const", imm=(10 + k) << SHIFT, rep="scaled"))
                wi = len(ins)
                ins.append(I("val.FromIntScaled", ci, own="uncounted"))
                words.append(wi)
            # Flush a, b, c so subsequent snapshots mark them KEEP
            snaps = [dict(word=ret, homes=[
                (slots["a"], words[0]),
                (slots["b"], words[1]),
                (slots["c"], words[2]),
            ])]
            ins.append(I("trace.Flush", snap=0))
            keep_part = [
                (slots["a"], words[0], 0, "keep"),
                (slots["b"], words[1], 0, "keep"),
                (slots["c"], words[2], 0, "keep"),
            ]
            for i in range(40):
                if unique_homes:
                    ci = len(ins)
                    ins.append(I("trace.Const", imm=(100 + i) << SHIFT, rep="scaled"))
                    homes = keep_part + [(slots["d"], ci), (slots["e"], words[4])]
                else:
                    homes = keep_part + [(slots["d"], words[3]), (slots["e"], words[4])]
                snaps.append(dict(word=ret, homes=homes))
                ins.append(I("trace.Guard", 1, snap=len(snaps) - 1))
            ins.append(I("trace.Exit", snap=1))
            return ins, snaps

        ins_shared, snaps_shared = build_multi_exit(False)
        ins_unique, snaps_unique = build_multi_exit(True)

        # Functional check: execute a multi-exit trace with shared homes + KEEP homes
        # through a real frame exit and verify restored slots match expected values.
        def sum_loop(n, trigger):
            a = 1
            b = 2
            c = 3
            total = 0
            i = 0
            while i < n:
                total += a + b + c
                i += 1
            return total, a, b, c

        sl_code = sum_loop.__code__
        sl_slots = {name: sl_code.co_varnames.index(name)
                    for name in ("n", "trigger", "a", "b", "c", "total", "i")}
        head = word_named(sl_code, "TestBranch.")
        jump = word_named(sl_code, "Jump.")
        w10 = 10 << SHIFT
        w20 = 20 << SHIFT
        w30 = 30 << SHIFT
        run_ins = [
            I("trace.Frame"),                                           # 0
            I("trace.Const", imm=w10, rep="scaled"),                    # 1
            I("val.FromIntScaled", 1, own="uncounted"),                 # 2 a_word=10
            I("trace.Const", imm=w20, rep="scaled"),                    # 3 b=20
            I("trace.Const", imm=w30, rep="scaled"),                    # 4 c=30
            I("obj.LoadField", 0, field="Frame.slots", imm=sl_slots["trigger"],
              own="borrowed", keeper=0),                                # 5 trigger
            I("trace.Flush", snap=0),                                   # 6 commits a=10
            I("val.NotNone", 5),                                        # 7
            I("trace.Guard", 7, snap=1),                                # 8 exits if trigger is None
            I("trace.Exit", snap=2),                                    # 9 exits if trigger is not None
        ]
        shared_homes = [
            (sl_slots["a"], 2, 0, "keep"),
            (sl_slots["b"], 3),
            (sl_slots["c"], 4),
        ]
        run_snaps = [
            dict(word=head, homes=[(sl_slots["a"], 2)]),
            dict(word=head, homes=shared_homes),
            dict(word=head, homes=shared_homes),
        ]
        t_run = capi.trace_compile(run_ins, run_snaps, sl_code, head)
        # Iteration 0 runs in interpreter (total += 1+2+3 = 6); trace enters at backedge
        # and restores a=10 (via Flush KEEP), b=20, c=30 (via shared exit homes),
        # then remaining 2 iterations add 2 * (10+20+30) = 120 -> total = 126.
        for trig in (None, 1):
            res, entered = capi.trace_run(t_run, sum_loop, jump, (3, trig))
            self.assertEqual(entered, 1)
            self.assertEqual(res, (126, 10, 20, 30))
        self.assertEqual(capi.trace_code_info(t_run)["exits"], [1, 1])

        # Memory savings check: shared-homes 40-exit trace allocates significantly
        # fewer heap bytes than the unique-homes 40-exit trace.
        _ = capi.trace_compile(ins_shared, snaps_shared, code, 0)
        _ = capi.trace_compile(ins_unique, snaps_unique, code, 0)
        kept = [None, None]
        tracemalloc.start()
        try:
            b0, _ = tracemalloc.get_traced_memory()
            t_shared = capi.trace_compile(ins_shared, snaps_shared, code, 0)
            a0, _ = tracemalloc.get_traced_memory()
            kept[0] = t_shared

            b1, _ = tracemalloc.get_traced_memory()
            t_unique = capi.trace_compile(ins_unique, snaps_unique, code, 0)
            a1, _ = tracemalloc.get_traced_memory()
            kept[1] = t_unique
        finally:
            tracemalloc.stop()
        shared_bytes = a0 - b0
        unique_bytes = a1 - b1
        # 40 exits * 2 dirty homes (20 bytes each) saved by home deduplication
        # alone is >= 700 bytes, plus frame deduplication and KEEP filtering.
        self.assertLess(shared_bytes + 500, unique_bytes,
                        f"shared={shared_bytes}, unique={unique_bytes}")


class GlobalReadTests(unittest.TestCase):
    """A traced module-global read in nested loops, in a trace with enough
    live values that the keys' index width spills: the read computes
    1 << index_bytes, and the shift once read a neighbouring entry"""

    def test_global_read_in_nested_loops(self):
        code = textwrap.dedent("""
            import enum, types

            class Code(enum.IntEnum):
                A = 1
                CASES = 3

            ns = types.ModuleType("ns")
            ns.Code = Code

            class Op:
                def __init__(self, code):
                    self.code = code

            class Block:
                def __init__(self, ops):
                    self.ops = ops

            for i in range(20):
                globals()["Extra%d" % i] = type("Extra%d" % i, (), {})

            def run(blocks):
                cases = 0
                for b in blocks:
                    for op in b.ops:
                        if op.code is ns.Code.CASES:
                            cases += 1
                return cases

            blocks = [Block([Op(Code.A), Op(Code.CASES)] * 12) for _ in range(6)]
            for _ in range(5):
                assert run(blocks) == 6 * 12
        """)
        for jit in ("on", "always"):
            with self.subTest(jit=jit):
                script_helper.assert_python_ok(
                    "-c", code, PYTHON_JIT=jit, PYTHON_TRACE="always")

    def test_direct_method_exit_stub_nan_finalizers_and_sides(self):
        # Exercise direct Trace->Method loop-exit stubs across repeated normal
        # loop exits (past side blacklisting and thrash window boundaries),
        # NaN double home boxing on exit, pending __del__ finalizers on exit,
        # and hot side-trace linking.
        code = textwrap.dedent("""
            import math

            def scan_until_quote(s):
                i = 0
                n = len(s)
                while i < n:
                    c = s[i]
                    if c == '"':
                        return i
                    i += 1
                return -1

            def float_exit(n, make_nan):
                acc = 0.0
                inf = float("inf")
                for i in range(n):
                    acc += 1.5
                    if make_nan and i == n - 1:
                        acc = (acc + inf) - inf
                return acc

            finalized = []
            class FinalizeMe:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    finalized.append(self.tag)

            def loop_with_finalizer(n, trigger):
                x = None
                for i in range(n):
                    if trigger and i == n - 1:
                        x = FinalizeMe(i)
                        x = None
                return x

            def hot_side_branch(n):
                s = 0
                for i in range(n):
                    if i & 1:
                        s += 3
                    else:
                        s += 1
                return s

            # Repeated loop exits crossing >500 exits (past side blacklisting &
            # 256-exit thrash window)
            sample = "abcdefghij" * 4 + '"tail'
            for _ in range(600):
                assert scan_until_quote(sample) == 40

            # Float normal + NaN exit boxing through direct method-exit stub
            for _ in range(400):
                assert float_exit(20, False) == 30.0
            for _ in range(20):
                assert math.isnan(float_exit(20, True))

            # Finalizer queue check on direct method-exit stub
            for _ in range(400):
                assert loop_with_finalizer(15, False) is None
            assert finalized == []
            for _ in range(5):
                assert loop_with_finalizer(15, True) is None
            assert len(finalized) == 5

            # Side-trace linking still produces exact results
            for _ in range(200):
                assert hot_side_branch(100) == 200
        """)
        for jit in ("on", "always"):
            with self.subTest(jit=jit):
                script_helper.assert_python_ok(
                    "-c", code, PYTHON_JIT=jit, PYTHON_TRACE="on")


class ModeTests(unittest.TestCase):
    """The frame traces give the same results under PYTHON_JIT=always, where
    the exits go to the baseline unit, and under the stress modes, where every
    exit happens"""

    def run_tests(self, **env):
        code = ("import unittest, test.test_trace_backend as m; "
                "unittest.main(module=m, defaultTest=['FrameTraceTests', "
                "'KernelTests', 'InlinedFrameTests'], exit=True, verbosity=0)")
        script_helper.assert_python_ok("-c", code, **env)

    def test_jit_always(self):
        self.run_tests(PYTHON_JIT="always")

    def test_stress_exits(self):
        self.run_tests(PYTHON_TRACE="exits")

    def test_stress_deopt(self):
        self.run_tests(PYTHON_TRACE="deopt", PYTHON_JIT="always")

    def test_stress_modes_force_exits(self):
        code = textwrap.dedent("""
            import _testinternalcapi as c, test.test_trace_backend as m
            seen = set()
            for n in range(2, 40):
                ins, snaps, head, jump = m.loop_trace([])
                t = c.trace_compile(ins, snaps, m.h.__code__, head)
                # The first run's countdown follows from the anchor's word
                # index; the later runs' from the exits' PRNG
                for _ in range(3):
                    assert c.trace_run(t, m.h, jump, (n, None, 1.0))[0] == (n, None)
                exits = c.trace_code_info(t)["exits"]
                seen.update(k for k, v in enumerate(exits) if v)
            print(c.trace_stress_mode(), sorted(seen))
        """)
        for mode in ("exits", "deopt"):
            with self.subTest(mode=mode):
                _, out, _ = script_helper.assert_python_ok(
                    "-c", code, PYTHON_TRACE=mode)
                name, seen = out.decode().split(" ", 1)
                self.assertEqual(name, mode)
                # Exits other than the loop's end and the guard before it
                self.assertNotEqual(eval(seen), [1])


if __name__ == "__main__":
    unittest.main()
