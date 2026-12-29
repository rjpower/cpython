import unittest
from test.test_rop_generator._support import *
from test.test_rop_generator._support import (
    _arm_entries, _cases_text, _lower_subset, _mutated_files,
    _parse_rop, _program, _rop_files, _source_files,
    _templates, _trace_ops_table,
)

class AdaptationRoleTests(unittest.TestCase):
    """The adaptation role is declared (`adapts(...)`), the checker holds it
    to the body, and the record and the templates read it (jit.md §6.3)"""

    ADD = "  feedback(read(entry), write(entry), write(handler))\n  adapts(quiet: run)\n"

    @classmethod
    def setUpClass(cls):
        cls.program = products().program

    def test_the_record_and_templates_read_the_declaration(self):
        adapting = {n for n, m in self.program.macros.items()
                    if rop_record.is_adaptation(m) is not None}
        self.assertIn("fb.AdaptBeforeUseAdd", adapting)
        self.assertTrue(all(n.startswith("fb.AdaptBeforeUse") for n in adapting), adapting)
        self.assertEqual({rop_record.is_adaptation(self.program.macros[n]) for n in adapting},
                         {"run"})
        self.assertEqual({n for n in self.program.externs
                          if rop_templates.counter_only(self.program, n)}, {"fb.Tick", "fb.Backoff"})

    def test_an_undeclared_adaptation_is_refused(self):
        msgs = edited_diagnostics("add.rop", self.ADD,
                                  "  feedback(read(entry), write(entry), write(handler))\n")
        self.assertIn("fb.AdaptBeforeUseAdd: a macro that writes the word's feedback and "
                      "leaves quietly by run adapts: declare adapts(quiet: run)", msgs)

    def test_a_declaration_the_body_contradicts_is_refused(self):
        msgs = edited_diagnostics("add.rop", self.ADD, self.ADD.replace("run)", "changed)"))
        self.assertTrue(any(m.startswith("fb.AdaptBeforeUseAdd: adapts(quiet: changed)")
                            for m in msgs), msgs)
        msgs = edited_diagnostics("add.rop", self.ADD, self.ADD.replace(
            "write(entry), write(handler)", "read(handler)"))
        self.assertTrue(any(m.startswith("fb.AdaptBeforeUseAdd: adapts(quiet: run)")
                            for m in msgs), msgs)

    def test_a_counter_extern_declares_it(self):
        tick = "  feedback(read(counter), write(counter))\n  adapts(counter)\n"
        msgs = edited_diagnostics("call.rop", tick, "  feedback(read(counter), write(counter))\n")
        self.assertIn("fb.Tick: an extern whose feedback is the word's counter alone schedules "
                      "adaptation: declare adapts(counter)", msgs)
        msgs = edited_diagnostics("call.rop", tick, tick.replace(
            "read(counter), write(counter)", "read(counter), write(entry)"))
        self.assertTrue(any(m.startswith("fb.Tick: adapts(counter) is an extern's") for m in msgs), msgs)


