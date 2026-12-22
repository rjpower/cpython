import unittest
from test.test_register_construct._support import *

class ObjectAllocateTests(unittest.TestCase):
    def test_round_trip(self):
        self.assertEqual(rop_print.print_file(rop_syntax.parse(BIND, "m.rop")), BIND)
        layouts = rop_syntax.parse(METHOD_LAYOUTS, "layouts.rop")
        self.assertIn(" alloc(MethodNew) heap(none) {", rop_print.print_file(layouts))

    def test_verified(self):
        self.assertEqual(method_diagnostics(BIND), [])

    def test_the_failure_is_the_implicit_edge(self):
        # The allocator row is allocation-only: the macro and its use get
        # AF's generated failure edge, and the arm raises at a derived point
        program = method_program(BIND)
        row = program.externs["obj.AllocMethod"]
        self.assertEqual(row.c.symbol, "MethodNew")
        self.assertEqual([c.name for c in program.macros["obj.Bind"].result.cases],
                         ["result", "alloc_failed"])
        self.assertIn("raise", rop_check.arm_exits(program.arms["M.Bind"]))

    def test_c(self):
        program, _ = rop_verify.derive_alloc_points(method_program(BIND))
        c = lowered(program, "M.Bind")
        self.assertIn("MethodNew(0)", c)
        self.assertIn("->im_weakreflist = NULL;", c)

    def test_init_unset(self):
        src = BIND.replace("  obj.InitField %mv, Method.self, %so\n",
                           "  obj.Drop %so : Unit\n").replace(
            "  effects(allocates)\n  feedback()\n{", "  effects(allocates, releases)\n"
            "  feedback()\n{") + DROP
        self.assertEqual(method_diagnostics(src), [
            "allocation: cf.Exit result: m (made by obj.Allocate Method at m.rop:12) escapes "
            "with Method.self unset"])

    def test_an_owner_held_at_the_allocation(self):
        # A macro's failure block cannot release: allocate first
        src = BIND.replace("  %m = obj.Allocate Method : O\n", "").replace(
            "  %fo = own.Dup %f : O\n",
            "  %fo = own.Dup %f : O\n  %m = obj.Allocate Method : O\n")
        src = src.replace("  %mv = obj.As %m, Method : Obj<Method>\n  %fo = own.Dup",
                          "  %fo = own.Dup")
        src = src.replace("  %m = obj.Allocate Method : O\n",
                          "  %m = obj.Allocate Method : O\n"
                          "  %mv = obj.As %m, Method : Obj<Method>\n")
        found = method_diagnostics(src)
        self.assertTrue(any("is held where an allocation can fail; a macro cannot "
                            "release it there" in m for m in found), found)

    def test_a_layout_without_an_allocator(self):
        src = BIND.replace("obj.Allocate Method", "obj.Allocate Cell")
        layouts = rop_syntax.parse(METHOD_LAYOUTS, "layouts.rop")
        program = rop_check.check([rop_syntax.parse(src, "m.rop"), layouts, *FACTS])
        self.assertIn("obj.Allocate L[, %n]: L is a layout that names its allocator, "
                      "alloc(SYM)", [d.message for d in program.diagnostics])


class FactsInTheLoweringTests(unittest.TestCase):
    """The lowering reads the facts the verifier proved at each point, kills
    included (rop_facts.PointFacts)"""

    def lowered(self, src: str) -> str:
        program = rop_verify.verified(method_program(src))
        self.assertEqual(program.diagnostics, ())
        return lowered(program, "M.Take")

    def test_a_proven_object_is_stolen_untested(self):
        src = TAKE_INTO_FIELD.replace("  obj.RunPython : Unit\n", "")
        c = self.lowered(src)
        self.assertIn("_PyValue_ObjectOwnerSteal(fo)", c)
        self.assertNotIn("PyValue_AsKnownObjectSteal", c)

    def test_python_between_the_test_and_the_take_kills_the_fact(self):
        # Python may rewrite the source's home: the owner taken after it is
        # another word, which the steal tests
        c = self.lowered(TAKE_INTO_FIELD)
        self.assertIn("PyValue_AsKnownObjectSteal(fo)", c)
        self.assertNotIn("_PyValue_ObjectOwnerSteal", c)


