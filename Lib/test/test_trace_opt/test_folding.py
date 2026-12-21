import unittest
from test.test_trace_opt._support import *
from test.test_trace_opt._support import _EMIT



class TestFoldTests(unittest.TestCase):
    """A test row's facts are necessary for true: one that fails folds it to
    false.  Only a row declared `test(...) decides` folds to true when they
    all hold; each kind of row that tests more stays a test"""

    def folded(self, guard, row, *args):
        """Whether row(x, y, ...) folds after a guard of guard(x, y)"""
        ins = [I("trace.Arg", imm=0, rep="word", own="borrowed"),           # 0: x
               I("trace.Arg", imm=1, rep="word", own="borrowed"),           # 1: y
               I(guard, 0, 1),                                              # 2
               I("trace.Guard", 2, snap=0)]                                 # 3
        for a in args:
            if isinstance(a, int):
                continue
            ins.append(I("trace.Const", imm=nb_op(a), rep="i64"))
        operands = [a if isinstance(a, int) else len(ins) - 1 for a in args]
        ins += [I(row, *operands), I("trace.Result", len(ins), imm=0), I("trace.Return")]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        return row not in ops(out)

    def test_a_deciding_row_folds(self):
        self.assertEqual(capi.trace_op("val.ExactInt")[12], 1)
        self.assertTrue(self.folded("val.BothInlineInt", "val.ExactInt", 0))

    @support.subTests("guard", ["val.BothInlineInt", "val.BothInlineFloat"])
    def test_sufficient_sets_that_decide_fold(self, guard):
        # val.FloatOperands is true exactly when one of its sufficient sets
        # holds: two inline ints fail both, two inline floats hold the first
        self.assertTrue(self.folded(guard, "val.FloatOperands", 0, 1))

    @support.subTests("guard,row,args", [
        # FloatOperands(x, y) gives inline numbers: whether y is a float,
        # which each set of FloatOperands(y, x) needs, stays unknown
        ("val.FloatOperands", "val.FloatOperands", (1, 0)),
    ])
    def test_a_row_that_tests_more_stays(self, guard, row, args):
        self.assertFalse(self.folded(guard, row, *args))
        self.assertEqual(capi.trace_op(row)[12], 0)

    def test_an_exact_str_constant(self):
        # A test row whose test facts do not decide it: a failed fact on a
        # constant folds the row to false, while holding facts do not fold it
        # to true.
        for a, folds in ((backend.HARNESS.int_word(1), False),
                         (backend.HARNESS.object_word(["a"]), True)):
            with self.subTest(a=a):
                ins = [I("trace.Const", imm=a,
                         rep="word", own="uncounted"),                       # 0
                       I("trace.Arg", imm=0, rep="word", own="borrowed"),    # 1
                       I("val.FloatOperands", 0, 1),                         # 2
                       I("trace.Result", 2, imm=0), I("trace.Return")]
                out = optimize(ins)
                self.assertIsNone(out["verify_after"], out)
                self.assertEqual("val.FloatOperands" not in ops(out), folds)

    def test_val_from_object_does_not_fold_is_object_on_unknown_ptr(self):
        # val.FromObject(ptr) unboxes inlineable PyLong/PyFloat pointers into
        # inline-tagged PyValues where val.IsObject is False. Having only the
        # generic _PyJIT_FACT_OBJECT fact on ptr (without a proven exact
        # non-int/non-float type) MUST NOT fold away val.IsObject on the result.
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),          # 0
            I("val.IsObject", 0),                                       # 1
            I("trace.Guard", 1, snap=0),                                # 2
            I("val.AsObject", 0),                                       # 3 (OBJECT fact only)
            I("val.FromObject", 3, own="borrowed", keeper=0),           # 4
            I("val.IsObject", 4),                                       # 5: must NOT fold!
            I("trace.Result", 5, imm=0),                                # 6
            I("trace.Return"),                                          # 7
        ]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("val.IsObject"), 2, out)

        # Contrast: when ptr is proven exact list (never unboxed to inline
        # int/float), val.IsObject on val.FromObject(ptr) safely folds to True.
        ins_list = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),          # 0
            I("val.IsObject", 0),                                       # 1
            I("trace.Guard", 1, snap=0),                                # 2
            I("val.AsObject", 0),                                       # 3
            I("obj.LoadField", 3, field="Object.type", imm=-1),         # 4
            I("trace.Const", imm=id(list), rep="ptr"),                  # 5
            I("arith.Eq", 4, 5),                                        # 6
            I("trace.Guard", 6, snap=0),                                # 7: exact list
            I("val.FromObject", 3, own="borrowed", keeper=0),           # 8
            I("val.IsObject", 8),                                       # 9: folds to True
            I("trace.Result", 9, imm=0),                                # 10
            I("trace.Return"),                                          # 11
        ]
        out_list = optimize(ins_list, [dict(word=0)])
        self.assertIsNone(out_list["verify_after"], out_list)
        self.assertEqual(ops(out_list).count("val.IsObject"), 1, out_list)



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class EvaluationAdapterTests(unittest.TestCase):
    """Each called row has an evaluation adapter of one signature that calls
    its C function under its prototype (rop_jit_ops.adapter_lines)"""

    @classmethod
    def setUpClass(cls):
        cls.program = rop_check.load(sorted(rop_check.ROP_DIR.rglob("*.rop")))
        assert not cls.program.diagnostics
        cls.entries, cls.calls, _ = rop_jit_ops.table(cls.program)

    @staticmethod
    def args(text, symbol):
        """The arguments of the call of symbol in text"""
        start = text.index(f"{symbol}(") + len(symbol) + 1
        depth, out, cur = 0, [], ""
        for ch in text[start:]:
            if ch == ")" and depth == 0:
                break
            depth += ch in "({"
            depth -= ch in ")}"
            if ch == "," and depth == 0:
                out.append(cur)
                cur = ""
            else:
                cur += ch
        return out + [cur] if cur.strip() else out

    def call_line(self, i, call):
        lines = rop_jit_ops.adapter_lines(call, i, self.program)
        symbol = rop_jit_ops.call_symbol(call)
        return lines, next(line for line in lines if f"{symbol}(" in line)

    def test_every_call_has_an_adapter_that_matches_it(self):
        for i, call in enumerate(self.calls):
            with self.subTest(call=i):
                lines, line = self.call_line(i, call)
                self.assertEqual(lines[1], f"_PyTraceEval_{i}(const uint64_t *args, "
                                           "uint64_t *parts)")
                nparams = len(call.ctypes) + (
                    isinstance(call, rop_jit_ops.RowCall) and call.out is not None)
                symbol = rop_jit_ops.call_symbol(call)
                self.assertEqual(len(self.args(line, symbol)), nparams, line)

    def test_the_table_names_the_c_function_of_each_called_row(self):
        out = io.StringIO()
        rop_jit_ops.write_table(out, self.program, [])
        text = out.getvalue()
        self.assertNotIn("_PyTraceRow_", text)
        for e in self.entries:
            with self.subTest(op=e.name):
                if e.callee is None:
                    continue
                symbol = rop_jit_ops.call_symbol(self.calls[e.callee])
                callee = f"(const void *){symbol}" if (
                    e.lowering is rop_jit_ops.Lowering.CALL) else "NULL"
                self.assertIn(f", {callee}, _PyTraceEval_{e.callee}, ", text)

    def test_each_class_of_operand_converts_from_its_word(self):
        for ctype, struct, want in (
            ("int64_t", False, "(int64_t)args[3]"),
            ("PyObject *", False, "(PyObject *)(uintptr_t)args[3]"),
            ("double", False, "_PyTrace_BitsDouble(args[3])"),
            ("PyValueBorrow", False, "(PyValueBorrow){args[3]}"),
            ("_PyAttrRecipe", True, "*(const _PyAttrRecipe *)(uintptr_t)args[3]"),
        ):
            with self.subTest(ctype=ctype):
                self.assertEqual(rop_jit_ops.operand_c(ctype, 3, struct), want)

    def test_an_out_slot_is_the_last_operand(self):
        slotted = [(i, c) for i, c in enumerate(self.calls)
                   if isinstance(c, rop_jit_ops.RowCall) and c.slot is not None]
        self.assertTrue(slotted)
        for i, call in slotted:
            with self.subTest(call=i):
                lines, line = self.call_line(i, call)
                n = len(call.ctypes)
                symbol = rop_jit_ops.call_symbol(call)
                self.assertEqual(self.args(line, symbol)[-1].strip(),
                                 f"({call.out} *)(uintptr_t)args[{n}]", line)
                self.assertIn(f"    parts[_PyTRACE_PART_SLOT] = args[{n}];", lines)