class TraceContractTests(unittest.TestCase):
    """Contracts the generator checks for the trace compiler (jit.md §3.2,
    §6.3): each requirement no value's facts state has a witness, each hot
    edge declares what settles it, and a candidate's admission is decided"""

    @classmethod
    def setUpClass(cls):
        cls.products = products()
        tpls, _, _ = _templates()
        cls.tpls = {t.arm: t for t in tpls}
        cls.entries = {rop_jit_ops.op_id(e.name): e
                       for e in _trace_ops_table()[0]}

    def ops_of(self, tpl):
        return [op for b in tpl.blocks for op in b.ops]

    def test_each_witnessed_requirement_names_its_check(self):
        for arm in ("GetItem.UnicodeAsciiChar",):
            with self.subTest(arm=arm):
                tpl = self.tpls[arm]
                ops = self.ops_of(tpl)
                (op, by, want, by_case), = tpl.witnesses
                self.assertEqual(self.entries[ops[op].op].witnessed, ("obj.InBounds(k, v)",))
                self.assertEqual(want, 1)
                self.assertEqual(by_case, 0)
                # The witness is the Bool a cf.Check of the arm tested
                checks = [o.args[0] for o in ops if o.code is rop_templates.Code.CHECK]
                self.assertIn(by, checks)

    def test_every_traceable_row_has_its_witnesses(self):
        for tpl in self.tpls.values():
            if not tpl.traceable:
                continue
            ops = self.ops_of(tpl)
            for i, op in enumerate(ops):
                e = self.entries.get(op.op)
                if e is None or not e.witnessed:
                    continue
                with self.subTest(arm=tpl.arm, op=e.name):
                    self.assertEqual(sum(w[0] == i for w in tpl.witnesses), len(e.witnessed))

    def test_inlined_calls_are_declared(self):
        # The arms whose callee the trace compiler inlines declare it, and
        # each one's template is traceable and enters the callee's frame
        program = self.products.program
        inlines = {name for name, arm in program.arms.items() if arm.inlines}
        self.assertEqual(inlines, {"Call.Exact", "Call.BoundExact", "Call.PyGeneral",
                                   "CallKw.Plan", "Call.Init", "Add.PyMethod",
                                   "Binary.PyMethod"})
        for name in inlines:
            with self.subTest(arm=name):
                self.assertTrue(self.tpls[name].traceable)
                self.assertTrue(self.tpls[name].enters)

    def test_a_generic_call_inlines_the_callee_its_log_entered(self):
        # The generic call arm names the row that classifies the logged callee
        # and the inlinable arm each case becomes; the table carries them
        logged = rop_record.logged_callees(self.products.program,
                                           self.products.program.arms["Call.Generic"])
        self.assertEqual(logged.generic, "Call.Generic")
        self.assertEqual([arm for _, arm in logged.cases], ["Call.Exact", "Call.BoundExact"])
        for _, arm in logged.cases:
            self.assertTrue(self.products.program.arms[arm].inlines)

    def test_an_undue_logged_inlines_declaration_is_refused(self):
        for old, new, why in [
                ("bound_exact -> py.Call.BoundExact", "bound_exact -> py.Call.Exact",
                 "the adaptation installs"),
                ("bound_exact -> py.Call.BoundExact", "no_such_case -> py.Call.BoundExact",
                 "has no case no_such_case"),
                ("cases(exact(), bound_exact(), other())\n  effects(reads, writes(CallEntry.*))\n  feedback(write(entry))",
                 "cases(exact(), bound_exact(), other())\n  effects(reads, writes(Frame.*))\n  feedback(write(entry))",
                 "it may only read and fill the entry")]:
            with self.subTest(old=old, new=new):
                program = mutated_program("calls.rop", old, new)
                self.assertEqual(program.diagnostics, ())
                with self.assertRaisesRegex(rop_record.RecordError, why):
                    rop_record.logged_callees(program, program.arms["Call.Generic"])

    def test_an_undue_inlines_declaration_is_refused(self):
        for line, name, why in [
                ("arm py.Call.BoundMethod2(args: [a0: Src]) split", "Call.BoundMethod2",
                 "it does not enter a frame"),
                ("arm py.Call.Observed split observes", "Call.Observed",
                 "its template is not traceable")]:
            with self.subTest(line=line):
                products = edited_products("calls.rop", [(line + "\n", line + " inlines\n")],
                                           arms=(name,))
                with self.assertRaisesRegex(rop_jit_ops.ContractError,
                                            f"{name}: declared inlines, but {why}"):
                    rop_templates.build_all(products)

    def test_a_requirement_no_check_establishes_is_refused(self):
        # The bound comes from a join of two cases: the verifier proves it at
        # ^Within, but no single check or case edge the trace can carry establishes it
        products = edited_products("items.rop", [
            ("""  %str_in_bounds = obj.StrInBounds %l, %i : Bool
  cf.Check %str_in_bounds
  %item = obj.UnicodeAsciiChar %l, %i : Maybe<B>""",
             """  obj.StrInBoundsProbe %l, %i -> yes ^Within, no ^Within
^Within:
  %item = obj.UnicodeAsciiChar %l, %i : Maybe<B>"""),
            ("// The cached one-character string of an ASCII character at an in-bounds index", """\
extern obj.StrInBoundsProbe(%v: B, %k: B)
  cases(yes(), no())
  effects(reads)
  requires(obj.IsExact(v, str), val.IsInlineInt(k))
  ensures(yes.obj.InBounds(k, v), no.obj.InBounds(k, v))
  c _PyRop_StrInBoundsProbe as bool_cases
  evidence(review: "r", contract: "c");

// The cached one-character string of an ASCII character at an in-bounds index"""),
        ], arms=("GetItem.UnicodeAsciiChar",))
        with self.assertRaisesRegex(rop_jit_ops.ContractError,
                                    "obj.UnicodeAsciiChar: requires obj.InBounds"):
            rop_templates.build_all(products)

    def test_every_hot_edge_declares_its_settlement(self):
        for tpl in self.tpls.values():
            # A backedge's template is never expanded: its poll is the loop's
            if not tpl.traceable or tpl.backedge:
                continue
            defs = rop_templates.definitions(tpl)
            for b in rop_templates.hot_blocks(tpl):
                term = tpl.blocks[b].ops[-1]
                edges = rop_templates.term_edges_of(tpl, term)
                if term.code not in (rop_templates.Code.BRANCH, rop_templates.Code.CASES):
                    continue
                with self.subTest(arm=tpl.arm, block=tpl.blocks[b].label):
                    self.assertTrue(all(e.settle is not rop_templates.Settle.NONE
                                        for e in edges))
                    if edges[0].settle is rop_templates.Settle.FACTS:
                        cond = (defs.get(term.args[0][1])
                                if term.code is rop_templates.Code.BRANCH else term)
                        if cond is None or cond.op == "_PyJIT_OP_arith_Eq":
                            # A type test of a logged operand: an exact-type
                            # test macro's result (rop_templates.type_tested)
                            continue
                        self.assertTrue(self.entries[cond.op].tests_decide)

    def test_an_edge_with_no_settlement_is_refused(self):
        # obj.ExactStr branches on val.IsObject, which the logged facts
        # settle because it decides; facts only necessary settle nothing
        before = self.tpls["Add.Text"]
        self.assertTrue(before.traceable)
        # The edit leaves the inlined call arms untraceable too, which their
        # `inlines` declarations refuse: they go
        undeclared = {"calls.rop": [(f"arm py.{arm} split inlines in_place\n",
                                     f"arm py.{arm} split in_place\n")
                                    for arm in ("Call.Exact", "Call.BoundExact", "Call.Init",
                                                "CallKw.Plan", "Call.PyGeneral")]}
        undeclared["add.rop"] = [("arm py.Add.PyMethod split inlines\n",
                                  "arm py.Add.PyMethod split\n")]
        undeclared["numeric.rop"] = [("arm py.Binary.PyMethod split inlines\n",
                                      "arm py.Binary.PyMethod split\n")]
        products = edited_products("val.rop", [("test(val.IsObject(v)) decides",
                                                "test(val.IsObject(v))")], undeclared,
                                   arms=("Add.Text",))
        tpls, _, _ = rop_templates.build_all(products)
        after = next(t for t in tpls if t.arm == "Add.Text")
        self.assertFalse(after.traceable)
        self.assertIn("is not settled by the log", after.reason)

    def test_admission_is_decided_by_declared_facts(self):
        F = rop_jit_ops.Fact
        program = self.products.program
        decided = {arm: rop_templates.admission_decided(program, program.arms[arm])
                   for arm in ("TestBranch.Set_CONTAINS", "TestBranch.Dict_CONTAINS",
                               "Binary.Int", "Add.Int", "GetItem.ListIndex",
                               "GetItem.Getitem", "Binary.Float_NB_MULTIPLY", "IterOpen.Self",
                               "IterOpen.Indexed")}
        # GetItem.Getitem's only test (obj.GetItemFrameReady) declares no
        # facts: the log's facts never select it (unit RF's deltablue log).
        # IterOpen.Indexed checks mode == ORDINARY_ITER (so YIELD_FROM never
        # specializes to it from operand facts alone).
        self.assertEqual(decided, {"TestBranch.Set_CONTAINS": True,
                                   "TestBranch.Dict_CONTAINS": True,
                                   "Binary.Int": True, "Add.Int": True,
                                   "GetItem.ListIndex": True, "GetItem.Getitem": False,
                                   "Binary.Float_NB_MULTIPLY": True, "IterOpen.Self": True,
                                   "IterOpen.Indexed": False})
        self.assertIn(F.EXACT_ANY_SET,
                      [f for f, *_ in self.tpls["TestBranch.Set_CONTAINS"].admits])
        self.assertIn(F.EXACT_ANY_DICT,
                      [f for f, *_ in self.tpls["TestBranch.Dict_CONTAINS"].admits])
        self.assertIn(F.ITER_SELF, [f for f, *_ in self.tpls["IterOpen.Self"].admits])
        # A candidate that settles a case from the trail is not selectable:
        # a generic word's log holds the generic arm's trail
        for arm, selectable in (("TestBranch.Set_CONTAINS", False),
                                ("TestBranch.Dict_CONTAINS", False),
                                ("Binary.Float_NB_MULTIPLY", True), ("IterOpen.Self", True),
                                ("Unpack.Tuple", True)):
            with self.subTest(arm=arm):
                self.assertIs(self.tpls[arm].decided, selectable)
        # val.FloatOperands: its two deciding sets are one group of
        # alternatives (an inline float and an inline number, either way)
        alternatives = {(f, pos, k) for f, pos, _, g, k in self.tpls["Binary.Float_NB_MULTIPLY"].admits
                        if g == 1}
        self.assertEqual(alternatives, {(F.INLINE_FLOAT, 1, 0), (F.INLINE_NUMBER, 2, 0),
                                        (F.INLINE_NUMBER, 1, 1), (F.INLINE_FLOAT, 2, 1)})
        # Only facts the log records admit: a bound stays a runtime guard
        for tpl in self.tpls.values():
            with self.subTest(arm=tpl.arm):
                self.assertNotIn(F.COMPACT_ASCII, [f for f, *_ in tpl.admits])