class AllocateTests(unittest.TestCase):
    def test_round_trip(self):
        self.assertEqual(rop_print.print_file(rop_syntax.parse(ALLOC, "a.rop")), ALLOC)

    def test_verified(self):
        self.assertEqual(alloc_diagnostics(ALLOC), [])

    def test_c(self):
        c = lowered(alloc_program(ALLOC), "C.Push")
        self.assertIn("_PyThreadState_PushFrameUnchecked(tstate, (int)(", c)
        self.assertIn("->f_executable = ", c)
        self.assertIn("->previous = (_PyInterpreterFrame *)(frame);", c)
        self.assertIn("->base[", c)

    def test_an_empty_pointer(self):
        src = ALLOC.replace("obj.InitField %c, Frame.previous, %f",
                            "obj.InitField %c, Frame.previous, 0")
        self.assertEqual(alloc_diagnostics(src), [])
        self.assertIn("->previous = NULL;", lowered(alloc_program(src), "C.Push"))

    def test_init_twice(self):
        src = ALLOC.replace("  obj.InitField %c, Frame.executable, %code\n",
                            "  obj.InitField %c, Frame.executable, %code\n"
                            "  obj.InitHeader %c, %f : Unit\n")
        self.assertEqual(alloc_diagnostics(src), [
            (40, 3, "allocation: obj.InitHeader: Frame.executable of c (made by "
                    "frame.Allocate t, n at a.rop:37) is already set"),
        ])

    def test_init_unset(self):
        src = ALLOC.replace("  obj.InitField %c, Frame.executable, %code\n",
                            "  obj.Drop %code : Unit\n")
        src = src.replace("extern obj.CodeOf", "extern obj.Drop(%v: O)\n"
                          "  -> Unit\n  effects(releases)\n  c DROP as unit\n"
                          "  evidence(\n    review: \"r\",\n    contract: \"c\");\n\n"
                          "extern obj.CodeOf")
        self.assertIn(
            (50, 3, "allocation: cf.Exit result: c (made by frame.Allocate t, n at "
                    "a.rop:45) escapes with Frame.executable unset"),
            alloc_diagnostics(src))

    def test_init_from_an_extern(self):
        src = ALLOC.replace("  obj.InitField %c, Frame.executable, %code\n",
                            "  obj.InitHeader %c, %f : Unit\n"
                            "  obj.InitField %c, Frame.slots[0], %code\n")
        self.assertEqual(alloc_diagnostics(src), [])

    def test_no_space(self):
        src = ALLOC.replace("  requires(frame.Space(t, fb))\n", "")
        self.assertEqual(alloc_diagnostics(src), [
            (36, 3, "facts: frame.Allocate t, n requires frame.Space(t, fb), which no "
                    "dominating fact proves"),
        ])

    def test_size_not_the_callee(self):
        src = ALLOC.replace("frame.Allocate %t, %n", "frame.Allocate %t, 4")
        self.assertEqual(alloc_diagnostics(src), [
            (37, 3, "allocation: frame.Allocate t, 4: 4 is not the nslots of a call "
                    "entry's callee (obj.LoadField of fb.Load %fb, callee)"),
        ])

    def test_init_after_escape(self):
        src = ALLOC.replace("  obj.InitField %c, Frame.previous, %f\n",
                            "  obj.PublishFrame %c : Unit\n"
                            "  obj.InitField %c, Frame.previous, %f\n")
        src = src.replace("extern obj.CodeOf", "extern obj.PublishFrame(%c: NewFrame)\n"
                          "  -> Unit\n  effects(writes(*))\n  borrows(c)\n"
                          "  c PUBLISH as unit\n"
                          "  evidence(\n    review: \"r\",\n    contract: \"writes(*): a fixture\");\n\n"
                          "extern obj.CodeOf")
        self.assertEqual(alloc_diagnostics(src), [
            (50, 3, "allocation: obj.InitField c, Frame.previous, f: c is not an "
                    "unescaped allocation"),
            (51, 3, "allocation: own.TakeRange c, Frame.slots[0], a[...]: c is not an "
                    "unescaped allocation"),
        ])

    def test_borrowed_initialiser(self):
        src = ALLOC.replace("  obj.InitField %c, Frame.executable, %code\n",
                            "  %b = frame.Use fn : B\n  obj.InitField %c, Frame.slots[0], %b\n"
                            "  obj.InitField %c, Frame.executable, %code\n")
        program = rop_check.check([rop_syntax.parse(src, "a.rop"),
                                   rop_syntax.parse(FRAME_LAYOUTS, "layouts.rop"), *FACTS])
        self.assertEqual([d.message for d in program.diagnostics], ["b is B, expected O"])


