"""Tests of the bounded loop, the allocation constructs and the recipes of
the register instruction definitions (pyjit/design/jit.md §3.3, §3.4):
`cf.Each` as a structured statement, its bound, reentry and balance rules
(rop_verify) and its C loop (rop_cgen); `frame.Allocate` and
`obj.InitField`, the init fields of an unescaped allocation and their C;
`fb.MakeRecipe` and the C of a macro that runtime C calls; named C
constants, locked macros and allocator-set fields."""

import io
import re
import unittest

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_cgen
    import rop_check
    import rop_generator
    import rop_model
    import rop_print
    import rop_syntax
    import rop_verify

LAYOUTS = rop_syntax.parse_file(rop_check.ROP_DIR / "lib" / "layouts.rop")
# The fact declarations, and the rows they use
FACTS = [rop_syntax.parse_file(p) for p in rop_check.FACT_FILES]

LOOP = """\
family py.L(dst: Dst, x: Src, fb: Fb<Binary>)
  exits(next) generic(Each);

point py.L.Done(current, next_head, clear) keep(x) spent() defs();

extern obj.Touch(%i: Size)
  -> Unit
  effects(writes(*))
  c TOUCH as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

arm py.L.Each shared
  effects(reads(Type.version), writes(*))
  feedback()
  exits(next)
{
^entry:
  %t = obj.TypeObject tuple : Obj<Type>
  %n = obj.LoadField %t, Type.version : U32
  cf.Each %k = 0 to 3 {
    // a nested loop with a body of its own
    cf.Each %m = %k to 3 {
      %j = arith.Add %k, %m : Size
      obj.Touch %j : Unit
    }
  }
  frame.Publish {} retire [] at py.L.Done
  cf.Exit next
}
"""