class ArmSignatureTests(unittest.TestCase):
    """An arm's signature (`arm F.A(args: [obj: Src])`): the elements of a
    list it reads, admitted only at that length, and the declared types of
    its operands"""

    @classmethod
    def setUpClass(cls):
        cls.products = products()

    def diagnostics(self, filename, old, new):
        program = mutated_program(filename, old, new)
        return [d.message for d in program.diagnostics]

    def test_the_signature_names_the_elements_and_the_types(self):
        arms = self.products.program.arms
        (args,) = arms["Call.Bound2"].signature
        self.assertEqual(args.operand, "args")
        self.assertEqual([e.name for e in args.elements], ["a0", "a1"])
        (parts,) = arms["BuildText.Template"].signature
        self.assertEqual([(e.name, e.test.builtin.name) for e in parts.elements],
                         [("strings", "tuple"), ("interpolations", "tuple")])
        (container,) = arms["AddElement.Append"].signature
        self.assertEqual((container.operand, container.elements), ("container", None))
        self.assertEqual(container.test.kind, rop_catalog.TestKind.exact)
        (exc,) = arms["Intrinsic.StopIteration"].signature
        self.assertEqual(exc.test.kind, rop_catalog.TestKind.exception)
        (ids,) = arms["IntrinsicPair.Attr"].signature
        self.assertEqual(ids.test.members, ("INTRINSIC_GETATTR", "INTRINSIC_SETATTR"))
        # The printer writes the signature back
        line = next(l for l in rop_print.print_file(
            _parse_rop(ROOT / "Python" / "register_ops" / "calls.rop")[1]
        ).splitlines() if l.startswith("arm py.Call.Bound2("))
        self.assertTrue(line.startswith("arm py.Call.Bound2(args: [a0: Src, a1: Src])"), line)

    def test_an_over_long_refinement_is_refused(self):
        # PatternClass's span count is a 12-bit field
        many = ", ".join(f"e{i}: Src" for i in range(4096))
        found = self.diagnostics(
            "patterns.rop", "(parts: [subject: Src, cls: Src, names: Src<tuple>])",
            f"(parts: [subject: Src, cls: Src, names: Src<tuple>, {many}])")
        self.assertIn("parts names 4099 elements, but its count field holds at most 4095",
                      found)

    def test_a_refined_list_goes_to_a_row_only_with_its_count(self):
        # A row that neither spends the list nor reads only its self slot
        # gets the element values
        found = self.diagnostics(
            "calls.rop", "  %x0 = frame.Use a0 : B\n  call.Bound1 %binding, %x0",
            "  %fv = frame.Use fn : B\n"
            "  %pt = call.PythonTarget %thread, %frame, %fv, args : Bool\n"
            "  %x0 = frame.Use a0 : B\n  call.Bound1 %binding, %x0")
        self.assertEqual(found, ["call.PythonTarget receives args, which the arm refines: pass "
                                 "the element values it reads, not the list"])
        # The retirements spend it, and the self-slot rows read the slot only
        self.assertEqual(self.products.program.diagnostics, ())

    def test_an_element_is_borrowed(self):
        found = self.diagnostics(
            "calls.rop", "  %x0 = frame.Use a0 : B\n  call.Bound1 %binding, %x0",
            "  %x0 = own.Take a0 : O\n  call.Bound1 %binding, %x0")
        self.assertTrue(any("a0" in m and "element" in m for m in found), found)

    def test_a_type_must_fit_its_operand(self):
        found = self.diagnostics("displays.rop", "(container: Src<list>)",
                                 "(container: Enum<IntrinsicId>{INTRINSIC_GETATTR})")
        self.assertTrue(any("refines an Enum<IntrinsicId> operand" in m for m in found), found)
        found = self.diagnostics("functions.rop", "{INTRINSIC_GETATTR, INTRINSIC_SETATTR}",
                                 "{INTRINSIC_GETATTR, NOT_AN_ID}")
        self.assertTrue(any("NOT_AN_ID is not a member of IntrinsicId" in m for m in found),
                        found)
        # A Maybe<Src> may be vacant, so its entry assert would read nothing
        found = self.diagnostics("exceptions.rop", "arm py.Reraise.Origin split select(present)",
                                 "arm py.Reraise.Origin(lasti: Src<int>) split select(present)")
        self.assertTrue(any("types a source home, not Maybe<Src>" in m for m in found), found)

    def test_types_are_asserted_at_the_entry_and_change_nothing_else(self):
        # Without the signature the arm's C is the same less its asserts,
        # which a build without assertions compiles out
        plain = edited_products(
            "displays.rop", [("arm py.AddEntry.Put(container: Src<dict>)",
                              "arm py.AddEntry.Put")],
            arms=("AddEntry.Put",))
        for arm in ("AddEntry.Put",):
            with self.subTest(arm=arm):
                typed = self.products.lowered[arm].body
                untyped = plain.lowered[arm].body
                asserts = [l for l in typed if l.startswith("assert(") and "Py_IS_TYPE" in l]
                self.assertEqual(asserts, [
                    "assert(PyValue_IsObject(PyValue_Borrow(IR_SLOT(IR_A(ir_word)))) && "
                    "Py_IS_TYPE(PyValue_AsKnownObjectBorrow(PyValue_Borrow(IR_SLOT(IR_A("
                    "ir_word)))), &PyDict_Type));"])
                self.assertEqual([l for l in typed if l not in asserts], untyped)

    def test_an_element_is_read_from_its_place_in_the_list(self):
        low = self.products.lowered["Call.Bound2"]
        self.assertIn("assert((_PyIR_CallSlotOperands(ir_word) - _PyIR_CallHasSelf(ir_word))"
                      " == 2);", low.body)
        self.assertIn("PyValue *const home_a1 = &IR_SLOT(_PyIR_CallOperand(this_instr, "
                      "_PyIR_CallHasSelf(ir_word) + 1));", low.decls)
        body = "\n".join(self.products.lowered["PatternClass.Match"].body)
        self.assertIn("assert(IR_B(ir_word) == 3);", body)

    def test_the_generated_admission_refuses_a_site_of_the_wrong_length(self):
        out = io.StringIO()
        rop_generator.write_admission(out, self.products.program)
        text = out.getvalue()
        cases = dict(re.findall(r"((?:\s*case ROP_HANDLER_\w+:\n)+)\s*return ([^;]+);", text))
        by_arm = {name: test for block, test in cases.items()
                  for name in re.findall(r"ROP_HANDLER_(\w+)", block)}
        self.assertEqual(by_arm["Call_Bound1"],
                         "(_PyIR_CallSlotOperands(word) - _PyIR_CallHasSelf(word)) == 1")
        self.assertEqual(by_arm["Call_Bound2_TT"],
                         "(_PyIR_CallSlotOperands(word) - _PyIR_CallHasSelf(word)) == 2")
        self.assertEqual(by_arm["BuildText_InterpolationFormat"], "IR_B(word) == 3")
        self.assertEqual(by_arm["SuperMethod_Builtin"].count("== 3"), 1)
        # An arm without a refined list admits every word
        self.assertNotIn("Call_Exact", by_arm)
        self.assertIn("default:\n            return true;", text)


