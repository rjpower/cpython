import unittest
from test.test_trace_backend._support import *
from test.test_trace_backend._support import _has_c_backtrace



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
                   I("core.Guard", 1, snap=0),
                   I("val.AsDouble", 0) if as_double
                   else I("core.Const", imm=0.0, rep="f64"),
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
            I("core.Const", imm=0.0, rep="f64"),      # 2
            I("core.Const", imm=0, rep="i64"),        # 3
            I("core.Const", imm=1, rep="i64"),        # 4
            I("trace.Loop"),                           # 5
            I("core.Phi", 3, 11),                     # 6 i
            I("core.Phi", 2, 12),                     # 7 acc
            I("trace.Result", 7, imm=0),               # 8
            I("arith.Lt", 6, 0),                       # 9
            I("core.Guard", 9, snap=0),               # 10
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
            I("core.Const", imm=0, rep="size"),                  # 3
            I("core.Const", imm=1, rep="size"),                  # 4
            I("trace.Loop"),                                      # 5
            I("core.Phi", 3, 15),                                # 6 i
            I("core.Phi", 3, 16),                                # 7 count
            I("trace.Result", 7, imm=0),                          # 8
            I("arith.Lt", 6, 2),                                  # 9
            I("core.Guard", 9, snap=0),                          # 10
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
                ins += [I("core.Const", imm=0, rep="size"),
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
            I("core.Const", imm=0, rep="i64"),                    # 1
            I("core.Const", imm=1, rep="i64"),                    # 2
            I("core.Const", imm=2**60, rep="i64"),                # 3
            I("trace.Loop"),                                       # 4
            I("core.Phi", 1, 13),                                 # 5 i
            I("core.Phi", 1, 14),                                 # 6 count
            I("trace.Result", 6, imm=0),                           # 7
            I("arith.Lt", 5, 0),                                   # 8
            I("core.Guard", 8, snap=0),                           # 9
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
        ins = [I("trace.Arg", imm=0, rep="i64"), I("core.Const", imm=1, rep="i64")]
        ins += [I("arith.Add", 0, 1) for _ in range(n)]
        acc = 2
        for v in range(3, 2 + n):
            ins.append(I("arith.Add", acc, v))
            acc = len(ins) - 1
        return ins + [I("trace.Result", acc, imm=0), I("trace.Return")]

    def test_spill_slots_are_reused(self):
        """out[0] = 40 * 30 * (in[0] + 1): in 40 rounds, 30 values are live
        together and then summed, so each round reuses the last one's slots"""
        ins = [I("trace.Arg", imm=0, rep="i64"), I("core.Const", imm=1, rep="i64"),
               I("core.Const", imm=0, rep="i64")]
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
        """Kernel traces with core.Slot allocations above 4 KiB (both
        unrolled <= 16 KiB and looped > 16 KiB stack probes) compile, run,
        return and exit cleanly; frames above 64 KiB raise OverflowError."""
        for nslots, slot_size in ((6, 1024), (24, 1024)):
            with self.subTest(nslots=nslots, slot_size=slot_size):
                ins = [
                    I("trace.Arg", imm=0, rep="i64"),           # 0 flag
                    I("trace.Arg", imm=1, rep="size"),          # 1 x
                    I("core.Const", imm=0, rep="i64"),         # 2
                ]
                slot_refs = []
                for _ in range(nslots):
                    slot_refs.append(len(ins))
                    ins.append(I("core.Slot", imm=slot_size, rep="ptr"))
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
                ins.append(I("core.Guard", cmp_ref, snap=0))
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
        too_big = [I("core.Slot", imm=1024, rep="ptr") for _ in range(65)]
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
                       I("core.Const", imm=1, rep="i64")]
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
                I("core.Const", imm=0, rep="i64"),                   # 15
                I("core.Const", imm=1, rep="i64"),                   # 16
                I("trace.Loop")]                                      # 17
        phis = list(range(18, 18 + m))
        counter = 18 + m
        ins += [I("core.Phi", k, phis[(k + 1) % m]) for k in range(m)]
        inc = counter + 3 + m
        ins += [I("core.Phi", 15, inc)]
        ins += [I("trace.Result", phis[k], imm=k) for k in range(m)]
        ins += [I("arith.Lt", counter, 14), I("core.Guard", len(ins), snap=0),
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
        ins += [I("core.Const", imm=0.5, rep="f64"),                 # 15 acc0
                I("core.Const", imm=0, rep="i64"),                   # 16
                I("core.Const", imm=1, rep="i64"),                   # 17
                I("core.Const", imm=0, rep="i64"),                   # 18
                I("core.Const", imm=3, rep="i64"),                   # 19 n
                I("trace.Loop")]                                      # 20
        phis = list(range(21, 21 + m))
        acc, counter = 21 + m, 22 + m
        call, inc = counter + 1 + m + 3, counter + 1 + m + 4
        ins += [I("core.Phi", k, phis[(k + 1) % m]) for k in range(m)]
        ins += [I("core.Phi", 15, call), I("core.Phi", 16, inc)]
        ins += [I("trace.Result", phis[k], imm=k) for k in range(m)]
        ins += [I("trace.Result", acc, imm=m),
                I("arith.Lt", counter, 19),
                I("core.Guard", counter + 1 + m + 1, snap=0),
                I("arith.FloatPower", acc, phis[0], imm=0, snap=0),
                I("arith.Add", counter, 17)]
        self.assertEqual(ins[call]["op"], "arith.FloatPower")
        t = kernel(ins, [dict(word=0)])
        args = [1.5 * k - 4 for k in range(m)]
        status, out, _ = run_kernel(t, *args)
        self.assertEqual(status, 1)
        n = 3
        self.assertEqual([f64(w) for w in out[:m]], [args[(k + n) % m] for k in range(m)])
        x = get_program().externs["arith.FloatPower"]
        want = 0.5
        for k in range(n):
            want = HARNESS.leaves.call(x, [want, args[k]])[1][0]
        self.assertNotEqual(want, 0.5)
        self.assertEqual(f64(out[m]), want)



class RegisterManagerTests(unittest.TestCase):
    """Values that cross calls keep a slot and take registers in holds;
    constants take no location; fixed registers (Python/trace_alloc.c)"""

    def power(self, x, y):
        return HARNESS.leaves.call(get_program().externs["arith.FloatPower"], [x, y])[1][0]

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
               I("core.Const", imm=0, rep="i64"),               # 1
               I("core.Const", imm=big, rep="i64"),             # 2
               I("core.Const", imm=1.25, rep="f64"),            # 3
               I("core.Const", imm=0.5, rep="f64"),             # 4
               I("core.Const", imm=1, rep="i64"),               # 5
               I("trace.Loop"),                                  # 6
               I("core.Phi", 1, 14),                            # 7 i
               I("core.Phi", 2, 15),                            # 8 w
               I("core.Phi", 3, 17),                            # 9 x
               I("trace.Result", 8, imm=0),                      # 10
               I("trace.Result", 9, imm=1),                      # 11
               I("arith.Lt", 7, 0),                              # 12
               I("core.Guard", 12, snap=0),                     # 13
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
               I("core.Const", imm=1, rep="i64")]               # 4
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
        field_domains = {
            f"{lay.name}.{f.name}": rop_jit_ops.field_domain(lay, f)
            for lay, f in rop_jit_ops.fields(get_program())
        }
        for path, (offset, size, shape, rep, signed, owned) in self.fields():
            if shape != "scalar" or rep in ("f64", "any", "none"):
                continue
            dom = field_domains[path]
            load_op = rop_jit_ops.domain_field_op(dom, "load")
            store_op = rop_jit_ops.domain_field_op(dom, "store")
            buf = ctypes.create_string_buffer(offset + 24)
            base = ctypes.addressof(buf)
            pattern = self.PATTERN & ((1 << 8 * size) - 1)
            buf[offset:offset + size] = pattern.to_bytes(size, "little")
            load = kernel([I("trace.Arg", imm=0, rep="ptr"),
                           I(load_op, 0, field=path),
                           I("trace.Result", 1, imm=0),
                           I("trace.Return")])
            with self.subTest(field=path, op="load"):
                self.assertEqual(run_kernel(load, base)[1][0],
                                 self.extend(pattern, size, signed))
            store = [I("trace.Arg", imm=0, rep="ptr"),
                     I("trace.Arg", imm=1, rep=rep),
                     I(store_op, 0, 1, field=path)]
            if owned and store_op in ("obj.StoreField", "frame.WriteSlot"):
                store.append(I("trace.Result", 2, imm=0))
            store.append(I("trace.Return"))
            status, out, _ = run_kernel(kernel(store), base, self.VALUE)
            with self.subTest(field=path, op="store"):
                value = self.VALUE & ((1 << 8 * size) - 1)
                self.assertEqual(buf[offset:offset + size], value.to_bytes(size, "little"))
                self.assertEqual(buf[offset + size:offset + size + 8], bytes(8))
                if owned and store_op in ("obj.StoreField", "frame.WriteSlot"):
                    self.assertEqual(out[0], pattern)
            checked += 1
        self.assertGreater(checked, 40)

    def test_array_elements(self):
        "A pointed array's and an inline array's elements, by constant and by index"
        import ctypes
        checked = 0
        field_domains = {
            f"{lay.name}.{f.name}": rop_jit_ops.field_domain(lay, f)
            for lay, f in rop_jit_ops.fields(get_program())
        }
        for path, (offset, size, shape, rep, signed, owned) in self.fields():
            if shape == "scalar" or rep in ("f64", "any", "none") or size not in (1, 2, 4, 8):
                continue
            dom = field_domains[path]
            load_op = rop_jit_ops.domain_field_op(dom, "load")
            store_op = rop_jit_ops.domain_field_op(dom, "store")
            elems = ctypes.create_string_buffer(8 * size + 8)
            obj = ctypes.create_string_buffer(offset + 8 * size + 8)
            array = ctypes.addressof(elems) if shape == "pointed" else ctypes.addressof(obj) + offset
            if shape == "pointed":
                obj[offset:offset + 8] = array.to_bytes(8, "little")
            data = (ctypes.c_char * (8 * size)).from_address(array)
            for i in range(8):
                data[i * size:(i + 1) * size] = ((0x80 + i) * 0x0101010101010101 & (
                    (1 << 8 * size) - 1)).to_bytes(size, "little")
            addr_ins = (I("frame.SlotAddr", 0)
                        if path == "Frame.slots"
                        else I(load_op, 0, field=path, imm=-1))
            ins = [I("trace.Arg", imm=0, rep="ptr"),
                   I("trace.Arg", imm=1, rep="size"),
                   I(load_op, 0, field=path, imm=3),
                   I(load_op, 0, 1, field=path),
                   addr_ins,
                   I("trace.Result", 2, imm=0),
                   I("trace.Result", 3, imm=1),
                   I("trace.Result", 4, imm=2),
                   I(store_op, 0, 1, 2, field=path),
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



class FactProofTests(unittest.TestCase):
    """The verifier proves every fact a frame trace relies on from the trace
    alone (Python/trace_facts.c): a guard, a row's result or a constant's
    bits, never an annotation"""

    def verify(self, a_ins):
        ins, snaps, _, _ = loop_trace(a_ins)
        return capi.trace_verify(ins, snaps, False)

    def test_required_fact_needs_a_proof(self):
        x = I("frame.LoadSlot", 0, field="Frame.slots", imm=SLOT["x"], own="borrowed",
              keeper=0)
        msg = self.verify([x, I("val.IntScaled", 3)])
        self.assertIsNotNone(msg)
        self.assertIn("val.IntScaled needs val.IsInlineInt(%3)", msg)
        # The guard of the row's test proves it
        self.assertIsNone(self.verify([x, I("val.BothInlineInt", 3, 3),
                                       I("core.Guard", 4, snap=4), I("val.IntScaled", 3)]))
        # A guard of another fact does not
        msg = self.verify([x, I("val.Present", 3), I("core.Guard", 4, snap=4),
                           I("val.IsObject", 3), I("core.Guard", 6, snap=4),
                           I("val.IntScaled", 3)])
        self.assertIn("val.IntScaled needs val.IsInlineInt(%3)", msg)

    def test_result_fact_is_a_proof(self):
        # val.FromIntScaled ensures an inline int
        self.assertIsNone(self.verify([
            I("core.Const", imm=5 * S, rep="scaled"),
            I("val.FromIntScaled", 3, own="uncounted"),
            I("val.IntScaled", 4),
        ]))

    def test_fact_holds_after_its_guard_only(self):
        x = I("frame.LoadSlot", 0, field="Frame.slots", imm=SLOT["x"], own="borrowed",
              keeper=0)
        msg = self.verify([x, I("val.BothInlineInt", 3, 3), I("val.IntScaled", 3),
                           I("core.Guard", 4, snap=4), I("core.Const", imm=S, rep="scaled")])
        self.assertIn("val.IntScaled needs val.IsInlineInt(%3)", msg)

    def phi_loop(self, back_guard):
        """A loop carrying a word phi, an inline int on entry; its back value
        is a home load, guarded or not"""
        ins = [
            I("core.Frame"),                                                  # 0
            I("frame.LoadSlot", 0, field="Frame.slots", imm=SLOT["i"],
              own="uncounted"),                                                # 1
            I("val.BothInlineInt", 1, 1),                                      # 2
            I("core.Guard", 2, snap=0),                                       # 3
            I("trace.Loop"),                                                   # 4
            I("core.Phi", 1, 7 if back_guard else 6, rep="word",
              own="uncounted"),                                                # 5
            I("frame.LoadSlot", 0, field="Frame.slots", imm=SLOT["n"],
              own="uncounted"),                                                # 6
        ]
        if back_guard:
            ins[5]["args"] = (1, 6)
            ins += [I("val.BothInlineInt", 6, 6), I("core.Guard", 7, snap=0)]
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
        x = I("frame.LoadSlot", 0, field="Frame.slots", imm=SLOT["obj"], own="borrowed",
              keeper=0)
        exact = [x, I("val.Present", 3), I("core.Guard", 4, snap=4),
                 I("val.IsObject", 3), I("core.Guard", 6, snap=4),
                 I("val.AsObject", 3), I("obj.LoadField", 8, field="Object.type", imm=-1),
                 I("core.Const", imm=id(bool), rep="ptr"), I("arith.Eq", 9, 10),
                 I("core.Guard", 11, snap=4)]
        use = I("val.BoolIsTrue", 3)
        self.assertIsNone(self.verify(exact + [use]))
        msg = self.verify(exact[:5] + [use])
        self.assertIn("val.BoolIsTrue needs obj.IsExact(%3) of bool", msg)

    def test_uncounted_claim_needs_a_proof(self):
        """A word that claims to own no count does, by its facts, where the
        backend and pass 7 leave it uncounted"""
        x = I("frame.LoadSlot", 0, field="Frame.slots", imm=SLOT["x"], own="uncounted")
        close = [I("own.Close", 3, snap=4), I("core.Const", imm=S, rep="scaled")]
        msg = self.verify([x] + close)
        self.assertIsNotNone(msg)
        self.assertIn("%4: %3 claims no count where it is counted", msg)
        guard = [I("val.BothInlineInt", 3, 3), I("core.Guard", 4, snap=4)]
        self.assertIsNone(self.verify([x] + guard + [I("own.Close", 3, snap=4),
                                                      I("core.Const", imm=S, rep="scaled")]))
        # A constant's claim is its bits': None is immortal, a new list is not
        def homed(obj):
            return self.verify([I("core.Const", imm=HARNESS.object_word(obj), rep="word",
                                  own="uncounted")])
        self.assertIsNone(homed(None))
        keep = []
        msg = homed(keep)
        self.assertIsNotNone(msg)
        self.assertIn("%3 claims no count in a snapshot's home", msg)


if __name__ == "__main__":
    unittest.main()