class RecipeTests(unittest.TestCase):
    def test_round_trip(self):
        self.assertEqual(rop_print.print_file(rop_syntax.parse(READER, "r.rop")), READER)

    def test_verified(self):
        self.assertEqual(diagnostics(READER), [])

    def test_c_function(self):
        text = "\n".join(rop_cgen.macro_functions(checked(READER)))
        self.assertIn("static inline bool\n_PyTest_Reader(const _PyFbGlobal *f, "
                      "_PyGlobalRecipe *out)", text)
        self.assertIn("r = ((_PyGlobalRecipe){.globals_version = gv, .index = at});", text)
        self.assertIn("*out = r;\n    return true;", text)

    def test_not_an_init_field(self):
        src = READER.replace("GlobalRecipe.index = %at", "GlobalEntry.index = %at")
        program = rop_check.check([rop_syntax.parse(src, "r.rop"), LAYOUTS, *FACTS])
        self.assertEqual([d.message for d in program.diagnostics],
                         ["fb.MakeRecipe: GlobalEntry.index is not an init field of "
                          "GlobalRecipe"])


class EachTests(unittest.TestCase):
    def test_round_trip(self):
        parsed = rop_syntax.parse(LOOP, "l.rop")
        self.assertEqual(rop_print.print_file(parsed), LOOP)
        arm = next(d for d in parsed.decls if isinstance(d, rop_model.Arm))
        loop = arm.graph.blocks[0].stmts[2]
        self.assertIsInstance(loop, rop_model.Each)
        self.assertEqual(loop.index, "k")
        self.assertIsInstance(loop.body[0], rop_model.Each)

    def test_verified(self):
        self.assertEqual(diagnostics(LOOP), [])

    def test_c_loop(self):
        c = lowered(checked(LOOP), "L.Each")
        self.assertIn("for (k = 0; k < (Py_ssize_t)(3); k++) {", c)
        self.assertIn("for (m = k; m < (Py_ssize_t)(3); m++) {", c)
        self.assertIn("j = ((size_t)(k) + (size_t)(m));", c)
        # Each extern call runs inside its honesty scope (a bare call outside assert builds)
        self.assertIn('"obj.Touch", TOUCH(j));', c)

    def test_body_names_stay_in_the_loop(self):
        src = LOOP.replace("  frame.Publish {} retire []",
                           "  obj.Touch %j : Unit\n  frame.Publish {} retire []")
        program = rop_check.check([rop_syntax.parse(src, "l.rop"), LAYOUTS, *FACTS])
        self.assertEqual([d.message for d in program.diagnostics],
                         ["j is used in block entry, outside the cf.Each that defines it"])

    def test_mutable_bound(self):
        # Type.version is atomic: it may change while the loop runs
        src = LOOP.replace("cf.Each %k = 0 to 3 {", "cf.Each %k = 0 to %n {")
        self.assertEqual(diagnostics(src), [
            (22, 3, "each: cf.Each %k = 0 to n: the bound is Type.version, a atomic "
                    "field; it is read from an init field, a feedback field or an "
                    "immediate"),
        ])

    def test_no_exit_in_a_body(self):
        src = LOOP.replace("      obj.Touch %j : Unit",
                           "      obj.Touch %j : Unit\n      cf.Exit next")
        with self.assertRaises(rop_model.RopError) as cm:
            rop_syntax.parse(src, "l.rop")
        self.assertEqual(cm.exception.diagnostic.message,
                         "a cf.Each body holds lets and loops only: it has no exits")