class TestDecidesTests(unittest.TestCase):
    """`test(...)` states facts necessary for a row's true result;
    `test(...) decides` states that they are sufficient too, and only such a
    row folds to true on them (jit.md §3.2)"""

    @classmethod
    def setUpClass(cls):
        cls.program = _program()
        cls.entries = {e.name: e for e in _trace_ops_table()[0]}

    def entry(self, text):
        program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        return {e.name: e for e in rop_jit_ops.table(program)[0]}["val.IsInt"]

    def test_the_keyword_sets_tests_decide(self):
        self.assertFalse(self.entry(SHARED).tests_decide)
        decides = SHARED.replace("test(val.IsInlineInt(v))\n",
                                 "test(val.IsInlineInt(v)) decides\n")
        e = self.entry(decides)
        self.assertTrue(e.tests_decide)
        self.assertEqual(e.tests, self.entry(SHARED).tests)

    def test_rows_that_test_more_stay_undecided(self):
        undecided = {n for n, e in self.entries.items() if e.tests and not e.tests_decide}
        self.assertEqual(undecided, {"val.FloatOperands"})
        # A row whose tests the trace's facts cannot state (a bound) has no
        # test facts in the table, whether or not it decides them
        relational = set()
        for name, e in self.entries.items():
            if not e.tests and name not in relational:
                with self.subTest(op=name):
                    self.assertFalse(e.tests_decide)

    def test_a_kind_guard_decides(self):
        guards = rop_templates.kind_guards(self.program, self.entries)
        by_id = {rop_jit_ops.op_id(n): e for n, e in self.entries.items()}
        for tag, (op, n) in guards.items():
            with self.subTest(tag=tag):
                self.assertTrue(by_id[op].tests_decide)
        program = mutated_program("val.rop", "test(val.IsObject(v)) decides",
                                  "test(val.IsObject(v))")
        entries = rop_jit_ops.table(program)[0]
        mutated = rop_templates.kind_guards(program, {e.name: e for e in entries})
        self.assertNotEqual(mutated, guards)

    def test_a_macro_that_tests_more_does_not_decide(self):
        program = rop_verify.verified(mutated_program(
            "calls.rop", "test(obj.IsExact(fn, function))",
            "test(obj.IsExact(fn, function)) decides"))
        self.assertEqual([d.definition for d in program.diagnostics if "decides" in d.message],
                         ["obj.FunctionVersion"])


