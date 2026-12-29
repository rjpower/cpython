import unittest
from test.test_trace_backend._support import *
from test.test_trace_backend._support import _has_c_backtrace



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
        for name in sorted(rop_jit_ops.machine_ops(get_program())):
            x = get_program().externs.get(name)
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
            x = get_program().externs[row]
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
            x = get_program().externs[row]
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
        """test.BoolDirty's C function returns a bool in al with the
        rest of rax set: the payload is extended from its width and a case
        is tested at it"""
        ins = [I("trace.Arg", imm=0, rep="i64"), I("test.BoolDirty", 0),
               I("trace.Result", 1, imm=0), I("trace.Return")]
        t = kernel(ins)
        for a, want in ((0, 0), (1, 1), (-1, 1), (1 << 40, 1)):
            with self.subTest(a=a):
                status, out, _ = run_kernel(t, a)
                self.assertEqual((status, out[0]), (0, want))
        for case in (0, 1):
            ins = [I("trace.Arg", imm=0, rep="i64"),
                   I("test.BoolCases", 0, imm=case, snap=0), I("trace.Return")]
            t = kernel(ins, [dict(word=0)])
            for a in (0, 1, 1 << 40):
                with self.subTest(case=case, a=a):
                    self.assertEqual(run_kernel(t, a)[0] == 0, (a != 0) == (case == 0))

    @unittest.skipUnless(hasattr(capi, "honesty_run"), "honesty scopes need an assert build")
    @unittest.skipUnless(sys.platform.startswith("linux"),
                         "inline JIT honesty scopes require ELF static TLS")
    def test_a_call_runs_under_its_honesty_scope(self):
        """A trace sets each extern call's honesty scope (pycore_honesty.h)
        around it: test.Dishonest allocates when its operand is not 0,
        which its scope forbids; the scope ends with the call"""
        code = textwrap.dedent("""
            import _testinternalcapi as capi
            ins = [dict(op="trace.Arg", args=(), imm=0, rep="i64"),
                   dict(op="test.Dishonest", args=(0,)),
                   dict(op="trace.Result", args=(1,), imm=0), dict(op="trace.Return", args=())]
            t = capi.trace_compile(ins, [])
            status, out, _ = capi.trace_kernel_run(t, [0])
            assert (status, out[0]) == (0, 0)
            print([object() for _ in range(3)] and "honest", flush=True)
            capi.trace_kernel_run(t, [1])
        """)
        rc, out, err = script_helper.assert_python_failure("-c", code, PYTHONHONESTY="")
        self.assertIn(b"honest", out)
        self.assertIn(b"dishonest extern test.Dishonest", err)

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
                   I("core.Const", imm=invert, rep="bool"),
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
            ins.append(I("core.Const", imm=b, rep="i64"))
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


if __name__ == "__main__":
    unittest.main()