class ConstantTests(unittest.TestCase):
    def test_round_trip(self):
        self.assertEqual(rop_print.print_file(rop_syntax.parse(CONST, "k.rop")), CONST)

    def test_verified(self):
        self.assertEqual(diagnostics(CONST), [])

    def test_c(self):
        c = lowered(checked(CONST), "K.Flags")
        self.assertIn("((uint64_t)(Py_TPFLAGS_HEAPTYPE))", c)
        self.assertIn("((bool)(TEST_BUILT))", c)

    def test_static_assert(self):
        out = io.StringIO()
        rop_generator.write_constant_checks(out, checked(CONST))
        self.assertIn("static_assert((Py_TPFLAGS_HEAPTYPE) == 512,", out.getvalue())
        self.assertNotIn("TEST_BUILT", out.getvalue())

    def test_not_a_scalar(self):
        src = CONST.replace("const obj.TestBuilt: Bool", "const obj.TestBuilt: B")
        self.assertIn("const obj.TestBuilt: B is not Bool, an integer or a Head",
                      const_messages(src))

    def test_value_does_not_fit(self):
        src = CONST.replace("= 512;", "= 512;\n\nconst obj.TestSmall: U8 c X = 256;")
        self.assertEqual(const_messages(src), ["const obj.TestSmall: 256 does not fit U8"])

    def test_use_of_another_type(self):
        src = CONST.replace("%flag = obj.TestHeapFlag : U64", "%flag = obj.TestHeapFlag : U32")
        self.assertTrue(const_messages(src))

    def test_no_operands(self):
        src = CONST.replace("%built = obj.TestBuilt : Bool", "%built = obj.TestBuilt %x : Bool")
        self.assertIn("obj.TestBuilt takes 0 arguments, not 1", const_messages(src))

    def test_not_an_extern(self):
        src = CONST.replace("const obj.TestBuilt: Bool c TEST_BUILT;",
                            "extern constant obj.TestBuilt() -> Bool effects() c X as bool;")
        with self.assertRaises(rop_model.RopError) as cm:
            rop_syntax.parse(src, "k.rop")
        self.assertEqual(cm.exception.diagnostic.message,
                         "an extern name is spelled dialect.Name "
                         "(val, arith, obj, own, frame, fb or call), found 'constant'")

    def test_expansion_keeps_a_type_operand(self):
        # The macro's local %type is renamed in its expansion; the builtin
        # type that obj.TypeObject names is not
        c = lowered(checked(CONST), "K.Flags")
        self.assertIn("test_is_type_type1_of = (&PyType_Type);", c)


class TakeRangeTests(unittest.TestCase):
    """own.TakeRange: the declared range move of the exact pushes and the
    tuple display, and the verifier's rule for it"""

    @classmethod
    def setUpClass(cls):
        cls.program = rop_verify.load(rop_check.source_files())

    def moves(self, macro: str) -> list[rop_model.Call]:
        graph = self.program.macros[macro].graph
        return [s.value for b in graph.blocks for s in b.stmts
                if isinstance(s, rop_model.Let) and s.value.callee == "own.TakeRange"]

    def test_the_macros_say_the_move(self):
        for macro, dest, span, first in [("frame.PushExact", 0, "a", "first"),
                                         ("frame.PushBoundExact", 1, "a", "first"),
                                         ("obj.BuildTuple", 0, "items", 0)]:
            with self.subTest(macro):
                (move,) = self.moves(macro)
                _, ref, a, start, _ = move.args
                self.assertEqual((ref.index.value, a.name), (dest, span))
                self.assertEqual(getattr(start, "name", getattr(start, "value", None)), first)

    def test_round_trip(self):
        text = "own.TakeRange %c, Frame.slots[1], a[%first], %count"
        self.assertIn(text, rop_print.print_file(
            rop_syntax.parse_file(rop_check.ROP_DIR / "calls.rop")))

    def test_a_moved_source_is_refused(self):
        line = "  own.TakeRange %tv, Tuple.items[0], items[0], %size\n"
        found = edited_messages(("displays.rop", line, line + line))
        self.assertTrue(any("own.TakeRange tv, Tuple.items[0], items[...]: items is spent "
                            "by own.TakeRange" in m for m in found), found)

    def test_only_a_spending_macro_moves(self):
        found = edited_messages(("displays.rop",
                                 "  feedback()\n  spends(items)\n  ensures(result.obj.IsExact",
                                 "  feedback()\n  ensures(result.obj.IsExact"))
        self.assertTrue(any("a range move is in a macro that declares spends(items)" in m
                            for m in found), found)


if __name__ == "__main__":
    unittest.main()