class BuildBodyTests(unittest.TestCase):
    """A macro with a body for each build: one header, a gil and a
    free_threaded body, each checked as a macro of its own; the C lowers an
    arm once per build, and the templates read the GIL body (jit.md §3.7)"""

    MACROS = ("obj.ExactListIter", "obj.ListItemDup", "obj.ListItems")
    FT_ROWS = ("obj.StepsHere", "obj.ListItemTryDup")

    @classmethod
    def setUpClass(cls):
        cls.products = products()
        cls.program = cls.products.program

    def test_each_build_has_its_body(self):
        for name in self.MACROS:
            with self.subTest(macro=name):
                gil = self.program.macros[name]
                ft = self.program.macros[rop_model.free_threaded_entry(name)]
                self.assertIs(gil.build, rop_model.Build.gil)
                self.assertIs(ft.build, rop_model.Build.free_threaded)
                self.assertEqual((gil.params, gil.result, gil.contract),
                                 (ft.params, ft.result, ft.contract))
                self.assertNotEqual(gil.graph, ft.graph)
                self.assertIn(ft.name, self.program.facts)

    def test_a_missing_free_threaded_body_is_refused(self):
        path = ROOT / "Python" / "register_ops" / "iteration.rop"
        text = path.read_text()
        start = text.index("free_threaded {\n^entry:\n  %l = obj.As %v, List")
        end = text.index("}\n", start) + 2
        with self.assertRaisesRegex(rop_model.RopError,
                                    "obj.ListItemDup has a gil body and no free_threaded"):
            rop_syntax.parse(text[:start] + text[end:], path.name)

    def test_a_free_threaded_row_in_a_gil_body_is_refused(self):
        found = edited_diagnostics(
            "iteration.rop",
            "gil {\n^entry:\n  %exact = obj.ExactList %v : Bool\n  cf.Exit %exact\n}",
            "gil {\n^entry:\n  %exact = obj.ExactList %v : Bool\n"
            "  cf.Branch %exact -> ^List, ^No\n^List:\n  %l = obj.As %v, List : Obj<List>\n"
            "  %here = obj.StepsHere %l : Bool\n  cf.Exit %here\n^No:\n  cf.Exit false\n}")
        self.assertTrue(any("obj.ExactListIter: obj.StepsHere exists only in the "
                            "free-threaded build" in f for f in found), found)

    def test_the_bodies_print_and_parse_back(self):
        path = ROOT / "Python" / "register_ops" / "iteration.rop"
        _, parsed = _parse_rop(path)
        again = rop_syntax.parse(rop_print.print_file(parsed), str(path))
        self.assertEqual(again, parsed)

    def test_an_arm_lowers_once_per_build(self):
        for arm in ("ForIter.List", "GetItem.ListIndex", "Unpack.List"):
            with self.subTest(arm=arm):
                gil = "\n".join(self.products.lowered[arm].body)
                ft = "\n".join(self.products.lowered_ft[arm].body)
                self.assertNotEqual(gil, ft)
                for row in ("_PyRop_ListStepsHere", "_PyRop_ListItemTryDup"):
                    self.assertNotIn(row, gil)
        ft = "\n".join(self.products.lowered_ft["GetItem.ListIndex"].body)
        self.assertIn("_PyRop_ListItemTryDup", ft)
        self.assertIn("_PyRop_ListStepsHere",
                      "\n".join(self.products.lowered_ft["ForIter.List"].body))
        self.assertNotIn("Tuple.Generic", self.products.lowered_ft)
        text = _cases_text()
        at = text.index("TARGET(ForIter_List)")
        self.assertGreater(text.rindex("#ifdef Py_GIL_DISABLED", 0, at),
                           text.rindex("#endif", 0, at))

    def test_free_threaded_rows_are_left_out_of_the_gil_tables(self):
        names = {e.name for e in _trace_ops_table()[0]}
        for row in self.FT_ROWS:
            with self.subTest(row=row):
                self.assertNotIn(self.program.externs[row].name, names)

    def test_the_gil_templates_call_no_list_extern(self):
        tpls, _, _ = _templates()
        entries = {rop_jit_ops.op_id(e.name): e.name
                   for e in _trace_ops_table()[0]}
        for arm in ("ForIter.List", "GetItem.ListIndex", "Unpack.List", "Unpack.Tuple"):
            tpl = next(t for t in tpls if t.arm == arm)
            with self.subTest(arm=arm):
                self.assertTrue(tpl.traceable)
                called = {entries.get(op.op) for b in tpl.blocks for op in b.ops
                          if op.code is rop_templates.Code.OP}
                self.assertFalse(called & {"obj.ListSpan", "obj.TupleSpan"})
                self.assertFalse({n for n in called if n and ("List" in n or "Tuple" in n)}
                                 - {"obj.ListCopyItems", "obj.TupleItemsHeld",
                                    "obj.UnpackIterable"})