def checked(src: str) -> rop_check.Program:
    program = rop_check.check([rop_syntax.parse(src, "l.rop"), LAYOUTS, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def diagnostics(src: str) -> list[tuple[int, int, str]]:
    return [(d.span.line, d.span.column, d.message)
            for d in rop_verify.verify(checked(src))]


def lowered(program: rop_check.Program, arm: str) -> str:
    p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
    low = p.lowered[arm]
    return "\n".join(low.body + [line for c in low.cold for line in c.body])


# The fields the allocation fixture reads, added to the real layouts
# The frame layout with the fields the allocation tests set (the init field
# executable) and the links frame.EnterLinks writes
FRAME_LAYOUTS = re.sub(
    r"layout Frame c _PyInterpreterFrame .*?\n}",
    "layout Frame c _PyInterpreterFrame dealloc custom(_PyFrame_ClearExceptCode) {\n"
    "  slots: Ptr<Array<V>> mutable c base;\n"
    "  executable: Own<Ptr<Code>> init c f_executable;\n"
    "  previous: Ptr<Frame> mutable c previous;\n"
    "  return_slot: U16 mutable c return_slot;\n"
    "  return_pc: Head mutable c return_pc;\n"
    "}", (rop_check.ROP_DIR / "lib" / "layouts.rop").read_text(), count=1, flags=re.S)

ALLOC = """\
family py.C(dst: Dst, fn: Src, args: Args, fb: Fb<Call>)
  exits(next, miss) generic(Gen);

point py.C.Next(current, next_head, clear) keep(fn, args) spent() defs();

point py.C.Done(current, next_head, clear) keep() spent(fn, args) defs();

extern obj.CodeOf(%v: O)
  -> O
  effects(reads)
  c CODE_OF as value
  evidence(
    review: "r",
    contract: "c");

extern obj.InitHeader(%c: NewFrame, %f: Frame)
  -> Unit
  effects(writes(*))
  borrows(c)
  inits(Frame.executable)
  c INIT_HEADER as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

macro frame.Push(%t: Thread, %f: Frame, fn: Src, a: Args, %fb: Fb<Call>)
  -> NewFrame
  effects(reads, writes(*))
  feedback(read(entry.callee))
  spends(fn, a)
  requires(frame.Space(t, fb))
{
^entry:
  %ce = fb.Load %fb, callee : Obj<Callee>
  %n = obj.LoadField %ce, Callee.nslots : U16
  %func = own.Take fn : O
  %c = frame.Allocate %t, %n : NewFrame
  %code = obj.CodeOf %func : O
  obj.InitField %c, Frame.executable, %code
  obj.InitField %c, Frame.previous, %f
  own.TakeRange %c, Frame.slots[0], a[0], %n
  cf.Exit %c
}

extern obj.RunFrame(%c: NewFrame)
  -> Unit
  effects(writes(*))
  c RUN_FRAME as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

arm py.C.Gen shared
  effects()
  feedback()
  exits(next)
{
^entry:
  frame.Publish {} retire [] at py.C.Next
  cf.Exit next
}

arm py.C.Push shared
  effects(reads, writes(*))
  feedback(read(entry.callee))
  exits(next, miss)
{
^entry:
  %space = frame.Space %thread, %fb : Bool
  cf.Check %space
  %c = frame.Push %thread, %frame, fn, args, %fb : NewFrame
  obj.RunFrame %c : Unit
  frame.Publish {} retire [] at py.C.Done
  cf.Exit next
}
"""


def alloc_program(src: str) -> rop_check.Program:
    layouts = rop_syntax.parse(FRAME_LAYOUTS, "layouts.rop")
    program = rop_check.check([rop_syntax.parse(src, "a.rop"), layouts, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def alloc_diagnostics(src: str) -> list[tuple[int, int, str]]:
    return [(d.span.line, d.span.column, d.message)
            for d in rop_verify.verify(alloc_program(src))]


# A method object made by its layout's allocator, its init fields set from
# two borrows; the allocation comes before the macro holds an owner
METHOD_LAYOUTS = (rop_check.ROP_DIR / "lib" / "layouts.rop").read_text().replace(
    "exact(method) dealloc owns(func, self) heap(none) {",
    "exact(method) dealloc owns(func, self) alloc(MethodNew) heap(none) {")

BIND = """\
family py.M(dst: Dst, f: Src, s: Src)
  exits(next, raise) generic(Bind);

point py.M.Done(current, next_head, clear) keep(f, s) spent() defs(dst);

macro obj.Bind(%f: B, %s: B)
  -> O
  effects(allocates)
  feedback()
{
^entry:
  %m = obj.Allocate Method : O
  %mv = obj.As %m, Method : Obj<Method>
  %fo = own.Dup %f : O
  obj.InitField %mv, Method.func, %fo
  %so = own.Dup %s : O
  obj.InitField %mv, Method.self, %so
  obj.InitField %mv, Method.weakrefs, 0
  cf.Exit %m
}

arm py.M.Bind shared
  effects(allocates, writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %fv = frame.Use f : B
  %sv = frame.Use s : B
  %m = obj.Bind %fv, %sv : O
  frame.Publish {dst = %m} retire [old dst] at py.M.Done
  cf.Exit next
}
"""


def method_program(src: str) -> rop_check.Program:
    layouts = rop_syntax.parse(METHOD_LAYOUTS, "layouts.rop")
    program = rop_check.check([rop_syntax.parse(src, "m.rop"), layouts, *FACTS])
    assert not program.diagnostics, [str(d) for d in program.diagnostics]
    return program


def method_diagnostics(src: str) -> list[str]:
    program, derived = rop_verify.derive_alloc_points(method_program(src))
    return [d.message for d in list(derived) + list(rop_verify.verify(program))]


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


# An owner taken from a source into an Own<Ptr> field: the lowering steals
# it without a test of its word where the verifier proves val.IsObject of
# the source's value there (rop_cgen.lower_init_field)
TAKE_INTO_FIELD = BIND.replace("exits(next, raise)", "exits(next, miss, raise)") + """
point py.M.Taken(current, next_head, clear) keep(s) spent(f) defs(dst);

extern obj.RunPython()
  -> Unit
  effects(runs_python)
  c RUN_PYTHON as unit
  evidence(
    review: "r",
    contract: "c");

arm py.M.Take shared
  effects(allocates, writes, runs_python, releases on (dst))
  feedback()
  exits(next, miss)
{
^entry:
  %fv = frame.Use f : B
  %is_object = val.IsObject %fv : Bool
  cf.Check %is_object
  obj.RunPython : Unit
  %m = obj.Allocate Method : O
  %mv = obj.As %m, Method : Obj<Method>
  %fo = own.Take f : O
  obj.InitField %mv, Method.func, %fo
  %sv = frame.Use s : B
  %so = own.Dup %sv : O
  obj.InitField %mv, Method.self, %so
  obj.InitField %mv, Method.weakrefs, 0
  frame.Publish {dst = %m} retire [spent f, old dst] at py.M.Taken
  cf.Exit next
}
"""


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


DROP = """
extern obj.Drop(%v: O)
  -> Unit
  effects(releases)
  c DROP as unit
  evidence(
    review: "r",
    contract: "c");
"""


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


READER = """\
macro fb.Reader(%f: Fb<Global>)
  cases(hit(%r: Recipe<Global>), cold absent())
  effects()
  feedback(read(entry.globals_version), read(entry.index))
  c _PyTest_Reader
{
^entry:
  %gv = fb.Load %f, globals_version : U32
  %live = arith.Ne %gv, 0 : Bool
  cf.Branch %live -> ^Hit, cold ^Absent
^Hit:
  %at = fb.Load %f, index : U32
  %r = fb.MakeRecipe {GlobalRecipe.globals_version = %gv, GlobalRecipe.index = %at} : Recipe<Global>
  cf.Exit hit(%r)
^Absent:
  cf.Exit absent
}
"""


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


# A named C constant (`const`), used as a nullary operation, and a macro
# whose local shares its name with the builtin type obj.TypeObject names
CONST = """\
family py.K(dst: Dst, x: Src)
  exits(next) generic(Flags);

point py.K.Done(current, next_head, clear) keep(x) spent() defs();

// Py_TPFLAGS_HEAPTYPE
const obj.TestHeapFlag: U64 c Py_TPFLAGS_HEAPTYPE = 512;

const obj.TestBuilt: Bool c TEST_BUILT;

extern obj.Touch(%i: U64)
  -> Unit
  effects(writes(*))
  c TOUCH as unit
  evidence(
    review: "r",
    contract: "writes(*): a test fixture. c");

macro obj.TestIsTypeType(%o: Obj<Type>)
  -> Bool
  effects(reads(Object.type))
  feedback()
{
^entry:
  %type = obj.LoadField %o, Object.type : Obj<Type>
  %of = obj.TypeObject type : Obj<Type>
  %exact = arith.Eq %type, %of : Bool
  cf.Exit %exact
}

arm py.K.Flags shared
  effects(reads(Object.type, Type.flags), writes(*))
  feedback()
  exits(next)
{
^entry:
  %built = obj.TestBuilt : Bool
  %t = obj.TypeObject tuple : Obj<Type>
  %flags = obj.LoadField %t, Type.flags : U64
  %flag = obj.TestHeapFlag : U64
  %heap = arith.And %flags, %flag : U64
  obj.Touch %heap : Unit
  %is_type = obj.TestIsTypeType %t : Bool
  cf.Branch %is_type -> ^Done, ^Done
^Done:
  frame.Publish {} retire [] at py.K.Done
  cf.Exit next
}
"""


def const_messages(src: str) -> list[str]:
    program = rop_check.check([rop_syntax.parse(src, "k.rop"), LAYOUTS, *FACTS])
    return [d.message for d in program.diagnostics]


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


LOCKED = """\
family py.X(x: Src, y: Src)
  exits(next) generic(Any);

point py.X.Done(current, next_head, clear) keep() spent(x, y) defs();

macro obj.TestSwapFirst(%v: B, %x: B)
  cases(hit(%old: O), absent())
  effects(reads(List.size, List.items), writes(List.items))
  feedback()
  requires(obj.IsExact(v, list))
  locked(v) else absent
{
^entry:
  %l = obj.As %v, List : Obj<List>
  %size = obj.LoadField %l, List.size : Size
  %empty = arith.Eq %size, 0 : Bool
  cf.Branch %empty -> ^Out, ^Store
^Store:
  %new = own.Dup %x : O
  %old = obj.StoreField %l, List.items[0], %new : O
  cf.Exit hit(%old)
^Out:
  cf.Exit absent
}

arm py.X.Any shared
  effects(reads(Object.type, List.size, List.items), writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %exact_list = obj.ExactList %v : Bool
  cf.Branch %exact_list -> ^List, ^Done
^List:
  %w = frame.Use y : B
  obj.TestSwapFirst %v, %w -> hit ^Stored, absent ^Done
^Stored(%old: O):
  frame.Publish {} retire [owned %old, spent x, spent y] at py.X.Done
  cf.Exit next
^Done:
  frame.Publish {} retire [spent x, spent y] at py.X.Done
  cf.Exit next
}
"""


RUN_ROW = """
extern obj.TestRun(%v: B)
  -> Unit
  effects(runs_python)
  c TEST_RUN as unit
  evidence(
    review: "r",
    contract: "c");
"""

INNER = """
macro obj.TestInner(%v: B)
  cases(done(), busy())
  effects(writes(*))
  feedback()
  locked(v) else busy
{
^entry:
  cf.Exit done
}
"""


def locked_program(src: str) -> rop_check.Program:
    return rop_check.check([rop_syntax.parse(src, "x.rop"), LAYOUTS, *FACTS])


def locked_messages(src: str) -> list[str]:
    return [d.message for d in locked_program(src).diagnostics]


class LockedTests(unittest.TestCase):
    """`locked(p) else CASE` on a macro with cases: its body runs in p's
    critical section, and a lock not taken leaves through CASE"""

    def test_round_trip(self):
        self.assertEqual(rop_print.print_file(rop_syntax.parse(LOCKED, "x.rop")), LOCKED)

    def test_verified(self):
        program = locked_program(LOCKED)
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual([str(d) for d in rop_verify.verify(program)], [])

    def test_c(self):
        c = lowered(locked_program(LOCKED), "X.Any")
        lock = "test_swap_first1_held = LOCK_OBJECT(PyValue_AsKnownObjectBorrow(v));"
        self.assertIn(lock, c)
        # The lock not taken goes to the else case's block, with nothing done
        self.assertIn("if (Py_UNLIKELY(!(test_swap_first1_held))) {\n"
                      "    goto rop_X_Any_Done;", c)
        # Each exit of the body unlocks, the store's before the close of
        # the displaced owner.  The element of the atomic array pointer is
        # published with a release store, for readers without the lock
        self.assertEqual(c.count("UNLOCK_OBJECT(PyValue_AsKnownObjectBorrow(v));"), 2)
        store = c.index("_PyValueSlot_StoreRelease(&FT_ATOMIC_LOAD_PTR_RELAXED(")
        self.assertLess(store, c.index("UNLOCK_OBJECT", store))
        self.assertLess(c.index("UNLOCK_OBJECT", store), c.index("ROP_TAIL_CLOSE(old"))
        self.assertLess(c.index(lock), c.index("test_swap_first1_size = "))

    def check_refused(self, src: str, message: str):
        self.assertIn(message, locked_messages(src))

    def test_no_parameter(self):
        self.check_refused(LOCKED.replace("locked(v)", "locked(w)"),
                           "locked(w): no parameter %w")

    def test_not_an_object(self):
        src = LOCKED.replace("%x: B)\n  cases", "%x: B, %n: Size)\n  cases").replace(
            "locked(v)", "locked(n)")
        self.check_refused(src, "locked(n): the lock is an object's, and %n is Size")

    def test_not_a_macro_with_cases(self):
        src = LOCKED + """
macro obj.TestValue(%v: B)
  -> Bool
  effects()
  feedback()
  locked(v) else absent
{
^entry:
  cf.Exit true
}
"""
        self.check_refused(src, "locked(...) is a clause of a macro with cases")

    def test_else_is_a_case(self):
        self.check_refused(LOCKED.replace("else absent", "else gone"),
                           "locked(...) else gone: no case gone")

    def test_else_case_has_no_values(self):
        self.check_refused(LOCKED.replace("else absent", "else hit"),
                           "locked(...) else hit: the case taken when the lock is not "
                           "has no values")

    def test_no_c_function(self):
        self.check_refused(LOCKED.replace("else absent\n", "else absent\n  c _PyTest_Swap\n"),
                           "locked(...): a locked macro has no C function; its uses "
                           "take the lock")

    def test_no_check(self):
        src = LOCKED.replace("  cf.Branch %empty -> ^Out, ^Store",
                             "  %full = arith.Ne %size, 0 : Bool\n  cf.Check %full\n"
                             "  cf.Branch %empty -> ^Out, ^Store")
        self.check_refused(src, "cf.Check in a locked macro: a miss would leave with the "
                           "lock held; branch to a case")

    def test_no_miss(self):
        src = LOCKED.replace("cf.Branch %empty -> ^Out, ^Store",
                             "cf.Branch %empty -> miss, ^Store")
        self.check_refused(src, "a miss in a locked macro would leave with the lock held; "
                           "branch to a case")

    def test_no_python(self):
        src = RUN_ROW + LOCKED.replace("  %new = own.Dup %x : O",
                                       "  obj.TestRun %v : Unit\n"
                                       "  %new = own.Dup %x : O")
        self.check_refused(src, "obj.TestRun in a locked macro (runs_python): the body "
                           "runs while the lock is held")

    def test_no_close(self):
        src = LOCKED.replace("  cf.Exit absent\n}", "  %spare = own.Dup %x : O\n"
                             "  own.Close %spare\n  cf.Exit absent\n}")
        self.check_refused(src, "own.Close in a locked macro: a deallocation can run "
                           "Python; close after the use")

    def test_one_lock_at_a_time(self):
        src = INNER + LOCKED.replace("  cf.Branch %empty -> ^Out, ^Store",
                                     "  obj.TestInner %v -> done ^Inner, busy ^Out\n"
                                     "^Inner:\n  cf.Branch %empty -> ^Out, ^Store")
        self.check_refused(src, "obj.TestInner in a locked macro: one lock at a time")


def edited_messages(*edits: tuple[str, str, str]) -> list[str]:
    """The checker's and verifier's messages for the real sources, each
    edit (file name, old text, new text) applied"""
    files = []
    for path in rop_check.source_files():
        text = path.read_text()
        for name, old, new in edits:
            if path.name == name:
                assert old in text, (name, old)
                text = text.replace(old, new)
        files.append(rop_syntax.parse(text, str(path)))
    program = rop_check.check(files)
    if program.diagnostics:
        return [d.message for d in program.diagnostics]
    program, derived = rop_verify.derive_alloc_points(program)
    return [d.message for d in derived + tuple(rop_verify.verify(program))]


TUPLE_ALLOC = "alloc(_PyRop_TupleAlloc sets(size))"
BUILD_LOOP = """  %size = obj.LoadField %tv, Tuple.size : Size
  own.TakeRange %tv, Tuple.items[0], items[0], %size
"""


# A member slot stored under the owner's lock, with the type version checked
# again under it; the old owner, if any, retires in the publish
LOCKED_SLOT = """\
family py.X(x: Src, y: Src, fb: Fb<Attr>)
  exits(next) generic(Any);

point py.X.Done(current, next_head, clear) keep() spent(x, y) defs();

macro obj.TestStoreMember(%v: B, %r: Recipe<Attr>, %x: B)
  cases(hit(%old: Maybe<O>), absent())
  effects(reads, writes(*))
  feedback()
  requires(val.IsObject(v))
  locked(v) else absent
{
^entry:
  %o = val.AsObject %v : Obj
  %instance_version = obj.InstanceVersion %o, %r : Bool
  cf.Branch %instance_version -> ^Store, ^Out
^Store:
  %y = own.Dup %x : O
  %old = obj.StoreMemberSlot %o, %r, %y : Maybe<O>
  cf.Exit hit(%old)
^Out:
  cf.Exit absent
}

extern obj.TestDiscard(%z: Maybe<O>)
  -> Unit
  effects(releases)
  c TEST_DISCARD as unit
  evidence(
    review: "r",
    contract: "c");

arm py.X.Any shared
  effects(reads, writes(*), releases)
  feedback(read(entry.type_version), read(entry.offset))
  exits(next)
{
^entry:
  %tv = fb.Load %fb, type_version : U32
  %slot = fb.Load %fb, offset : U32
  %r = fb.MakeRecipe {AttrRecipe.type_version = %tv, AttrRecipe.offset = %slot} : Recipe<Attr>
  %v = frame.Use x : B
  %is_object = val.IsObject %v : Bool
  cf.Branch %is_object -> ^Object, ^Done
^Object:
  %w = frame.Use y : B
  obj.TestStoreMember %v, %r, %w -> hit ^Stored, absent ^Done
^Stored(%old: Maybe<O>):
  obj.TestDiscard %old : Unit
  frame.Publish {} retire [spent x, spent y] at py.X.Done
  cf.Exit next
^Done:
  frame.Publish {} retire [spent x, spent y] at py.X.Done
  cf.Exit next
}
"""


class LockedSlotTests(unittest.TestCase):
    """Slot stores in a locked macro: the facts each store needs hold under
    the lock, and the old owner leaves it as a result"""

    def test_verified(self):
        program = locked_program(LOCKED_SLOT)
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual([str(d) for d in rop_verify.verify(program)], [])

    def test_the_type_version_is_checked_under_the_lock(self):
        src = LOCKED_SLOT.replace("cf.Branch %instance_version -> ^Store, ^Out",
                                  "cf.Branch %instance_version -> ^Out, ^Store")
        found = [d.message for d in rop_verify.verify(locked_program(src))]
        self.assertTrue(any("obj.StoreMemberSlot o, r, y requires obj.TypeIs(o, r)" in m
                            for m in found), found)

    def test_an_inline_value_needs_valid_values(self):
        src = LOCKED_SLOT.replace("obj.StoreMemberSlot", "obj.StoreValueSlot")
        found = [d.message for d in rop_verify.verify(locked_program(src))]
        self.assertTrue(any("obj.StoreValueSlot o, r, y requires obj.HasValues(o)" in m
                            for m in found), found)

    def test_the_old_owner_is_owed(self):
        src = LOCKED_SLOT.replace("  obj.TestDiscard %old : Unit\n", "")
        found = [d.message for d in rop_verify.verify(locked_program(src))]
        self.assertTrue(any("leaves old (made by case hit of obj.TestStoreMember" in m
                            for m in found), found)

    def test_c(self):
        c = lowered(locked_program(LOCKED_SLOT), "X.Any")
        self.assertIn("LOCK_OBJECT(PyValue_AsKnownObjectBorrow(v))", c)
        self.assertIn("_PyValueSlot_Exchange(_PyObject_ValueSlot((PyObject *)(", c)
        self.assertIn("UNLOCK_OBJECT(PyValue_AsKnownObjectBorrow(v));", c)


class AllocatorSetsTests(unittest.TestCase):
    """`alloc(SYM sets(f))`: the allocator sets init field f from its size;
    Build.Tuple allocates a Tuple and moves its items in (a span operand's
    take range)"""

    def test_round_trip(self):
        layouts = (rop_check.ROP_DIR / "lib" / "layouts.rop").read_text()
        self.assertIn(f" {TUPLE_ALLOC} heap(containers) {{", rop_print.print_file(
            rop_syntax.parse(layouts, "layouts.rop")))

    def test_c(self):
        program, _ = rop_verify.derive_alloc_points(
            rop_check.load(rop_check.source_files()))
        c = lowered(program, "Build.Tuple")
        self.assertIn("_PyRop_TupleAlloc(build_tuple1_n)", c)
        # The items move straight into the tuple, from the span's homes
        self.assertRegex(c, r"_PyEval_rop_take_items\(&span\d+, "
                            r"&\(\(PyTupleObject \*\)\(build_tuple1_tv\)\)->ob_item\[0\]\);")
        self.assertIn('"obj.TupleTrack", _PyRop_TupleTrack(build_tuple1_tv));', c)
        self.assertNotIn("for (", c)

    def test_size_unset_without_sets(self):
        found = edited_messages(("layouts.rop", TUPLE_ALLOC, "alloc(_PyRop_TupleAlloc)"))
        self.assertTrue(any(m.endswith("escapes with Tuple.size unset") for m in found),
                        found)

    def test_set_again(self):
        found = edited_messages(("displays.rop", BUILD_LOOP, BUILD_LOOP.replace(
            "  own.TakeRange", "  obj.InitField %tv, Tuple.size, %size\n  own.TakeRange")))
        self.assertTrue(any(m.endswith("is already set") and "Tuple.size" in m
                            for m in found), found)

    def test_not_an_init_scalar(self):
        self.assertIn("layout Tuple alloc(... sets(items)): the allocator sets a scalar "
                      "init field of Tuple or an ancestor from its size",
                      edited_messages(("layouts.rop", TUPLE_ALLOC,
                                       "alloc(_PyRop_TupleAlloc sets(items))")))

    def test_spending_macro_allocates_first(self):
        # A take before an allocation leaves the implicit failure with the
        # span spent, which the caller's failure point would keep
        found = edited_messages(("displays.rop",
                                 "  %t = obj.Allocate Tuple, %n : O\n",
                                 "  %early = obj.Allocate Tuple, %n : O\n"
                                 "  %ev = obj.As %early, Tuple : Obj<Tuple>\n"
                                 "  own.TakeRange %ev, Tuple.items[0], items[0], %n\n"
                                 "  own.Close %early\n"
                                 "  %t = obj.Allocate Tuple, %n : O\n"))
        self.assertTrue(any("a macro that spends(items) allocates before it takes any "
                            "of it" in m for m in found), found)


if __name__ == "__main__":
    unittest.main()


# A home that may be vacant: its word as Maybe<B>, and its owner, or nothing,
# taken into the destination (LocalWrite.Restore, SaveLocal)
VACANT_READ = """\
macro frame.TestBound(x: Src)
  -> Bool
  effects(reads)
  feedback()
{
^entry:
  %m = frame.Use x : Maybe<B>
  %present = val.Present %m : Bool
  cf.Exit %present
}
"""

VACANT_TAKE = """\
family py.V(dst: Dst, x: Src)
  exits(next) generic(Take);

point py.V.Done(current, next_head, clear) keep() spent(x) defs(dst);

arm py.V.Take shared
  effects(reads, writes(*), releases on (dst))
  feedback()
  exits(next)
{
^entry:
  %v = own.Take x : Maybe<O>
  frame.Publish {dst = %v} retire [spent x, old dst] at py.V.Done
  cf.Exit next
}
"""


class VacantHomeTests(unittest.TestCase):
    def test_verified(self):
        program = rop_check.check([rop_syntax.parse(VACANT_READ, "v.rop"), LAYOUTS, *FACTS])
        self.assertEqual([str(d) for d in program.diagnostics], [])
        self.assertEqual([d.message for d in rop_verify.verify(program)], [])
        self.assertEqual(diagnostics(VACANT_TAKE), [])

    def test_a_maybe_word_is_not_a_value(self):
        src = VACANT_READ.replace(
            "  %present = val.Present %m : Bool\n  cf.Exit %present\n",
            "  %v = own.Dup %m : O\n  cf.Exit true\n")
        program = rop_check.check([rop_syntax.parse(src, "v.rop"), LAYOUTS, *FACTS])
        self.assertIn("m is Maybe<B>, expected B", [d.message for d in program.diagnostics])

    def test_a_maybe_owner_is_published_or_retired(self):
        src = VACANT_TAKE.replace("frame.Publish {dst = %v} retire [spent x, old dst]",
                                  "frame.Publish {} retire [spent x]").replace(
            "defs(dst)", "defs()")
        self.assertTrue(any("own.Take x" in m for _, _, m in diagnostics(src)),
                        diagnostics(src))

    def test_c(self):
        text = lowered(checked(VACANT_TAKE), "V.Take")
        self.assertIn("PyValue_XDUP(", text)