class FoldRowTests(unittest.TestCase):
    """A pure row on constants folds through its evaluation adapter, which
    passes its double operands in the double registers"""

    def test_a_row_of_doubles_folds(self):
        for op, x, y, want in (("arith.MulDoubles", 1.5, 2.0, 3.0),
                               ("arith.SubDoubles", 1.25, 1.75, -0.5)):
            with self.subTest(op=op):
                out = optimize([I("trace.Const", imm=x, rep="f64"),
                                I("trace.Const", imm=y, rep="f64"),
                                I(op, 0, 1),
                                I("trace.Result", 2, imm=0), I("trace.Return")])
                self.assertIsNone(out["verify_after"], out)
                self.assertEqual(out["stats"]["folds"], 1)
                const = out["instructions"][0]
                self.assertEqual(const["op"], "trace.Const")
                self.assertEqual(backend.f64(const["imm"]), want)



class PartialTestTests(unittest.TestCase):
    """compact_ascii_str tests more than its facts state (an exact str):
    the facts that its operand has do not fold it to true"""

    # x == "]" proves x an exact str; x[0] (GetItem.Ascii) must still test
    # that x is compact ASCII.  Folded by the exact-str fact, the trace read
    # a Latin-1 string's character as an index into the ASCII singletons.
    PROGRAM = """
        def loop(xs):
            n = 0
            for x in xs:
                if x == "]":
                    n += 1
                if x[0] == "\\\\":
                    n += 2
                else:
                    n += 3
            return n
        print(loop(["a"] * 2000 + ["\\xe9", "\\\\", "\\xff"] * 3))
    """

    def test_compact_ascii_is_tested_on_an_exact_str(self):
        for jit, trace in (("on", "on"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", textwrap.dedent(self.PROGRAM), PYTHON_JIT=jit,
                    PYTHON_TRACE=trace, __isolated=False)
                self.assertEqual(res.out.decode().split(), ["6024"])

    def test_regular_expression_parser(self):
        # The case found: re's charset parser, under the test-mode pair
        script_helper.assert_python_ok(
            "-c", "import test.libregrtest.utils", PYTHON_JIT="always",
            PYTHON_TRACE="always", __isolated=False)



@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class PassCountTests(unittest.TestCase):
    """What each pass removes from the loops' traces"""

    def test_counts_per_pass(self):
        loops = [loop for loop in DIFF_LOOPS[:6] if loop != ("branching", "1000, 500")]
        rows = child(COUNTS_PROGRAM.format(loops=loops, masks=[m for _, m in PASS_STEPS]),
                     "always")
        by_loop = {}
        for name, mask, counts, opt, why in rows:
            self.assertEqual(why, "", name)
            by_loop.setdefault(name, []).append((mask, counts, opt))
        for name, steps in by_loop.items():
            with self.subTest(loop=name):
                # No pass adds an instruction, a guard, a load or a count
                for (_, a, _), (_, b, _) in zip(steps, steps[1:]):
                    for key in ("instructions", "guards", "loads", "refcounts"):
                        self.assertLessEqual(b[key], a[key], key)
                # Sharing leaves fewer snapshots than guards
                self.assertLess(steps[-1][1]["snapshots"], steps[0][1]["snapshots"])
        if support.verbose:
            print()
            for name, steps in by_loop.items():
                print(name)
                for (label, _), (_, n, opt) in zip(PASS_STEPS, steps):
                    print(f"  {label:10} ins {n['instructions']:3} guards {n['guards']:2} "
                          f"loads {n['loads']:2} refcounts {n['refcounts']:2} "
                          f"snapshots {n['snapshots']:2}  {opt}")



class ViewTests(unittest.TestCase):
    """An instruction read through the view of its op gives its named operands
    and immediate (pycore_jit_views.h)"""

    TRACE = args2() + [
        I("trace.Const", imm=5, rep="i64"),                 # 2
        I("arith.AddChecked", 2, 2, imm=0, snap=0),         # 3
        I("obj.LoadField", 0, field="List.size"),           # 4
        I("obj.LoadField", 0, 2, field="Frame.slots"),      # 5
        I("obj.StoreField", 0, 4, field="List.size"),       # 6
    ]

    def test_views_name_operands_and_immediates(self):
        self.assertEqual(capi.trace_view(self.TRACE, 2, "trace.Const"), {"value": 5})
        self.assertEqual(capi.trace_view(self.TRACE, 3, "arith.AddChecked"),
                         {"a": 2, "b": 2, "ncase": 0})
        load = capi.trace_view(self.TRACE, 4, "obj.LoadField")
        self.assertEqual((load["obj"], load["index"], load["field"]), (0, -1, "List.size"))
        indexed = capi.trace_view(self.TRACE, 5, "obj.LoadField")
        self.assertEqual((indexed["obj"], indexed["index"]), (0, 2))
        store = capi.trace_view(self.TRACE, 6, "obj.StoreField")
        self.assertEqual((store["obj"], store["index"], store["value"]), (0, -1, 4))

    @unittest.skipUnless(WITH_ASSERTIONS, "the view's check is an assert")
    def test_view_of_the_wrong_op_fails_the_assert(self):
        code = textwrap.dedent("""
            import _testinternalcapi as capi
            from test.test_trace_backend import I
            ins = [I("trace.Arg", imm=0, rep="ptr"), I("trace.Const", imm=1, rep="i64")]
            capi.trace_view(ins, 1, "arith.AddChecked")
        """)
        rc, out, err = script_helper.assert_python_failure("-c", code)
        self.assertIn(b"ins->op == op", err)


if __name__ == "__main__":
    unittest.main()