class HasLengthTests(unittest.TestCase):
    """obj.TupleHasLength and obj.ListHasLength decide an exact type and a
    length (obj.HasLength): the checker holds each body to exactly its
    facts' definitions, and admission selects by the logged type alone"""

    @staticmethod
    def verified_messages(filename, old, new):
        return [d.message for d in rop_verify.verified(
            mutated_program(filename, old, new)).diagnostics]

    def test_a_dropped_length_fact_fails(self):
        self.assertTrue(any("is declared test(...) decides, and its body tests more" in m
                            for m in self.verified_messages(
                                "displays.rop",
                                "test(obj.IsExact(v, tuple), obj.HasLength(v, n)) decides",
                                "test(obj.IsExact(v, tuple)) decides")))

    def test_a_wrong_length_definition_fails(self):
        self.assertTrue(any("does not compute obj.HasLength(v, n)" in m
                            for m in self.verified_messages(
                                "facts.rop", "%same = arith.Eq %size, %n : Bool",
                                "%same = arith.Ne %size, %n : Bool")))

    def test_the_log_selects_by_the_type_only(self):
        program = _program()
        F = rop_jit_ops.Fact
        for arm, ty in (("Unpack.Tuple", "PyTuple_Type"), ("Unpack.List", "PyList_Type")):
            with self.subTest(arm=arm):
                self.assertTrue(rop_templates.admission_decided(program, program.arms[arm]))
                facts = {(f, t and t.value) for f, t, _ in
                         rop_record.admission_facts(program, program.arms[arm])}
                self.assertIn(("obj.IsExact", ty), facts)
                self.assertNotIn("obj.HasLength", {f for f, _ in facts})


class PathLogTests(unittest.TestCase):
    """What the path log records of each arm (rop_record): the operands its
    guards test, and the leaf cases that write a case trail"""

    @classmethod
    def setUpClass(cls):
        cls.program = _program()

    def logged(self, arm):
        return [(o.operand, o.shape)
                for o in rop_record.logged_operands(self.program, self.program.arms[arm])]

    def trails(self, arm):
        return rop_record.arm_trail_edges(self.program, self.program.arms[arm])

    def test_logged_operands(self):
        cases = {
            "Add.Int": [("x", False), ("y", False)],
            "GetAttr.Shape": [("obj", True)],
            "ForIter.Range": [("pair", False)],
            # A jump tests nothing; a destination is never logged
            "Jump.Poll": [],
        }
        for arm, expected in cases.items():
            with self.subTest(arm=arm):
                self.assertEqual(self.logged(arm), expected)

    def test_every_arm_fits_an_entry(self):
        for arm in self.program.arms.values():
            ops = rop_record.logged_operands(self.program, arm)
            self.assertLessEqual(len(ops), rop_record.LOG_OPERANDS, arm.name)

    def test_a_candidate_fixes_what_the_adaptation_chooses_by(self):
        # TestBranch.Set tests membership, and the adaptation installs it
        # for a CONTAINS word only.  Without its member the trace compiler
        # would expand it for any test of sets (x == y as x in y).
        declared = "arm py.TestBranch.Set shared over(test: CONTAINS) over(locals: CONTAINS.TT; rest)"
        program = mutated_program(
            "tests.rop", declared, "arm py.TestBranch.Set shared over(locals: TT; rest)")
        with self.assertRaisesRegex(rop_record.RecordError,
                                    r"TestBranch\.Set(_TT)?: .* chooses by test, neither fixes"):
            rop_record.candidate_arms(program, program.arms["TestBranch.Generic"])

    def test_case_trails(self):
        # Both cases of the first probe go on to the next word
        self.assertEqual(sorted(case for _, case in self.trails("GetItem.Dict")),
                         ["absent", "hit"])
        self.assertEqual(sorted(self.trails("GetItem.Dict").values()), [0, 1])
        # Distinguished by tags and the edge alone
        self.assertEqual(self.trails("Add.Int"), {})
        self.assertEqual(self.trails("Jump.Warm"), {})
        # Adaptation (a leaf that writes feedback) is never compiled
        trailed = set()
        for arm in self.program.arms.values():
            blocks = rop_expand.flatten(self.program, arm).blocks
            trailed |= {getattr(blocks[label].term, "callee", None)
                        for label, _ in self.trails(arm.name)}
        self.assertNotIn("install", trailed)
        # Nor are an adaptation's choices: a recording whose word samples
        # would put them ahead of the word's own cases in its trail
        self.assertEqual(sorted(self.trails("IterOpen.Generic").values()), [0, 1])
        info = rop_expand.flatten(self.program, self.program.arms["IterOpen.Generic"])
        for label, _ in self.trails("IterOpen.Generic"):
            self.assertEqual(info.origin[label].chain, ())
        self.assertIn("obj.DictFirstProbe", trailed)

    def test_payload_field_trails(self):
        # A branch on a field of the recipe fb.PolyMethod found at run
        # time: obj.ReceiverValid's on values_layout logs its edge, after
        # the leaf's own case edges, which do not reach a common exit
        info = rop_expand.flatten(self.program, self.program.arms["GetMethod.PolyMethod"])
        trails = self.trails("GetMethod.PolyMethod")
        self.assertEqual(sorted(case for _, case in trails), ["false", "true"])
        label = next(iter(trails))[0]
        self.assertIsInstance(info.blocks[label].term, rop_model.Branch)
        # A recipe that fb.MakeRecipe builds from the entry is the trace's
        # constant: its branches log nothing
        self.assertEqual(self.trails("GetMethod.MethodValues"), {})

    def test_generated_trail_writes(self):
        text = _cases_text()
        body = text[text.index("TARGET(GetItem_Dict)"):]
        body = body[:body.index("TARGET(", 10)]
        self.assertIn("IR_LOG_CASE(0);", body)
        self.assertIn("IR_LOG_CASE(1);", body)


if __name__ == "__main__":
    unittest.main()
