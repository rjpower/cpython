"""Tests of the generated products of the register instruction definitions:
Tools/cases_generator/rop_cgen.py and rop_generator.py."""

import dataclasses
import functools
import io
import re
import unittest
from unittest import mock
from pathlib import Path

from test import support, test_tools
from test.support import os_helper

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import handler_table
    import rop_catalog
    import rop_cgen
    import rop_check
    import rop_expand
    import rop_generator
    import rop_layouts
    import rop_machine
    import rop_model
    import rop_print
    import rop_record
    import rop_rules
    import rop_syntax
    import rop_templates
    import rop_trace_ops
    import rop_verify

ROOT = Path(test_tools.basepath)


@functools.cache
def _parse_rop(path: Path) -> tuple[str, "rop_model.SourceFile"]:
    text = path.read_text()
    return text, rop_syntax.parse(text, str(path))


@functools.cache
def _rop_files() -> tuple[Path, ...]:
    return tuple(sorted((ROOT / "Python" / "register_ops").rglob("*.rop")))


@functools.cache
def _source_files() -> tuple[Path, ...]:
    return tuple(rop_check.source_files())


# The declared layouts, which a fixture's feedback clauses and field
# operations name
LAYOUTS = _parse_rop(rop_check.ROP_DIR / "lib" / "layouts.rop")[1]
# The fact declarations, and the rows they use
FACTS = [_parse_rop(p)[1] for p in rop_check.FACT_FILES]


@functools.cache
def _program() -> "rop_check.Program":
    program = rop_verify.verified(
        rop_check.load_files([_parse_rop(p)[1] for p in _source_files()]))
    program = dataclasses.replace(
        program,
        diagnostics=tuple(sorted(
            program.diagnostics + rop_verify.named_facts(program)
            + rop_rules.check(program) + rop_machine.check(program),
            key=rop_check.diagnostic_order)),
    )
    assert not program.diagnostics, program.diagnostics
    return program


@functools.cache
def products() -> "rop_generator.Products":
    program = _program()
    numbers = rop_generator.number_arms(program)
    return rop_generator.lower_all(program, numbers)


@functools.cache
def _templates():
    return rop_templates.build_all(products())


@functools.cache
def _trace_ops_table():
    return rop_trace_ops.table(_program())


@functools.cache
def _arm_entries():
    return rop_generator.arm_entries(products())


@functools.cache
def _cases_text() -> str:
    out = io.StringIO()
    rop_generator.write_cases(out, products(), [])
    return out.getvalue()


SHARED = """\
family py.F(dst: Dst, x: Src)
  exits(next, miss) generic(Any);

point py.F.Done(current, next_head, clear) keep() spent(x) defs(dst);

extern val.IsInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  c PyValue_IsInlineInt as bool
  evidence(
    review: "r",
    contract: "c");

arm py.F.Copy shared
  effects(writes(*), releases)
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.F.Done
  cf.Exit next
}

arm py.F.Any shared
  effects(writes(*), releases)
  feedback()
  exits(next)
{
^entry:
  %v = frame.Use x : B
  %z = own.Dup %v : O
  frame.Publish {dst = %z} retire [spent x, old dst] at py.F.Done
  cf.Exit next
}
"""




# SHARED with a guard whose fact leaves the value counted
COUNTED = SHARED.replace("test(val.IsInlineInt(v))\n  c PyValue_IsInlineInt",
                         "test(val.IsObject(v))\n  c PyValue_IsObject")


# An arm rop_check accepts and rop_verify refuses: the owner it acquires
# leaks and no publish names a point (RV's g01)
UNVERIFIED = """\
family py.Leak(x: Src)
  exits(next);

arm py.Leak.Owner split
  effects(reads, writes(*))
  feedback()
  exits(next)
{
^entry:
  %o = own.Take x : O
  cf.Exit next
}
"""


INLINE = SHARED.replace(
    "extern val.IsInt(%v: B)\n  -> Bool\n  effects()\n  test(val.IsInlineInt(v))\n"
    "  c PyValue_IsInlineInt as bool\n",
    "extern obj.IsInt(%v: B)\n  -> Bool\n  effects()\n  test(val.IsInlineInt(v))\n"
    "  c PyValue_IsInlineInt as bool inline\n").replace(
    "%is_int = val.IsInt %v : Bool", "%is_int = obj.IsInt %v : Bool")


class LayoutOrderTests(unittest.TestCase):
    """`hot` on a family: its arms, less the generic arm, come first in the
    evaluator's layout (IR_TARGET_LAYOUT), the others after"""

    def lowered(self, text):
        program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        return program, rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))

    def test_hot_family_arms_come_first_and_its_generic_last(self):
        hot = SHARED.replace("generic(Any);", "generic(Any) hot;")
        program, p = self.lowered(hot)
        self.assertTrue(program.families["F"].hot)
        self.assertEqual(rop_generator.layout_order(p), ["F_Copy", "F_Any"])
        parsed = rop_syntax.parse(hot, "t.rop")
        self.assertIn(" hot;", printed(parsed, program.families["F"]))

    def test_without_hot_the_source_order_stays(self):
        program, p = self.lowered(SHARED)
        self.assertFalse(program.families["F"].hot)
        self.assertEqual(rop_generator.layout_order(p), list(map(rop_generator.c_name, p.lowered)))


class InlineRowTests(unittest.TestCase):
    """`c SYMBOL as CONVENTION inline`: the arms call the row's own symbol,
    which the inline declarations always inline"""

    def generated(self, text=INLINE):
        import io
        program = rop_check.check([rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        out = {}
        for name in ("cases", "inline"):
            out[name] = io.StringIO()
            getattr(rop_generator, "write_inline_declarations" if name == "inline" else f"write_{name}")(out[name], p, [])
        return {k: v.getvalue() for k, v in out.items()}

    def test_the_arms_call_the_symbol_they_link(self):
        text = self.generated()
        self.assertIn("PyValue_IsInlineInt(", text["cases"])
        self.assertNotIn("_Outlined", text["cases"])
        # every unit that runs the arms includes the declaration
        self.assertIn("static Py_ALWAYS_INLINE bool "
                      "PyValue_IsInlineInt(PyValueBorrow);", text["inline"])

    def test_a_program_without_inline_rows_is_unchanged(self):
        text = self.generated(SHARED)
        self.assertNotIn("_Outlined", "".join(text.values()))

    def test_a_transfer_row_cannot_be_inline(self):
        bad = SHARED.replace("c PyValue_IsInlineInt as bool\n",
                             "c PyValue_IsInlineInt as transfer inline\n")
        program = rop_check.check([rop_syntax.parse(bad, "t.rop"), LAYOUTS, *FACTS])
        self.assertTrue(any("cannot be inline" in d.message
                            for d in program.diagnostics), program.diagnostics)


LEAF_WRITES = SHARED + """
extern obj.Poke(%v: B)
  -> Unit
  effects(WRITES)
  c _poke as unit
  evidence(
    review: "r",
    contract: "CONTRACT");
"""


def declaration_diagnostics(text: str) -> list[str]:
    program = rop_verify.verified(rop_check.check(
        [rop_syntax.parse(text, "t.rop"), LAYOUTS, *FACTS]))
    return [d.message for d in program.diagnostics if "writes" in d.message]


class WritesDeclarationTests(unittest.TestCase):
    def extern(self, writes: str, contract: str = "c") -> list[str]:
        return declaration_diagnostics(
            LEAF_WRITES.replace("WRITES", writes).replace("CONTRACT", contract))

    def test_a_visible_body_with_a_bare_writes_is_refused(self):
        found = declaration_diagnostics(SHARED.replace("writes(*), releases)", "writes, releases)"))
        self.assertEqual(found, ["a bare writes means every field: name the fields its "
                                 "body and callees write"] * 2)

    def test_a_visible_body_declares_the_fields_it_writes(self):
        found = declaration_diagnostics(SHARED.replace("writes(*), releases)", "writes(List.size), releases)"))
        self.assertEqual(len(found), 2, found)
        self.assertTrue(all("may writes Frame.slots, which effects(writes(List.size), releases)"
                            in m for m in found), found)
        self.assertEqual(declaration_diagnostics(
            SHARED.replace("writes(*), releases)", "writes(Frame.slots), releases)")), [])

    def test_an_opaque_extern_names_its_fields(self):
        self.assertEqual(self.extern("writes(List.size, Frame.slots)"), [])
        found = self.extern("writes")
        self.assertEqual(len(found), 1, found)
        self.assertIn("a bare writes means every field: name the fields it writes, or "
                      "declare writes(*)", found[0])

    def test_an_opaque_extern_may_write_any_field_with_a_reason(self):
        found = self.extern("writes(*)")
        self.assertEqual(len(found), 1, found)
        self.assertIn("writes(*) needs its reason in the contract evidence", found[0])
        self.assertEqual(self.extern("writes(*)", "writes(*): a watcher may run Python."), [])

    def test_a_row_that_runs_python_may_leave_writes_bare(self):
        self.assertEqual(self.extern("runs_python, writes"), [])


class FailClosedTests(unittest.TestCase):
    def test_the_generator_writes_nothing_for_an_arm_the_checker_refuses(self):
        import contextlib
        import io
        program = rop_check.check([rop_syntax.parse(UNVERIFIED, "leak.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        with os_helper.temp_dir() as tmp:
            src = Path(tmp) / "leak.rop"
            src.write_text(UNVERIFIED)
            out = Path(tmp) / "cases.c.h"
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                status = rop_generator.main([str(src), "--cases", str(out)])
            self.assertEqual(status, 1)
            self.assertFalse(out.exists())
            self.assertIn("Leak.Owner", err.getvalue())


class ArmLoweringTests(unittest.TestCase):
    def test_publish_takes_inputs_then_reads_old_values_then_writes_then_closes(self):
        # A publish home may be a spent input's home (dst and x name the same
        # slot): the home is emptied first, so the old value read after it is
        # empty and the input is released once, after the output is written
        program = rop_check.check([rop_syntax.parse(COUNTED, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        text = "\n".join(p.lowered["F.Copy"].body)
        order = [text.index(mark) for mark in (
            "own_x = IR_HOME_TAKE(home_x,", "old_dst = IR_HOME_LOAD(home_dst,",
            "IR_HOME_WRITE(home_dst,",
            "ROP_TAIL_CLOSE(own_x,", "ROP_TAIL_CLOSE(old_dst,")]
        self.assertEqual(order, sorted(order))
        self.assertEqual(text.count("ROP_TAIL_CLOSE(own_x,"), 1)

    def test_the_closes_before_a_dispatch_leave_by_a_tail_call(self):
        # Each close drops its count inline; close k's cold block parks its
        # value, then the later closes' values in parking mode, and leaves
        # through close_dispatch (lower_tail_closes)
        program = rop_check.check([rop_syntax.parse(COUNTED, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        text = "\n".join(p.lowered["F.Copy"].body)
        self.assertNotIn("PyValue_XCLOSE(", text)
        tail = "rop_F_Copy_Tail0"
        self.assertIn(f"ROP_TAIL_CLOSE(own_x, {tail}_0);\n"
                      f"ROP_TAIL_CLOSE(old_dst, {tail}_1);\n"
                      "DISPATCH();\n", text)
        # A park leaves for close_dispatch, whose deallocations may read the
        # frame's pc: each publishes it, as no escape point came before
        self.assertIn(f"{tail}_0:\nIR_PUBLISH_IP();\nROP_TAIL_PARK_FIRST(own_x);\n"
                      f"goto {tail}_Rest1;\n"
                      f"{tail}_1:\nIR_PUBLISH_IP();\nROP_TAIL_PARK_FIRST(old_dst);\n"
                      f"goto {tail}_Rest2;\n"
                      f"{tail}_Rest1:\nROP_TAIL_PARK(old_dst);\n"
                      f"{tail}_Rest2:\nROP_TAIL_DISPATCH();", text)

    def test_a_guarded_uncounted_input_is_cleared_and_not_closed(self):
        # The guard in the publish's own block proves x an inline int, which
        # owns no count: a temporary's home is cleared, nothing is closed
        program = rop_check.check([rop_syntax.parse(SHARED, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        text = "\n".join(p.lowered["F.Copy"].body)
        self.assertIn("IR_HOME_WRITE(home_x, B, 0, PyValue_NULL);", text)
        self.assertNotIn("own_x", text)
        self.assertEqual(text.count("ROP_TAIL_CLOSE("), 1)

    def test_an_owners_binding_publishes_the_items_in_one_call(self):
        # d[] = v writes every item into its home before any displaced value
        # is closed (_PyRop_PublishItems), which discharges old(d); the span
        # carries the layout's constant geometry
        program = rop_check.check([rop_syntax.parse(OWNERS, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        self.assertIn("_PyRopItems v;", p.lowered["F.Split"].decls)
        text = "\n".join(p.lowered["F.Split"].body)
        self.assertRegex(text, r'v = _PyRop_Extern\(.*"obj\.Split", _PyRop_Split\(')
        self.assertRegex(text, r"n = \(Py_ssize_t\)IR_\w+\(ir_word\);")
        self.assertRegex(text, r"span\d+ = \(_PyRopSpan\)\{frame, this_instr, 0, "
                               r"IR_\w+\(ir_word\), \d, \d\};")
        order = [text.index(mark) for mark in (
            "IR_PUBLISH_IP();", "_PyRop_PublishItems(&span")]
        self.assertEqual(order, sorted(order))
        self.assertNotIn("PyValue_XCLOSE", text)

    def test_a_call_reads_its_operands_in_their_homes(self):
        # Binary.Generic's slot path (outlined: its case is cold) passes the
        # call the words read from the homes, with no owner of its own: a
        # write to a local while the call runs parks the old value on the
        # frame object.  The temporaries are taken after the call.
        low = products().lowered["Binary.Generic"]
        slots, = [c for c in low.cold if c.name == "Cold_Binary_Generic_Slots"]
        text = "\n".join(slots.body)
        self.assertIn("a0 = PyValue_Borrow(IR_HOME_LOAD(home_x, B, 0));", text)
        self.assertIn("a1 = PyValue_Borrow(IR_HOME_LOAD(home_y, C, 0));", text)
        call = text.index("_PyEval_value_binary_op(")
        self.assertLess(call, text.index("own_x = IR_HOME_TAKE(home_x, B, 0);"))
        self.assertNotIn("PyValue_DUP", text)
        hot = text[:text.index("DISPATCH();")]
        self.assertIn("ROP_TAIL_CLOSE(own_y, rop_Binary_Generic_Tail1_0);\n"
                      "ROP_TAIL_CLOSE(own_x, rop_Binary_Generic_Tail1_1);", hot)

    def test_a_target_is_decoded_by_two_shifts(self):
        # Jump.Poll's signed 24-bit distance at bit 16: shifted up to the
        # word's top bit, then arithmetically down
        text = "\n".join(products().lowered["Jump.Poll"].body)
        self.assertIn("this_instr + 1 + Py_ARITHMETIC_RIGHT_SHIFT(int64_t, "
                      "(int64_t)(ir_word << 24), 40)", text)

    def test_unwind_enters_the_unwinder_without_a_raise_event(self):
        program = rop_check.check([rop_syntax.parse(UNWIND, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        self.assertEqual(p.left_out, {})
        text = "\n".join(p.lowered["U.Restore"].body)
        self.assertIn("PROCESS_ERROR_AT(UNWIND, ", text)
        self.assertNotIn("PROCESS_ERROR_AT(RAISE, ", text)

    def test_a_projection_is_its_groups_home_plus_its_index(self):
        from test.test_register_verify import GROUPS
        program = rop_check.check([rop_syntax.parse(GROUPS, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        self.assertEqual(p.left_out, {})
        decls = "\n".join(p.lowered["W.Drop"].decls)
        self.assertIn("home_window_cursor = &IR_SLOT((IR_A(ir_word) + 1));", decls)
        self.assertIn("home_window_value = &IR_SLOT((IR_A(ir_word) + 2));", decls)
        step = "\n".join(p.lowered["G.Step"].decls)
        self.assertIn("home_pair_receiver = &IR_SLOT(IR_B(ir_word));", step)
        # A projection is never a local's home: no flag test guards the take
        text = "\n".join(p.lowered["W.Drop"].body)
        self.assertNotIn("IR_F_LOCAL", text)
        order = [text.index(mark) for mark in (
            "own_window_cursor = IR_HOME_TAKE(home_window_cursor, A, 1)",
            "own_window_value = IR_HOME_TAKE(home_window_value, A, 2)",
            "ROP_TAIL_CLOSE(own_window_value,", "ROP_TAIL_CLOSE(own_window_cursor,")]
        self.assertEqual(order, sorted(order))

    def test_a_completion_is_a_function_every_handler_of_its_family_finds(self):
        import io
        from test.test_register_verify import COMPLETE
        program = rop_check.check([rop_syntax.parse(COMPLETE, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        numbers = rop_generator.number_arms(program)
        self.assertNotIn("S.Complete", numbers)
        p = rop_generator.lower_all(rop_verify.verified(program), numbers)
        self.assertEqual(p.left_out, {})
        body = "\n".join(p.lowered["S.Generator"].body)
        self.assertIn("enter_slot = (uint16_t)(IR_B(ir_word) + 2);", body)
        self.assertIn("ROP_ENTER(c);", body)
        out = io.StringIO()
        rop_generator.write_completions(out, p, [])
        text = out.getvalue()
        self.assertIn("_PyRop_Complete_S_Complete(\n    PyThreadState *tstate, "
                      "_PyInterpreterFrame *frame, _PyIRWord *site,\n    PyValue ir_value)",
                      text)
        self.assertIn("    v = ir_value;\n", text)
        self.assertIn("[ROP_HANDLER_S_Generator - ROP_FIRST_HANDLER] = "
                      "_PyRop_Complete_S_Complete,", text)

    def test_a_yield_names_the_home_the_sent_value_resumes_into(self):
        from test.test_register_verify import YIELD
        program = rop_check.check([rop_syntax.parse(YIELD, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        self.assertEqual(p.left_out, {})
        self.assertIn("ROP_YIELD(v, IR_B(ir_word));", "\n".join(p.lowered["Y.Value"].body))


UNWIND = """\
family py.U(exc: Src)
  exits(unwind);

point py.U.Raised(current, site, pending) keep(exc) spent() defs();

extern own.RetireFailedOperand(%t: Thread, e: Src)
  cases(err(%x: Err))
  effects(runs_python, raises)
  c RESTORE as raised
  evidence(
    review: "r",
    contract: "c");

arm py.U.Restore split
  effects(runs_python, raises)
  feedback()
  exits(unwind)
{
^entry:
  own.RetireFailedOperand %thread, exc -> err ^Failed
^Failed(%e: Err):
  cf.Exit unwind(py.U.Raised, %e)
}
"""


OWNERS = """\
family py.F(dsts: Span<Dst>, x: Src)
  exits(next);

point py.F.Done(current, next_head, clear) keep(x) spent() defs(dsts);

extern obj.Split(%v: B, %n: Size)
  -> Span<O>
  effects()
  c _PyRop_Split as handle
  evidence(
    review: "r",
    contract: "c");

arm py.F.Split shared
  effects(allocates, writes, releases on (dsts), runs_python)
  feedback()
  exits(next)
{
^entry:
  %n = val.Count dsts : Size
  %x_v = frame.Use x : B
  %v = obj.Split %x_v, %n : Span<O>
  frame.Publish {dsts[] = %v} retire [old dsts] at py.F.Done
  cf.Exit next
}
"""


WRAPPED = """\
extern val.IsInt(%v: B)
  -> Bool
  effects()
  test(val.IsInlineInt(v))
  c PyValue_IsInlineInt as bool
  evidence(
    review: "r",
    contract: "c");

family py.F(dst: Dst, x: Src, fb: Fb<Call>)
  exits(next, miss) events(CALL, C_RETURN);

family py.G(dst: Dst, x: Src)
  exits(next, miss);

arm py.F.A shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  cf.Exit next
}

arm py.G.A shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  cf.Exit next
}

arm py.F.B shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %is_int = val.IsInt %v : Bool
  cf.Check %is_int
  cf.Exit next
}

arm py.F.Observed shared observes
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
"""


class ColdRegionTests(unittest.TestCase):
    """The arms' cold regions are functions of their own
    (rop_cgen.ArmLowerer.outline_cold)"""

    @classmethod
    def setUpClass(cls):
        cls.p = products()

    def region(self, arm, head):
        (c,) = [c for c in self.p.lowered[arm].cold if c.head.endswith("_" + head)]
        return c

    def test_a_raise_region_is_a_function_the_arm_tail_calls(self):
        # Add.Generic's failed call retires its temporary sources, then
        # raises: the arm leaves by a tail call that needs no live value
        arm = "\n".join(self.p.lowered["Add.Generic"].body)
        c = self.region("Add.Generic", "binary_at_origin1_Failed")
        self.assertEqual(c.name, "Cold_Add_Generic_binary_at_origin1_Failed")
        self.assertNotIn("_PyRop_RetireFailedCall", arm)
        self.assertIn(f"IR_OUTLINE_GOTO({c.name});", arm)
        self.assertEqual(c.live, [])
        body = "\n".join(c.body)
        self.assertTrue(body.startswith(f"goto {c.head};"))
        self.assertIn("_PyRop_RetireFailedCall(", body)
        self.assertIn("PROCESS_ERROR_AT(RAISE,", body)

    def test_a_cold_case_runs_the_rest_of_the_arm_out_of_line(self):
        # add_checked_scaled's overflow case is cold: the box and the
        # publish after it run in the outlined copy, given the full sum
        arm = "\n".join(self.p.lowered["Add.Int_TLL"].body)
        c = self.region("Add.Int_TLL", "Overflow")
        self.assertNotIn("_PyValue_BoxInt64", arm)
        self.assertEqual(c.live, [("int64_t", "full")])
        body = "\n".join(c.body)
        self.assertIn("_PyValue_BoxInt64(full)", body)
        self.assertIn("IR_HOME_WRITE(home_dst, A, 0, z);", body)
        self.assertIn("DISPATCH();", body)

    def test_a_float_arm_boxes_nan_out_of_line(self):
        # float_word's absent case (NaN) is cold: the arm writes the word
        # of any other double and leaves the box to the outlined copy
        for name in ("Binary.Float_NB_MULTIPLY_TLL", "Add.Float"):
            with self.subTest(name):
                arm = "\n".join(self.p.lowered[name].body)
                c = self.region(name, "NaN")
                self.assertIn("_PyValue_FloatWord(", arm)
                self.assertNotIn("PyValue_FromDouble", arm)
                self.assertEqual(len(c.live), 1)
                self.assertIn("PyValue_FromDouble(", "\n".join(c.body))

    def test_an_observed_frame_returns_out_of_line(self):
        # frame_unobserved's observed case is cold: Return.Empty tests it
        # first and retires a frame with a frame object, or the profiled
        # one, in a cold region of its own, which the arm tail-calls before
        # any effect
        pop = "\n".join(self.p.lowered["Return.Empty"].body)
        c = self.region("Return.Empty", "Observed")
        self.assertIn('"own.RetireFixed", _PyRop_RetireFixed(tstate, dying, (uint32_t)IR_B(ir_word), '
                      '(uint32_t)IR_C(ir_word)));', pop)
        self.assertNotIn("_PyRop_RetireFrame(", pop)
        self.assertIn(f"IR_OUTLINE_GOTO({c.name});", pop)
        self.assertLess(pop.index("_PyRop_FrameUnobserved("), pop.index("IR_DEPARTED("))
        self.assertEqual(c.live, [])
        body = "\n".join(c.body)
        self.assertIn('"own.RetireFrame", _PyRop_RetireFrame(tstate, odying));', body)
        self.assertIn("ROP_RETURN(dc, h);", body)

    def test_a_declared_region_is_a_hot_function(self):
        # `Python() outline:` in Call.Generic: the arm keeps the adaptation
        # and the native call, and tail-calls the new frame and the switch
        # into a Python callee
        arm = "\n".join(self.p.lowered["Call.Generic"].body)
        c = self.region("Call.Generic", "Python")
        self.assertTrue(c.hot)
        self.assertEqual(c.name, "Out_Call_Generic_Python")
        self.assertEqual(c.live, [])
        self.assertNotIn("_PyRop_PushPython(", arm)
        self.assertIn(f"IR_OUTLINE_HOT_GOTO({c.name});", arm)
        body = "\n".join(c.body)
        self.assertIn("_PyRop_PushPython(", body)
        self.assertIn("ROP_ENTER(c);", body)

    def test_exact_call_and_empty_return_run_in_the_arm(self):
        # Return.Empty's retirement and Call.Exact's guards and push run in
        # each copy of the arm, with no hot outlined region
        arm = self.p.lowered["Return.Empty"].body
        self.assertNotIn("IR_OUTLINE_HOT_GOTO(", "\n".join(arm))
        self.assertIn("IR_DEPARTED(", "\n".join(arm))
        arm = self.p.lowered["Call.Exact"].body
        self.assertNotIn("IR_OUTLINE_HOT_GOTO(", "\n".join(arm))
        self.assertIn("ROP_ENTER(c);", "\n".join(arm))

    def test_exact_pushes_move_their_operands(self):
        # The exact pushes move their arguments by own.TakeRange, which
        # reads each operand word once; the function of an exact-function
        # call, proven an object by obj.FunctionVersion, moves its count
        # into the frame untested, while a bound method's function is not
        # proven an object there
        text = _cases_text()
        exact = "\n".join(self.p.lowered["Call.Exact"].body)
        self.assertRegex(exact, r"_PyRop_TakeRange\(frame, this_instr, \(int\)\((push_exact\d+)"
                                r"_first\), \(int\)\(\1_count\), &\(\(_PyInterpreterFrame \*\)"
                                r"\(\1_c\)\)->slots\[0\]\);")
        self.assertRegex(exact, r"_PyValue_ObjectOwnerSteal\(push_exact\d+_func\)")
        self.assertRegex(text, r"PyValue_AsKnownObjectSteal\(push_bound_exact\d+_func\)")

    def test_deliver_closes_the_old_value_before_the_return(self):
        # frame.Deliver: the old value of the return slot is closed (a close
        # that drains on its zero path, where a finalizer may change the
        # caller's tracing), and the return head is read after it
        body = "\n".join(self.p.lowered["Return.Ordinary"].body)
        self.assertRegex(body, r"_PyValue_XCloseDraining\((deliver\d+)_old\);\n\s*"
                               r"\1_head = \(\(_PyInterpreterFrame \*\)\(caller\)\)"
                               r"->return_pc;\n\s*h = \1_head;")
        self.assertNotIn("_PyRop_Deliver(", body)

    def test_extern_drains_where_it_returns(self):
        # A runs_python leaf drains the finalizer queue right after it
        # returns, before the arm's outcome tests and publication, in the
        # interpreter as in a trace (ROP_LEAF_DRAIN)
        body = "\n".join(self.p.lowered["Unary.Generic"].body)
        call = body.index("_PyRop_UnaryOp(")
        self.assertLess(call, body.index("ROP_LEAF_DRAIN();"))
        for lowered in self.p.lowered.values():
            for lines in [lowered.body, *(c.body for c in lowered.cold)]:
                self.assertFalse(any("ROP_EXIT_DRAIN" in line for line in lines))

    def test_generator_transfers_are_outlined_entries(self):
        # The generator transfers, with their delegation-chain walks, run
        # whole in one function each, which the interpreter's arm and every
        # compiled copy tail-call (GF)
        for name, row in [("ForIter.Gen", "_PyRop_EnterForGenerator("),
                          ("Send.Gen", "_PyRop_EnterGenerator("),
                          ("Yield.Ordinary", "ROP_YIELD("),
                          ("YieldFrom.Delegated", "ROP_YIELD_FROM(")]:
            with self.subTest(arm=name):
                arm = self.p.lowered[name].body
                fn = "Out_" + name.replace(".", "_") + "_entry"
                self.assertEqual([line for line in arm if "IR_OUTLINE" in line],
                                 [f"IR_OUTLINE_HOT_GOTO({fn});"])
                self.assertNotIn(row, "\n".join(arm))

    def test_a_declared_region_follows_its_arm_in_the_layout(self):
        order = rop_generator.layout_order(self.p)
        at = order.index("Call_Generic")
        self.assertEqual(order[at + 1], "Out_Call_Generic_Python")
        text = _cases_text()
        # Its frame switch is the copies' own (IR_SHARED_REGION)
        start = text.index("IR_OUTLINED_FN(Out_Call_Generic_Python) {")
        self.assertEqual(text[:start].rsplit("#define IR_SHARED_REGION", 1)[1][:3], " 1\n")
        end = text.index("TARGET(Call_Generic)", start)
        self.assertIn("#define IR_SHARED_REGION 0", text[start:end])

    def test_arms_share_a_region_of_the_same_text(self):
        # Every outlined function is printed once, with the first arm that
        # has it, and every arm that tail-calls one names a printed one
        defined = []
        for name, low in self.p.lowered.items():
            defined += [c.name for c in low.cold]
            for called in re.findall(r"IR_OUTLINE_(?:HOT_)?GOTO\((\w+)\)",
                                     "\n".join(low.body)):
                self.assertIn(called, defined, name)
        self.assertEqual(len(defined), len(set(defined)))
        sub = "\n".join(self.p.lowered["Binary.Float_NB_SUBTRACT_TTT"].body)
        self.assertEqual(self.p.lowered["Binary.Float_NB_SUBTRACT_TTT"].cold, [])
        self.assertIn("IR_OUTLINE_GOTO(Cold_Binary_Float_NB_INPLACE_ADD_TTT_float_result1_NaN);", sub)
        # CallEx.Py declares locals of its guards that CallEx.NonPy has not;
        # the regions use none of them, so the two arms share them
        self.assertEqual(self.p.lowered["CallEx.NonPy"].cold, [])

    def test_a_completion_keeps_its_cold_regions(self):
        for name, low in self.p.completions.items():
            with self.subTest(name):
                self.assertEqual(low.cold, [])
                self.assertNotIn("IR_OUTLINE_GOTO", "\n".join(low.body))

    def test_an_outline_block_prints_as_parsed(self):
        source = ("""family py.F()
  exits(next);

arm py.F.A split
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Goto ^Rest
^Rest outline:
  cf.Exit next
}
""")
        parsed = rop_syntax.parse(source, "o.rop")
        arm = parsed.decls[1]
        self.assertEqual([b.outline for b in arm.graph.blocks], [False, True])
        self.assertIn("^Rest outline:", printed(parsed, arm))

    def test_a_cold_case_prints_as_parsed(self):
        source = ("""extern val.Split(%a: I64)
  cases(fits(%s: I64), cold big(%w: I64))
  effects()
  c _PyRop_Split as bool_out;
""")
        parsed = rop_syntax.parse(source, "c.rop")
        (x,) = parsed.decls
        self.assertEqual([c.freq for c in x.result.cases],
                         [rop_model.Freq.normal, rop_model.Freq.cold])
        self.assertIn("cases(fits(%s: I64), cold big(%w: I64))", printed(parsed, x))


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


def c_definition(text: str, head: str) -> str:
    """The text of a C function or macro definition that starts with head:
    up to the end of its body (a function's closing brace, a macro's last
    continued line)"""
    start = text.index(head)
    if head.startswith("#define"):
        end = start
        while True:
            end = text.index("\n", end)
            if text[end - 1] != "\\":
                return text[start:end]
            end += 1
    return text[start:text.index("\n}\n", start)]


class FrameTransitionTests(unittest.TestCase):
    """The frame transitions are stated once, in lib/thread.rop: every enter
    expands frame.EnterLinks, every return departs by frame.Depart, and
    neither the interpreter's transfers nor the trace compiler restate a
    field they write (pyjit/design/jit.md 6.6)"""

    # An assignment of a link or of a depth, which the push writes
    LINK_WRITES = (r"return_slot\s*=(?!=)", r"return_pc\s*=(?!=)",
                   r"current_frame\s*=(?!=)", r"\bdepth\s*=(?!=)")

    @classmethod
    def setUpClass(cls):
        cls.program = _program()

    def test_every_enter_runs_the_links(self):
        enters = 0
        for name, arm in self.program.arms.items():
            if arm.graph is None or not any(
                    isinstance(b.term, rop_model.Exit) and b.term.kind == "enter"
                    for b in arm.graph.blocks):
                continue
            enters += 1
            fg = rop_expand.flatten(self.program, arm)
            with self.subTest(arm=name):
                links = (rop_check.ENTER_LINKS, rop_check.ENTER_LINKS_COMPLETING)
                self.assertTrue(any(o.chain and o.chain[-1][0] in links
                                    for o in fg.origin.values()))
        self.assertGreater(enters, 10)

    def test_every_return_departs_by_the_macro(self):
        for name, arm in self.program.arms.items():
            if not name.startswith("Return.") or name == "Return.External":
                continue
            with self.subTest(arm=name):
                callees = {st.value.callee for b in arm.graph.blocks
                           for st in rop_model.flat_stmts(b.stmts)
                           if isinstance(st, rop_model.Let)}
                self.assertIn("frame.Depart", callees)

    def test_a_link_is_written_only_by_a_transition(self):
        # A definition that restates a transition's store does not check
        for layout, field, value in (("Frame", "return_pc", "%h"),
                                     ("Thread", "current_frame", "%f")):
            relink = SHARED + f"""
macro frame.Relink(%t: Thread, %f: Frame, %h: Head)
  -> Head
  effects(writes({layout}.{field}))
  feedback()
{{
^entry:
  obj.StoreField %{"f" if layout == "Frame" else "t"}, {layout}.{field}, {value} : Unit
  cf.Exit %h
}}
"""
            program = rop_check.check([rop_syntax.parse(relink, "t.rop"), LAYOUTS, *FACTS])
            with self.subTest(field=field):
                self.assertTrue(any(f"{layout}.{field}: a frame link is written only by a "
                                    "frame transition" in d.message
                                    for d in program.diagnostics), program.diagnostics)

    def test_the_transfers_write_no_link(self):
        text = (ROOT / "Python" / "ceval_macros.h").read_text()
        for head in ("#define ROP_ENTER(", "#define DISPATCH_INLINED(",
                     "#define IR_ENTER_FRAME(", "#define IR_RUN_FRAME(",
                     "#define ROP_RETURN(", "#define IR_DEPARTED("):
            body = c_definition(text, head)
            for write in self.LINK_WRITES:
                with self.subTest(macro=head, write=write):
                    self.assertIsNone(re.search(write, body))

    def test_the_trace_compiler_names_no_row_of_a_transition(self):
        # Its rules for a call's push, enter and return are bookkeeping: they
        # name ops by declared properties and fields, never a row, and write
        # no thread field (frame.EnterLinks and frame.Depart do)
        text = (ROOT / "Python" / "jit" / "trace" / "state.c").read_text()
        for head in ("\nretire_level(", "\n_PyTraceState_FrameRule(",
                     "\n_PyTraceState_EnterCallee("):
            body = c_definition(text, head)
            # The field accesses and the frame allocation are the primitives
            # the bookkeeping builds from; any other extern named is a row
            named = set(re.findall(r"_PyJIT_OP_\w+|_PyJitB_\w+", body))
            with self.subTest(function=head.strip()):
                self.assertEqual({n for n in named if not n.endswith(
                    ("_LoadField", "_StoreField", "_InitField", "_frame_Allocate"))}, set())
            for name in ("_PyJIT_FIELD_Thread_current_frame",
                         "_PyJIT_FIELD_Frame_depth"):
                with self.subTest(function=head.strip(), name=name):
                    self.assertNotIn(name, body)


class TraceTemplateTests(unittest.TestCase):
    """The tracing JIT's templates (rop_templates, jit.md §6.3): each arm's
    flattened body as data, and the log contract that makes it traceable"""

    @classmethod
    def setUpClass(cls):
        cls.products = products()
        cls.tpls_list, cls.pool, cls.info = _templates()
        cls.tpls = {t.arm: t for t in cls.tpls_list}

    def edges_of(self, tpl, label):
        b = next(b for b in tpl.blocks if b.label == label)
        return rop_templates.term_edges_of(tpl, b.ops[-1])

    def test_traceable_count(self):
        # The count is recorded in the report; it grows as rows gain trace
        # lowerings and never falls below the canonical loops' needs
        n = sum(t.traceable for t in self.tpls.values())
        self.assertGreaterEqual(n, 124)

    def test_canonical_loop_arms_are_traceable(self):
        for arm in ("Add.Int_TLL", "Binary.Int_NB_INPLACE_ADD_LLL",
                    "Binary.Float_NB_INPLACE_ADD", "TestBranch.Int_TEST_LT",
                    "ForIter.List", "ForIter.Range", "LocalRead.Bound_TL",
                    "GetAttr.Shape_TL", "Jump.Warm", "Jump.Poll"):
            with self.subTest(arm=arm):
                self.assertTrue(self.tpls[arm].traceable, self.tpls[arm].reason)

    def test_untraceable_reasons(self):
        observers = [t for t in self.tpls.values()
                     if t.reason == "an observer arm"]
        self.assertTrue(observers)
        # A call that switches frames compiles from its template, whose
        # enter exit pushes the callee; a row that runs Python is compiled
        # after a trace.Flush
        self.assertTrue(self.tpls["Call.Exact"].traceable, self.tpls["Call.Exact"].reason)
        self.assertTrue(self.tpls["Call.Exact"].calls)
        for arm in ("Unary.Generic", "ForIter.Slot", "GetItem.Dict_TTT"):
            with self.subTest(arm=arm):
                self.assertTrue(self.tpls[arm].calls)
                self.assertTrue(self.tpls[arm].traceable, self.tpls[arm].reason)

    def test_a_refined_element_is_decoded_like_an_operand(self):
        # PatternClass.Match reads its three parts as homes of the word and
        # retires the span via nodrain RETIRE_SPAN (from own.RetireSources),
        # making it traceable in JIT-T.
        t = self.tpls["PatternClass.Match"]
        self.assertTrue(t.traceable, t.reason)
        position = [p.operand for p in self.products.program.encodings["PatternClass"].placements
                    ].index("parts")
        elements = [o for o in t.operands if o.position == position]
        home_elems = [o for o in elements if o.kind == "HOME"]
        span_elems = [o for o in elements if o.kind == "SPAN"]
        self.assertEqual([(o.kind, o.bits, o.part) for o in home_elems], [("HOME", 12, 0)] * 3)
        self.assertEqual(len({o.offset for o in home_elems}), 3)
        self.assertEqual([(o.kind, o.bits, o.part) for o in span_elems], [("SPAN", 12, 0)])
        for arm in ("BuildText.Template", "BuildText.Interpolation", "Call.Bound2"):
            with self.subTest(arm=arm):
                self.assertNotIn("element", self.tpls[arm].reason)

    def test_backedge_is_not_expanded(self):
        # Its poll is trace.PollGuard and its counter is the copy's
        self.assertTrue(self.tpls["Jump.Warm"].backedge)
        self.assertFalse(self.tpls["Add.Int_TLL"].backedge)

    def test_range_step_box_edge_is_restartable(self):
        # obj.RangeStep tests the next value before it writes the iterator,
        # so the boxing edge resumes before the word
        edges = self.edges_of(self.tpls["ForIter.Range"], "range_step1_Step")
        box = [e for e in edges if e.freq == rop_templates.FREQ[rop_model.Freq.cold]]
        self.assertEqual(len(box), 1)
        self.assertEqual(box[0].resume, 0)

    def test_cases_follow_the_rows_case_order(self):
        tpl = self.tpls["Add.Int_TLL"]
        op = tpl.blocks[0].ops[-1]
        self.assertIs(op.code, rop_templates.Code.CASES)
        fits, overflow = rop_templates.term_edges_of(tpl, op)
        self.assertEqual(tpl.blocks[fits.block].label, "Fits")
        self.assertEqual(overflow.freq, rop_templates.FREQ[rop_model.Freq.cold])
        # The allocation-failure edge of the box is the generated one
        box = next(b for b in tpl.blocks if b.label == "Overflow").ops[-1]
        self.assertEqual([e.implicit for e in rop_templates.term_edges_of(tpl, box)],
                         [False, True])

    def test_publish_lowering(self):
        codes = [op.code for op in next(
            b for b in self.tpls["ForIter.Range"].blocks if b.label == "Item").ops]
        C = rop_templates.Code
        self.assertEqual(codes, [C.HOME_OLD, C.HOME_WRITE, C.POINT, C.CLOSE, C.EXIT])

    def test_contract_settles_by_facts_and_edges(self):
        # A branch on a test row of logged operands is settled by the facts;
        # disjoint exits by the edge; a fold of feedback by the feedback
        for arm in ("TestBranch.Int_TEST_LT", "ForIter.List", "GetAttr.Shape_TL"):
            with self.subTest(arm=arm):
                self.assertNotIn("not settled", self.tpls[arm].reason)
        unsettled = [t for t in self.tpls.values() if "not settled" in t.reason]
        self.assertTrue(unsettled)

    def test_adaptation_is_not_compiled(self):
        # A generic arm's adaptation is not in its template
        for t in self.tpls.values():
            for b in t.blocks:
                for op in b.ops:
                    if op.code is rop_templates.Code.CASES:
                        self.assertNotIn("install", op.op or "")
                        self.assertNotIn("classify", op.op or "")

    def test_a_generic_arm_keeps_the_words_schedule(self):
        # A trace that runs a generic arm ticks the word's counter as the
        # interpreter does; when it is due the trace leaves before the word,
        # whose generic arm samples and may adapt
        tpl = self.tpls["AttrWrite.Generic"]
        self.assertTrue(tpl.traceable, tpl.reason)
        ticks = [(b, op) for b in tpl.blocks for op in b.ops
                 if op.code is rop_templates.Code.CASES and op.op == "_PyJIT_OP_fb_Tick"]
        self.assertEqual(len(ticks), 1)
        b, op = ticks[0]
        quiet, due = rop_templates.term_edges_of(tpl, op)
        self.assertNotEqual(quiet.block, rop_templates.NO_BLOCK)
        self.assertEqual(due.block, rop_templates.NO_BLOCK)

    def test_ensured_kinds(self):
        tpl = self.tpls["Add.Int_TLL"]
        fits = next(b for b in tpl.blocks if b.label == "Fits")
        word = fits.ops[0]
        self.assertEqual(word.op, "_PyJIT_OP_val_FromIntScaled")
        self.assertEqual(tpl.kinds[word.dst], 1)

    def test_generated_file_is_current(self):
        out = io.StringIO()
        sources = sorted(str(p.relative_to(ROOT)) for p in _source_files())
        pool = rop_templates.Pool()
        pool.consts = dict(self.pool.consts)
        pool.strings = dict(self.pool.strings)
        with mock.patch.object(rop_templates, "build_all",
                               return_value=(self.tpls_list, pool, self.info)):
            rop_templates.write_templates(out, self.products, sources)
        self.assertEqual((ROOT / "Python" / "jit" / "generated" / "generated_jit_templates.h").read_text(),
                         out.getvalue())


class HomeStateTests(unittest.TestCase):
    """The homes of a family's word and their state on each normal edge,
    from the points its arms publish there (rop_generator.family_homes)"""

    @classmethod
    def setUpClass(cls):
        cls.program = _program()

    def states(self, family):
        h = rop_generator.family_homes(self.program, family)
        return tuple(" ".join(f"{k}={v.value[0]}" for k, v in e.items()) for e in h.edges)

    def test_the_families_with_a_home_group(self):
        # P preserve, V vacate, D define, U unknown (the arms differ)
        expected = {
            "ForIter": ("item=D pair.receiver=P pair.cursor=U",
                        "item=P pair.receiver=V pair.cursor=V"),
            "Send": ("completed=P send.receiver=P send.cursor=U send.value=D",
                     "completed=D send.receiver=V send.cursor=V send.value=V"),
            "CleanupThrow": ("completed=P send.receiver=P send.cursor=P send.value=P exc=P",
                             "completed=D send.receiver=V send.cursor=V send.value=V exc=V"),
            "IterOpen": ("pair.receiver=D pair.cursor=D source=V",
                         "pair.receiver=P pair.cursor=P source=P"),
            "IterClose": ("pair.receiver=V pair.cursor=V", "pair.receiver=P pair.cursor=P"),
        }
        for family, edges in expected.items():
            with self.subTest(family):
                self.assertEqual(self.states(family), edges)

    def test_groups_reads_and_vacant_homes(self):
        expected = {
            "ForIter": (2, False, {"pair.receiver", "pair.cursor"}, {"pair.cursor"}),
            "Send": (3, False, {"send.receiver", "send.cursor", "send.value"},
                     {"send.cursor"}),
            "CleanupThrow": (3, False, {"send.receiver", "send.cursor", "send.value", "exc"},
                             {"send.cursor", "send.value"}),
            "IterOpen": (2, True, {"source"}, set()),
            "IterClose": (2, False, {"pair.receiver", "pair.cursor"}, {"pair.cursor"}),
            # A Maybe<Src> operand may be vacant by its type
            "WithExit": (0, False, {"exit_fn", "self", "exc"}, {"self"}),
        }
        for family, (group, out, read, vacant) in expected.items():
            with self.subTest(family):
                h = rop_generator.family_homes(self.program, family)
                self.assertEqual((h.group, h.out, set(h.read), set(h.vacant)),
                                 (group, out, read, vacant))

    def test_every_family_states_each_home_from_its_points(self):
        for family in self.program.families:
            with self.subTest(family):
                h = rop_generator.family_homes(self.program, family)
                self.assertLessEqual(h.vacant, h.read)
                for edge in h.edges:
                    self.assertEqual(tuple(edge), h.homes)
                    if h.out:
                        group = [n for n in h.homes if "." in n]
                        taken = any(e == rop_verify.EDGE_NEXT
                                    for a in self.program.arms_of(family)
                                    for e, _ in self.program.exit_points[a.name])
                        if taken and edge is h.edges[0]:
                            self.assertEqual({edge[n] for n in group},
                                             {rop_generator.HomeState.DEFINE})

    def test_the_word_format_lays_the_homes_out_by_field(self):
        # ForIter(item:Dst, pair:IterPair): item is home 0 (A), the receiver
        # home 1 (B), the cursor home 4; two bits per home and edge
        fmt = rop_generator.arm_format(self.program, self.program.arms["ForIter.Generic"])
        P, V, D, U = range(4)
        def at(edge, home, state):
            return state << 2 * (6 * edge + home)
        self.assertEqual(fmt.roles[1], "_PyIR_ROLE_GROUP")
        self.assertEqual((fmt.group, fmt.normal, fmt.vacant), (2, 0b11, 1 << 4))
        self.assertEqual(fmt.edges, at(0, 0, D) | at(0, 1, P) | at(0, 4, U) |
                                    at(1, 0, P) | at(1, 1, V) | at(1, 4, V))
        # IterOpen(pair:Out<IterPair>, source:Src) defines the pair
        fmt = rop_generator.arm_format(self.program, self.program.arms["IterOpen.Generic"])
        self.assertEqual(fmt.roles[0], "_PyIR_ROLE_GROUP")
        self.assertIn("_PyIR_GROUP_OUT", fmt.flags)
        self.assertEqual((fmt.group, fmt.normal, fmt.vacant), (2, 0b01, 0))
        self.assertEqual(fmt.edges, at(0, 0, D) | at(0, 4, D) | at(0, 1, V))

    def test_every_normal_exit_names_a_point_of_its_family(self):
        for name, pairs in self.program.exit_points.items():
            family = rop_verify.arm_of(self.program, name).family
            for edge, point in pairs:
                with self.subTest(name, edge=edge):
                    self.assertIn(edge, (rop_verify.EDGE_NEXT, rop_verify.EDGE_TAKEN))
                    if point is not None:
                        self.assertEqual(self.program.points[point].family, family)


def wrapped_entries():
    program = rop_check.check([rop_syntax.parse(WRAPPED, "t.rop"), LAYOUTS, *FACTS])
    assert program.diagnostics == (), program.diagnostics
    p = rop_generator.Products(program, rop_generator.number_arms(program), {}, {}, {}, {})
    return rop_generator.arm_entries(p)


class ArmRowTests(unittest.TestCase):
    """The per-handler tables list every arm, and the wrappers of families
    that declare events after the arms"""

    def test_the_arms_of_a_family_with_events_name_its_observer(self):
        entries = wrapped_entries()
        self.assertEqual([e.dotted for e in entries],
                         ["F.A", "G.A", "F.B", "F.Observed"])
        fa, ga, fb, fo = entries
        self.assertEqual((fa.observer, ga.observer, fb.observer, fo.observer),
                         ("F_Observed", None, "F_Observed", None))
        self.assertEqual(fa.events, ("CALL", "C_RETURN"))
        self.assertEqual(fo.events, fa.events)
        self.assertEqual(ga.events, ())
        self.assertFalse(any(e.emitted for e in entries))

    def test_the_handler_ids_are_the_arms(self):
        import io
        program = rop_check.check([rop_syntax.parse(WRAPPED, "t.rop"), LAYOUTS, *FACTS])
        p = rop_generator.Products(program, rop_generator.number_arms(program), {}, {}, {}, {})
        out = io.StringIO()
        rop_generator.write_metadata(out, p, [])
        text = out.getvalue()
        self.assertIn("#define ROP_NUM_HANDLERS 4", text)
        self.assertIn("#define ROP_HANDLER_F_Observed (ROP_FIRST_HANDLER + 3)", text)

    def test_add_int_row_is_derived_from_its_encoding_and_declarations(self):
        entries = _arm_entries()
        add_int = next(e for e in entries if e.dotted == "Add.Int")
        fmt = add_int.format
        self.assertEqual(fmt.roles, ("_PyIR_ROLE_DST", "_PyIR_ROLE_SRC + 0",
                                     "_PyIR_ROLE_SRC + 1", "_PyIR_ROLE_FB"))
        self.assertEqual((fmt.fb, fmt.fb_schema), ("_PyIR_LOC_D", "Binary"))
        self.assertEqual(fmt.effects, ("_PyIR_RAISES", "_PyIR_DEOPTS"))
        self.assertEqual(fmt.operands, "_PyIR_OPERANDS_NONE")
        generic = next(e for e in entries if e.dotted == "Add.Generic")
        self.assertIn("_PyIR_SPECIALIZES", generic.format.effects)
        self.assertIn("_PyIR_ESCAPES", generic.format.effects)

    def test_group_operands(self):
        # A home group takes one GROUP field.  ForIter, Send and CleanupThrow
        # read it and have a destination of their own: the translator steps
        # the group as a window, whose receiver passes through where edge 0
        # keeps it (_PyRegCfg_ArmFormat).  IterClose spends its group;
        # IterOpen defines it (GROUP_OUT).  The edges come from the verified
        # points (load_arm_entries).
        entries = {e.dotted: e for e in _arm_entries()}
        for name, group, keeps, has_dst, out in (
                ("ForIter.Generic", 2, True, True, False),
                ("Send.Generic", 3, True, True, False),
                ("CleanupThrow.Generic", 3, False, True, False),
                ("IterClose.Retire", 2, False, False, False),
                ("IterOpen.Generic", 2, False, True, True)):
            with self.subTest(arm=name):
                fmt = entries[name].format
                self.assertEqual(fmt.group, group)
                self.assertEqual(fmt.roles.count("_PyIR_ROLE_GROUP"), 1)
                at = fmt.roles.index("_PyIR_ROLE_GROUP")
                self.assertEqual("_PyIR_GROUP_OUT" in fmt.flags, out)
                self.assertEqual("_PyIR_ROLE_DST" in fmt.roles, has_dst and not out)
                if not out:
                    kept = fmt.normal & 1 and (fmt.edges >> 2 * at) & 3 == 0
                    self.assertEqual(bool(kept), keeps)

    def test_every_arm_has_a_row_in_every_generated_table(self):
        entries = _arm_entries()
        header = (ROOT / "Include/internal/pycore_ir_metadata.h").read_text()
        ids = (ROOT / "Include/ir_handler_ids.h").read_text()
        old = int(re.search(r"IR_FIRST_ARM\s+(\d+)", ids).group(1))
        total = int(re.search(r"IR_NUM_HANDLERS\s+(\d+)", ids).group(1))
        self.assertEqual(total, old + len(entries))
        for entry in entries:
            handler = old + entry.index
            for table in ("_PyIR_HandlerFlags",):
                with self.subTest(arm=entry.dotted, table=table):
                    section = header[header.index(f"{table}[IR_NUM_HANDLERS] = {{"):]
                    section = section[:section.index("};")]
                    self.assertRegex(section, rf"\[{handler}\] = ")
            self.assertIn(f'[{handler}] = "{entry.dotted}"', header)
            self.assertIn(f"[{handler}] = {{ .flags = _PyIR_VALID", header)

    def test_too_many_handlers_name_the_overflow(self):
        arms = [None] * 512
        # The limit at the checked-in base 0, also under a guard build
        env = self.enterContext(os_helper.EnvironmentVarGuard())
        env.unset("PYJIT_IR_ID_BASE")
        with self.assertRaisesRegex(handler_table.ir_arms.HandlerLimitError,
                                    "1 word kinds and 512 arms and wrappers need "
                                    "513 handler ids, past the 512"):
            handler_table.num_handlers(arms)
        self.assertEqual(handler_table.num_handlers(arms[:511]), 512)


def printed(parsed: "rop_model.SourceFile", decl) -> str:
    """The declaration's text in the printer's concrete syntax"""
    sigs = rop_print.Signatures.of([parsed])
    return "\n".join(rop_print.decl_lines(decl, sigs))


MEMBERS = """\
enum Op(A, B, C);
family py.F(x: Src, op: Enum<Op>) exits(next, miss);
extern val.OpOk(%op: Enum<Op>, %v: B)
  -> Bool
  effects()
  c op_ok_c as bool
  evidence(review: "r", contract: "c");
arm py.F.Fast shared OVER effects() feedback() exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %ok = val.OpOk %op, %v : Bool
  cf.Check %ok
  cf.Exit next
}
"""


def members_program(over: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(MEMBERS.replace("OVER", over), "m.rop"), LAYOUTS, *FACTS])


def guard_args(arm: "rop_model.Arm") -> tuple:
    """The arguments of the row the arm's check tests"""
    stmts = arm.graph.blocks[0].stmts
    (guard,) = [s for s in stmts if isinstance(s, rop_model.Guard)]
    (test,) = [s for s in stmts if isinstance(s, rop_model.Let) and s.name == guard.cond.name]
    return test.value.args


class MemberArmTests(unittest.TestCase):
    """An arm stated over the members of an enum operand (`over(op: ...)`)"""

    def test_each_member_is_an_arm_with_the_member_a_constant(self):
        program = members_program("over(op: A, B)")
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(list(program.arms), ["F.Fast_A", "F.Fast_B"])
        for member in ("A", "B"):
            arm = program.arms[f"F.Fast_{member}"]
            self.assertEqual(arm.member, member)
            self.assertEqual(guard_args(arm)[0], rop_model.Name(member))
        ms = program.member_sets["F.Fast"]
        self.assertEqual((ms.operand, ms.enum, ms.rest), ("op", "Op", None))
        self.assertIsNone(ms.arm_of("C"))

    def test_the_rest_arm_reads_the_operand(self):
        program = members_program("over(op: A; rest)")
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(list(program.arms), ["F.Fast_A", "F.Fast"])
        self.assertEqual(guard_args(program.arms["F.Fast"])[0], rop_model.Name("op"))
        self.assertEqual(program.member_sets["F.Fast"].arm_of("C"), "F.Fast")

    def test_refusals(self):
        cases = [
            ("over(x: A)", "over(x): not an Enum<E> operand of family F"),
            ("over(op: A, D)", "over(op): D not a member of Op"),
            ("over(op: A, A)", "over(op): a member is listed twice"),
            ("over(op: A, B, C; rest)", "over(op): rest, but every member of Op is listed"),
        ]
        for over, message in cases:
            with self.subTest(over=over):
                program = members_program(over)
                self.assertEqual([d.message for d in program.diagnostics], [message])

    def test_the_clause_prints_as_parsed(self):
        source = MEMBERS.replace("OVER", "over(op: A, B; rest)")
        parsed = rop_syntax.parse(source, "m.rop")
        (arm,) = [d for d in parsed.decls if isinstance(d, rop_model.Arm)]
        self.assertIn("over(op: A, B; rest)", printed(parsed, arm))

    def test_branch_truth_arms_take_their_mode_as_a_constant(self):
        p = products()
        ms = p.program.member_sets["BranchTruth.Bool"]
        self.assertEqual(ms.arms, {"BRANCH_IF_FALSE": "BranchTruth.Bool_BRANCH_IF_FALSE",
                                   "BRANCH_IF_TRUE": "BranchTruth.Bool_BRANCH_IF_TRUE"})
        self.assertNotIn("BranchTruth.Bool", p.program.arms)
        text = _cases_text()
        body = text[text.index("TARGET(BranchTruth_Bool_BRANCH_IF_TRUE)"):]
        body = body[:body.index("\n        }\n")]
        # arith.BranchTaken folds on the constant mode: the test is the branch
        self.assertIn("branch_taken = hit;", body)
        self.assertNotIn("ROP_BRANCHMODE", body)
        # The mode sits in field C: the arm does not read it
        self.assertNotIn("IR_C(ir_word)", body)
        # The generic arm installs the member arm of the word's mode
        self.assertIn("_PyRop_Members_BranchTruth_Bool[(uint32_t)IR_C(ir_word)]", text)

    def test_the_table_maps_an_unlisted_member_to_the_generic_arm(self):
        out = io.StringIO()
        rop_generator.write_member_tables(out, products().program)
        self.assertIn(
            "static const uint16_t _PyRop_Members_BranchTruth_Bool[4] = {"
            "ROP_ARM(BranchTruth_Bool_BRANCH_IF_FALSE), "
            "ROP_ARM(BranchTruth_Bool_BRANCH_IF_TRUE), ROP_ARM(BranchTruth_Generic), "
            "ROP_ARM(BranchTruth_Generic)};", out.getvalue())


ENVIRONMENT = """\
family py.F(dst: Dst, x: Src)
  exits(next, miss) generic(Any);

extern obj.Probe(%t: Thread, %f: Frame, %s: Site, %h: Head)
  -> Bool
  effects(reads)
  c probe_c as bool
  evidence(
    review: "r",
    contract: "c");

arm py.F.Probe shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %probe = obj.Probe %thread, %frame, %site, %next_head : Bool
  cf.Check %probe
  cf.Exit next
}

arm py.F.Any shared
  effects()
  feedback()
  exits(next)
{
^entry:
  cf.Exit next
}
"""


LOCALS = """\
enum Op(A, B, C);
family py.F(dst: Dst, x: Src, y: Src, op: Enum<Op>) exits(next, miss);
extern val.OpOk(%op: Enum<Op>, %v: B)
  -> Bool
  effects()
  c op_ok_c as bool
  evidence(review: "r", contract: "c");
arm py.F.Fast shared OVERS effects() feedback() exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %ok = val.OpOk %op, %v : Bool
  cf.Check %ok
  cf.Exit next
}
"""


MATCH = """\
enum Op(A, B, C);
enum Other(C, D);
family py.F(x: Src, op: Enum<Op>) exits(next, miss);
extern val.IsA(%v: B)
  -> Bool
  effects()
  c is_a_c as bool
  evidence(review: "r", contract: "c");
extern val.IsB(%v: B)
  -> Bool
  effects()
  c is_b_c as bool
  evidence(review: "r", contract: "c");
macro arith.Flip(%o: Enum<Op>)
  -> Enum<Op>
  effects()
  feedback()
{
^entry:
  cf.Match %o -> A ^Done(Op.B), B ^Done(Op.A), other ^Done(%o)
^Done(%r: Enum<Op>):
  cf.Exit %r
}
arm py.F.Fast shared over(op: A, B; rest) effects() feedback() exits(next, miss)
{
^entry:
  %v = frame.Use x : B
  %f = arith.Flip %op : Enum<Op>
  MATCH
^A:
  %a = val.IsA %v : Bool
  cf.Check %a
  cf.Exit next
^B:
  %b = val.IsB %v : Bool
  cf.Check %b
  cf.Exit next
}
"""


def match_program(match: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(MATCH.replace("MATCH", match), "m.rop"),
                            LAYOUTS, *FACTS])


def flat_ops(program: "rop_check.Program", arm: str) -> list[str]:
    """The operations and terminators of the arm's flat graph, in order"""
    flat = rop_expand.flatten(program, program.arms[arm])
    ops = []
    for label in flat.order:
        b = flat.blocks[label]
        ops += [st.value.callee for st in b.stmts if isinstance(st, rop_model.Let)]
        ops.append(type(b.term).__name__)
    return ops


class MatchTests(unittest.TestCase):
    """`cf.Match`, a branch on an enum value by member, and its folding where
    the value is a constant"""

    def test_a_member_arm_holds_only_its_members_path(self):
        program = match_program("cf.Match %op -> A ^A, B ^B, other miss")
        self.assertEqual(program.diagnostics, ())
        for member, row, other in (("A", "val.IsA", "val.IsB"), ("B", "val.IsB", "val.IsA")):
            ops = flat_ops(program, f"F.Fast_{member}")
            self.assertIn(row, ops)
            self.assertNotIn(other, ops)
            self.assertNotIn("arith.Eq", ops)
            self.assertNotIn("Branch", ops)

    def test_the_rest_arm_tests_in_order(self):
        program = match_program("cf.Match %op -> B ^B, A ^A, other miss")
        self.assertEqual(program.diagnostics, ())
        (entry, second) = program.arms["F.Fast"].graph.blocks[:2]
        tests = [st.value.args[1].name for b in (entry, second) for st in b.stmts
                 if isinstance(st, rop_model.Let) and st.value.callee == "arith.Eq"]
        self.assertEqual(tests, ["Op.B", "Op.A"])
        self.assertIsInstance(second.term, rop_model.Branch)
        self.assertTrue(second.term.if_false.miss)

    def test_a_constant_result_of_a_macro_settles_a_match(self):
        # Flip swaps A and B: the arm for A takes B's path
        program = match_program("cf.Match %f -> A ^A, B ^B, other miss")
        self.assertEqual(program.diagnostics, ())
        ops = flat_ops(program, "F.Fast_A")
        self.assertIn("val.IsB", ops)
        self.assertNotIn("val.IsA", ops)
        self.assertNotIn("Branch", ops)

    def test_an_exhaustive_match_needs_no_other(self):
        program = match_program("cf.Match %op -> A ^A, B ^B, C ^B")
        self.assertEqual(program.diagnostics, ())
        blocks = program.arms["F.Fast"].graph.blocks
        tests = [st for b in blocks for st in b.stmts
                 if isinstance(st, rop_model.Let) and st.value.callee == "arith.Eq"]
        self.assertEqual(len(tests), 2)

    def test_refusals(self):
        cases = [
            ("cf.Match %op -> A ^A, B ^B", "cf.Match: C of Op have no edge and there is no other"),
            ("cf.Match %op -> A ^A, A ^B, other miss", "cf.Match: A listed twice"),
            ("cf.Match %op -> A ^A, E ^B, other miss", "cf.Match: E is no enum's member"),
            ("cf.Match %op -> A ^A, D ^B, other miss", "cf.Match: the members are of no one enum"),
            ("cf.Match %op -> A ^A, B ^B, C ^B, other miss",
             "cf.Match: every member of Op is listed, so other is never taken"),
            ("cf.Match %op -> other miss, A ^A, B ^B",
             "cf.Match: other is the last edge, and only one"),
        ]
        for match, message in cases:
            with self.subTest(match=match):
                program = match_program(match)
                self.assertIn(message, [d.message for d in program.diagnostics])

    def test_a_qualified_member_settles_the_enum(self):
        # C alone is a member of Op and Other
        program = match_program("cf.Match %op -> Op.C ^A, other ^B")
        self.assertEqual(program.diagnostics, ())
        program = match_program("cf.Match %op -> C ^A, other ^B")
        self.assertIn("cf.Match: the members are of enums Op, Other; qualify one",
                      [d.message for d in program.diagnostics])

    def test_the_match_prints_as_parsed(self):
        source = MATCH.replace("MATCH", "cf.Match %op -> A ^A, cold B ^B, other miss")
        parsed = rop_syntax.parse(source, "m.rop")
        arm = [d for d in parsed.decls if isinstance(d, rop_model.Arm)][0]
        text = printed(parsed, arm)
        self.assertIn("cf.Match %op -> A ^A, cold B ^B, other miss", text)
        match = rop_syntax.parse(text, "m.rop").decls[0].graph.blocks[0].term
        self.assertEqual([(e.case, e.freq, e.miss) for e in match.edges],
                         [("A", None, False), ("B", rop_model.Freq.cold, False),
                          ("other", None, True)])


RULE_ROWS = """\
pure extern val.Box(%s: Scaled51)
  -> O
  effects()
  c box_c as value
  evidence(review: "r", contract: "c");
pure extern val.Pick(%z: F64)
  cases(hit(%v: O), cold absent())
  effects()
  c pick_c as bool_out_hit
  evidence(review: "r", contract: "c");
pure extern arith.Widen(%a: Scaled51)
  -> F64
  effects()
  c widen_c as scalar
  evidence(review: "r", contract: "c");
pure extern val.Unbox(%v: B)
  -> Scaled51
  effects()
  c unbox_c as scalar
  evidence(review: "r", contract: "c");
pure extern val.Double(%v: B)
  -> F64
  effects()
  requires(val.IsInlineNumber(v))
  c double_c as scalar
  evidence(review: "r", contract: "c");
pure extern val.Mix(%a: B, %b: B)
  -> Bool
  effects()
  commutative
  c mix_c as bool
  evidence(review: "r", contract: "c");
extern val.Touch(%v: B)
  -> Bool
  effects(reads(*))
  c touch_c as bool
  evidence(review: "r", contract: "c");
"""

RULES = """\
rule unbox_of_box in fold
  val.Unbox(val.Box(%s))
  => %s;
rule double_of_pick in fold
  val.Double(val.Pick.hit(%z))
  => %z;
rule double_of_box in fold
  val.Double(val.Box(%s))
  => arith.Widen(%s);
"""


class RuleTests(unittest.TestCase):
    """`rule`: engine rules and pattern rules, which rop_rules checks and
    writes as the emit-time rule table (jit.md "Optimizer")"""

    def program(self, rules=RULES, rows=RULE_ROWS):
        return rop_check.check([rop_syntax.parse(rows + rules, "r.rop"), LAYOUTS, *FACTS])

    def diagnostics(self, rules):
        program = self.program(rules)
        return [d.message for d in rop_rules.check(program)]

    def generated(self, rules=RULES):
        out = io.StringIO()
        rop_rules.write_rules(out, self.program(rules), ["r.rop"])
        return out.getvalue()

    def test_a_pattern_rule_is_a_matcher_by_the_rows_view_names(self):
        text = self.generated()
        self.assertEqual(rop_rules.check(self.program()), ())
        self.assertIn("_PyJitV_val_Unbox v = _PyJitV_val_Unbox_from(proto, args);\n"
                      "    const _PyJitIns *p0 = &ir->ins[v.v];\n"
                      "    if (p0->op != _PyJIT_OP_val_Box) {\n"
                      "        return _PyTRACE_RULE_NEXT;\n    }\n"
                      "    _PyJitV_val_Box v0 = _PyJitV_val_Box_in(ir, p0);\n"
                      "    em->stats.folds++;\n    return v0.s;\n", text)
        self.assertIn("if (p0->imm != 0)", text)
        self.assertIn("_PyJitNode n0 = _PyJitB_arith_Widen(v0.s);\n"
                      "    n0.ins.rep = _PyJIT_REP_F64;", text)

    def test_the_table_is_in_declaration_order_with_a_slice_per_op(self):
        text = self.generated()
        names = re.findall(r'_PyTraceRule_\w+, "(\w+)"', text)
        self.assertEqual(names, ["unbox_of_box", "double_of_pick", "double_of_box"])
        self.assertIn("{_PyTRACE_PASS_FOLD, 1, _PyTraceRule_unbox_of_box", text)

    def test_an_engine_rule_names_its_ops_by_selector(self):
        rules = ("rule one in fold on val.Touch c touch_rule;\n"
                 "rule pures in cse on pure operands_only c pure_rule;\n"
                 "rule first in mandatory on any c any_rule;\n")
        text = self.generated(rules)
        self.assertIn("extern _PyJitRef any_rule(", text)
        self.assertIn("{0, 0, any_rule, \"first\"}", text)
        self.assertIn("{_PyTRACE_PASS_CSE, 1, pure_rule, \"pures\"}", text)

    def test_a_commutative_op_matches_in_either_order(self):
        rules = ("rule mix_box in fold\n  val.Mix(val.Box(%s), %y) when %y == 0\n  => true;\n"
                 "rule add_zero in fold\n  arith.Add(%x, 0)\n  => %x;\n")
        text = self.generated(rules)
        self.assertIn("_PyTraceRule_mix_box_1", text)
        self.assertIn("_PyTraceRule_add_zero_1", text)
        self.assertIn("rule_is_const(ir, v.b, 0)", text)
        self.assertIn("rule_is_const(ir, v.a, 0)", text)

    def test_a_repeated_value_is_one_value(self):
        text = self.generated("rule same in fold\n  arith.Sub(%x, %y) when %x == %y\n"
                              "  => 0;\n")
        self.assertIn("_PyTraceRoots_Word(&em->roots, v.a) != "
                      "_PyTraceRoots_Word(&em->roots, v.b)", text)
        self.assertIn("return _PyTraceEmit_Const(em, result_rep(ir, proto, args), 0);", text)

    def test_the_clauses_print_as_parsed(self):
        rules = RULES + ("rule mix in fold\n  val.Mix(%a, val.Box(%s)) when val.IsInlineInt(%a)"
                         " and %s != 0\n  => true;\n"
                         "rule engine in fold on tests operands_only c engine_c;\n")
        parsed = rop_syntax.parse(RULE_ROWS + rules, "r.rop")
        for decl in parsed.decls[len(parsed.decls) - 5:]:
            text = printed(parsed, decl)
            again = rop_syntax.parse(text, "r.rop").decls[0]
            self.assertEqual(again, decl)
        self.assertIn("  when val.IsInlineInt(%a) and %s != 0\n",
                      printed(parsed, parsed.decls[-2]))
        row = [d for d in parsed.decls if getattr(d, "name", None) == "val.Mix"][0]
        self.assertIn("\n  commutative\n", printed(parsed, row))

    def test_a_constant_engine_rule_prints_as_parsed(self):
        text = "rule never in mandatory on val.Mix operands_only false c never_c;\n"
        parsed = rop_syntax.parse(RULE_ROWS + text, "r.rop")
        decl = parsed.decls[-1]
        self.assertIs(decl.constant, False)
        self.assertEqual(printed(parsed, decl).rstrip("\n"), text.rstrip("\n"))
        self.assertEqual(rop_rules.check(self.program(text)), ())

    def test_the_real_rules_are_the_old_inverses(self):
        program = _program()
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(rop_rules.identities(program),
                         [("val.IntScaled", "val.FromIntScaled", None),
                          ("val.AsDouble", "val.FloatWord", 0),
                          ("val.AsDouble", "val.DoubleWord", None),
                          ("val.UntagIndex", "val.TagIndex", None),
                          ("val.TagIndex", "val.UntagIndex", None),
                          ("val.IntIndex", "val.FromInlineInt", None)])

    def test_refusals(self):
        cases = [
            ("rule r in fold\n  val.Unbox(val.Nope(%s))\n  => %s;",
             "val.Nope is no op of the trace table"),
            ("rule r in fold\n  val.Touch(%v)\n  => true;",
             "val.Touch is not a pure op without effects: a rule removes the instruction it "
             "matches"),
            ("rule r in fold\n  val.Unbox(val.Pick(%z))\n  => %z;",
             "val.Pick has cases; name the one that gives the value (hit, absent)"),
            ("rule r in fold\n  val.Unbox(val.Pick.nope(%z))\n  => %z;",
             "val.Pick has no case nope"),
            ("rule r in fold\n  val.Unbox(val.Box(%s, %t))\n  => %s;",
             "val.Box takes 1 operands; the pattern has 2"),
            ("rule r in fold\n  val.Unbox(val.Box(%s))\n  => %t;",
             "%t is not a value of the pattern"),
            ("rule r in fold\n  val.Unbox(val.Box(%s))\n  => arith.Widen(%s);",
             "arith.Widen gives a F64; the matched op gives a SCALED"),
            ("rule r in fold\n  val.Unbox(val.Double(%v))\n  => %v;",
             "val.Double gives a F64; the slot is a WORD"),
            ("rule r in fold\n  val.Double(val.Box(%s))\n  => val.Double(%s);",
             "val.Double requires INLINE_NUMBER of this operand; a `when` condition or the "
             "operand's op must state it"),
            ("rule r in fold\n  val.Unbox(val.Box(%s)) when %t == 0\n  => %s;",
             "%t is not a value of the pattern"),
            ("rule r in fold\n  val.Unbox(val.Box(%s)) when val.IsInlineInt(%s, %s)\n  => %s;",
             "val.IsInlineInt is not a fact of one value that the trace states"),
            ("rule r in nowhere\n  val.Unbox(val.Box(%s))\n  => %s;",
             "nowhere is no rule pass (mandatory, fold, cse, guards, forward, load_cse)"),
            ("rule r in fold on val.Nope c f;", "val.Nope is no op of the trace table "
             "(or pure, tests, any)"),
            ("rule r in fold on pure c f_g h;", "expected ';', found 'h'"),
            ("rule r in fold on pure c 3;", "expected a C symbol, found '3'"),
            ("rule r in fold on val.Mix false c f;",
             "a constant rule is mandatory: a pass mask must not unsettle the branches that "
             "rely on it"),
            ("rule r in mandatory on val.Box false c f;",
             "a constant rule names one op with a Bool result"),
        ]
        for text, message in cases:
            with self.subTest(text=text):
                try:
                    found = self.diagnostics(text)
                except rop_model.RopError as e:
                    found = [e.diagnostic.message]
                self.assertIn(message, found)

    def test_a_refusal_has_the_rules_span(self):
        program = self.program("rule r in fold\n  val.Unbox(val.Nope(%s))\n  => %s;")
        d = rop_rules.check(program)[0]
        self.assertEqual((d.definition, d.span.line), ("r", RULE_ROWS.count("\n") + 2))

    def test_duplicates_are_refused(self):
        self.assertIn("rule unbox_of_box is declared twice; first at",
                      "\n".join(self.diagnostics(RULES + RULES.split("rule double")[0])))
        again = RULES + "rule again in fold\n  val.Unbox(val.Box(%s))\n  => %s;\n"
        self.assertIn("the same rewrite as unbox_of_box", self.diagnostics(again))

    def test_commutative_needs_a_pure_row_of_two_operands_of_one_type(self):
        bad = RULE_ROWS.replace("pure extern val.Mix(%a: B, %b: B)",
                                "pure extern val.Mix(%a: B, %b: O)")
        program = rop_check.check([rop_syntax.parse(bad, "r.rop"), LAYOUTS, *FACTS])
        self.assertIn("commutative is on a pure row of two operands of one type",
                      [d.message for d in program.diagnostics])

    def test_const_comparison_and_rep_conditions_roundtrip_and_generate(self):
        extra_rows = """\
pure extern arith.AddI(%a: I64, %b: I64) -> I64
  effects() commutative c add_i as scalar
  evidence(review: "t", contract: "t");
pure extern arith.EqI(%a: I64, %b: I64) -> Bool
  effects() commutative c eq_i as bool
  evidence(review: "t", contract: "t");
"""
        text = extra_rows + """\
rule add_nonneg_const in fold
  arith.AddI(%x, %k) when const(%k) and %k >= 0 and rep(%x) == I64
  => %x;
rule eq_self_bool in fold
  arith.EqI(%x, %x) when rep(%x) == Bool
  => true;
"""
        parsed = rop_syntax.parse(RULE_ROWS + text, "r.rop")
        add_decl = [d for d in parsed.decls if getattr(d, "name", None) == "add_nonneg_const"][0]
        eq_decl = [d for d in parsed.decls if getattr(d, "name", None) == "eq_self_bool"][0]
        self.assertIn("when const(%k) and %k >= 0 and rep(%x) == I64", printed(parsed, add_decl))
        self.assertIn("when rep(%x) == Bool", printed(parsed, eq_decl))
        program = self.program(text)
        self.assertEqual(rop_rules.check(program), ())
        buf = io.StringIO()
        rop_rules.write_patterns(buf, program, ["r.rop"])
        patterns = buf.getvalue()
        self.assertIn("add_nonneg_const", patterns)
        self.assertIn("eq_self_bool", patterns)
        self.assertIn("_PyJIT_REP_I64", patterns)
        self.assertIn("_PyJIT_REP_BOOL", patterns)

    def test_bad_rep_condition_is_refused(self):
        text = "rule bad_rep in fold\n  val.Unbox(val.Box(%s)) when rep(%s) == BogusRep\n  => %s;\n"
        self.assertIn("BogusRep is not a representation", self.diagnostics(text)[0])

    def test_fact_nonneg_negative_const_and_multi_op_rhs_generate(self):
        extra_rows = """\
pure extern arith.AddI(%a: I64, %b: I64) -> I64
  effects() commutative c add_i as scalar
  evidence(review: "t", contract: "t");
pure extern arith.AndI(%a: I64, %b: I64) -> I64
  effects() commutative c and_i as scalar
  evidence(review: "t", contract: "t");
"""
        text = extra_rows + """\
rule add_reassoc in fold
  arith.AddI(arith.AddI(%x, %c1), %c2) when const(%c1) and const(%c2)
  => arith.AddI(%x, arith.AddI(%c1, %c2));
rule and_neg1 in fold
  arith.AndI(%x, -1) when nonneg(%x)
  => %x;
rule fact_guard in fold
  val.Mix(%a, %b) when val.IsInlineInt(%a)
  => true;
"""
        parsed = rop_syntax.parse(RULE_ROWS + text, "r.rop")
        for rname, snippet in (
            ("add_reassoc", "=> arith.AddI(%x, arith.AddI(%c1, %c2));"),
            ("and_neg1", "arith.AndI(%x, -1)\n  when nonneg(%x)"),
            ("fact_guard", "when val.IsInlineInt(%a)"),
        ):
            decl = [d for d in parsed.decls if getattr(d, "name", None) == rname][0]
            out = printed(parsed, decl)
            self.assertIn(snippet, out)
            self.assertEqual(rop_syntax.parse(out, "r.rop").decls[0], decl)
        program = self.program(text)
        self.assertEqual(rop_rules.check(program), ())
        buf = io.StringIO()
        rop_rules.write_patterns(buf, program, ["r.rop"])
        patterns = buf.getvalue()
        self.assertIn("out->nops = 2;", patterns)
        self.assertIn("_PyJit_OpHasPatternRule", patterns)
        self.assertIn("_PyJIT_REWRITE_TEMP0", patterns)
        self.assertIn("_PyJitSimplify_IsNonNeg(ir,", patterns)
        self.assertIn("_pyjit_pat_is_const(ir, v.b, -1LL)", patterns)
        self.assertIn("fq->query(fq->ctx, _PyTRACE_FACT_INLINE_INT", patterns)
        self.assertIn("fq->out_from_in", patterns)
        rbuf = io.StringIO()
        rop_rules.write_rules(rbuf, program, ["r.rop"])
        self.assertIn("_PyJitSimplify_IsNonNeg(ir,", rbuf.getvalue())


MACHINE_ROWS = """\
machine val.Mix (gpr, gpr) -> gpr reads reg reuse fuses;
machine arith.Widen (gpr) -> fpr reads any;
machine own.Dup (gpr) -> gpr reads reg calls(Py_REF_DEBUG);
lower x64 val.Mix family compare;
lower x64 arith.Widen family doubles clobbers(rax, xmm3);
lower x64 own.Dup family count;
lower aarch64 val.Mix family compare;
lower aarch64 arith.Widen family doubles clobbers(x0, d3);
lower aarch64 own.Dup family count;
"""


class MachineTests(unittest.TestCase):
    """`machine` and `lower`: how the backend treats a machine-lowered op, for
    every target and for x86-64, which rop_machine checks and writes
    (jit.md "Backend")"""

    def program(self, rules=MACHINE_ROWS):
        return rop_check.check([rop_syntax.parse(RULE_ROWS + rules, "m.rop"), LAYOUTS, *FACTS])

    def diagnostics(self, rules):
        try:
            program = self.program(rules)
        except rop_model.RopError as e:
            return [e.diagnostic.message]
        return [d.message for d in rop_machine.check(program)]

    def test_the_rows_make_the_ops_machine_lowered(self):
        program = rop_check.check([rop_syntax.parse(RULE_ROWS, "m.rop"), LAYOUTS, *FACTS])
        lowering = {e.name: e.lowering for e in rop_trace_ops.table(program)[0]}
        self.assertIs(lowering["val.Mix"], rop_trace_ops.Lowering.CALL)
        program = self.program()
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(rop_machine.check(program), ())
        lowering = {e.name: e.lowering for e in rop_trace_ops.table(program)[0]}
        self.assertIs(lowering["val.Mix"], rop_trace_ops.Lowering.MACHINE)
        self.assertIs(lowering["val.Box"], rop_trace_ops.Lowering.CALL)

    def test_the_neutral_rows_are_written(self):
        out = io.StringIO()
        rop_machine.write_machine(out, self.program(), ["m.rop"])
        rows = [line for line in out.getvalue().splitlines() if line.startswith("    [")]
        self.assertEqual(sorted(rows), [
            "    [_PyJIT_OP_arith_Widen] = {_PyTRACE_IN_ANY, 0, 0},",
            "    [_PyJIT_OP_own_Dup] = {_PyTRACE_IN_REG, 0, CALLS_Py_REF_DEBUG},",
            "    [_PyJIT_OP_val_Mix] = {_PyTRACE_IN_REG, 1, _PyJIT_CON_FUSES},"])

    def test_the_target_rows_are_written(self):
        out = io.StringIO()
        rop_machine.write_x64(out, self.program(), ["m.rop"])
        rows = [line for line in out.getvalue().splitlines() if line.startswith("    [")]
        self.assertEqual(sorted(rows), [
            "    [_PyJIT_OP_arith_Widen] = {.clobbers = {[_PyTRACE_GPR] = BIT(RAX), "
            "[_PyTRACE_FPR] = BIT(3)}, .lower = lower_doubles},",
            "    [_PyJIT_OP_own_Dup] = {.clobbers = {}, .lower = lower_count},",
            "    [_PyJIT_OP_val_Mix] = {.clobbers = {}, .lower = lower_compare},"])
        out_a64 = io.StringIO()
        rop_machine.write_aarch64(out_a64, self.program(), ["m.rop"])
        rows_a64 = [line for line in out_a64.getvalue().splitlines() if line.startswith("    [")]
        self.assertEqual(sorted(rows_a64), [
            "    [_PyJIT_OP_arith_Widen] = {.clobbers = {[_PyTRACE_GPR] = BIT(0), "
            "[_PyTRACE_FPR] = BIT(3)}, .lower = lower_doubles},",
            "    [_PyJIT_OP_own_Dup] = {.clobbers = {}, .lower = lower_count},",
            "    [_PyJIT_OP_val_Mix] = {.clobbers = {}, .lower = lower_compare},"])

    def test_the_rows_print_as_parsed(self):
        parsed = rop_syntax.parse(MACHINE_ROWS, "m.rop")
        self.assertEqual(len(parsed.decls), 9)
        for decl in parsed.decls:
            text = printed(parsed, decl)
            self.assertEqual(rop_syntax.parse(text, "m.rop").decls[0], decl)
        self.assertEqual(printed(parsed, parsed.decls[0]),
                         "machine val.Mix (gpr, gpr) -> gpr reads reg reuse fuses;")

    def test_refusals(self):
        rows = MACHINE_ROWS
        cases = [
            (rows + "machine val.Nope (gpr) reads reg;\nlower x64 val.Nope family a;\n",
             "val.Nope is no op of the trace table"),
            (rows.replace("(gpr, gpr) -> gpr", "(gpr, fpr) -> gpr"),
             "val.Mix takes (gpr, gpr), not (gpr, fpr): the classes follow the op table's reps"),
            (rows.replace("-> fpr reads any", "-> gpr reads any"),
             "arith.Widen gives fpr, not gpr: the classes follow the op table's reps"),
            (rows.replace("(gpr, gpr) -> gpr", "(gpr, gpr) -> word"),
             "word is no register class (gpr, fpr, any, none)"),
            (rows.replace("-> fpr reads any", "-> fpr reads some"),
             "reads some: a lowering reads its operands from a register (reg), from a register "
             "or in place (any), or none"),
            (rows.replace("-> fpr reads any", "-> fpr reads any fuses"),
             "arith.Widen fuses into a guard, so it gives a Bool; its result is f64"),
            (rows.replace("calls(Py_REF_DEBUG)", "calls(Py_DEBUG)"),
             "calls(Py_DEBUG): Py_DEBUG is no build condition (Py_REF_DEBUG)"),
            (rows + "machine val.Mix (gpr, gpr) -> gpr reads reg;\n",
             "val.Mix has a machine row at"),
            (rows.replace("lower x64 own.Dup family count;\n", ""),
             "own.Dup has no `lower x64` row"),
            (rows + "lower x64 val.Mix family alu;\n", "val.Mix has a x64 row at"),
            (rows + "lower x64 val.Box family alu;\n",
             "val.Box has no machine row: a target lowers only the ops that machine.rop names"),
            (rows.replace("clobbers(rax, xmm3)", "clobbers(r10)"),
             "r10 is the stack or an emitter scratch register: a lowering writes it without a "
             "declaration"),
            (rows.replace("clobbers(rax, xmm3)", "clobbers(xmm15)"),
             "xmm15 is the stack or an emitter scratch register: a lowering writes it without a "
             "declaration"),
            (rows.replace("clobbers(rax, xmm3)", "clobbers(rsp)"),
             "rsp is the stack or an emitter scratch register: a lowering writes it without a "
             "declaration"),
            (rows.replace("clobbers(rax, xmm3)", "clobbers(rax, rax)"), "rax is named twice"),
            (rows.replace("clobbers(rax, xmm3)", "clobbers(eax)"), "eax is no x86-64 register"),
            (rows.replace("clobbers(x0, d3)", "clobbers(x18)"),
             "x18 is the stack or an emitter scratch register"),
            (rows.replace("lower x64", "lower arm64"), "arm64 is no target (x64, aarch64)"),
            (rows.replace("reads reg reuse fuses;", "reads reg reuse nap;"),
             "'nap' is not a flag of a machine row"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                self.assertTrue(any(message in m for m in self.diagnostics(text)),
                                (message, self.diagnostics(text)))

    def test_a_refusal_has_the_rows_span(self):
        program = self.program(MACHINE_ROWS.replace("(gpr, gpr) -> gpr", "(gpr, fpr) -> gpr"))
        d = rop_machine.check(program)[0]
        self.assertEqual((d.definition, d.span.line), ("machine val.Mix",
                                                       RULE_ROWS.count("\n") + 1))

    def test_the_real_rows_agree_with_the_op_table(self):
        program = _program()
        self.assertEqual(program.diagnostics, ())
        machines = {m.op: m for m in rop_machine.machine_rows(program)}
        x64_lowers = {lo.op: lo for lo in rop_machine.lower_rows(program) if lo.target == "x64"}
        a64_lowers = {lo.op: lo for lo in rop_machine.lower_rows(program) if lo.target == "aarch64"}
        self.assertEqual(set(machines), set(x64_lowers))
        self.assertEqual(set(machines), set(a64_lowers))
        self.assertEqual(set(machines), rop_trace_ops.machine_ops(program))
        # What an encoding fixes: a variable shift is in cl, a division in rdx:rax
        for op, regs in (("arith.Shl", ("rcx",)), ("arith.Shr", ("rcx",)),
                         ("arith.FloorDivChecked", ("rax", "rdx")),
                         ("arith.ModScaled", ("rax", "rdx")),
                         ("arith.LshiftChecked", ("rcx",)), ("arith.RshiftScaled", ("rcx",))):
            self.assertEqual(x64_lowers[op].clobbers, regs, op)
            self.assertEqual(a64_lowers[op].clobbers, (), op)
        # Only a flag result fuses into a guard
        entries = {e.name: e for e in _trace_ops_table()[0]}
        for op, m in machines.items():
            if m.fuses:
                self.assertTrue(rop_machine.is_bool(entries[op]), op)

    def test_the_generated_files_are_current(self):
        program = _program()
        sources = sorted(str(p.relative_to(ROOT)) for p in _source_files())
        for name, writer in (("generated_jit_machine.c.h", rop_machine.write_machine),
                             ("generated_jit_x64.c.h", rop_machine.write_x64),
                             ("generated_jit_aarch64.c.h", rop_machine.write_aarch64),
                             ("generated_jit_rules.c.h", rop_rules.write_rules),
                             ("generated_jit_patterns.c.h", rop_rules.write_patterns)):
            out = io.StringIO()
            writer(out, program, sources)
            self.assertEqual((ROOT / "Python" / "jit" / "generated" / name).read_text(),
                             out.getvalue(), name)


SUFFICIENT = """\
extern val.Mixed(%a: B, %b: B)
  -> Bool
  effects()
  TEST
  c mixed_c as bool
  evidence(review: "r", contract: "c");
"""


class SufficientTests(unittest.TestCase):
    """`sufficient(...)`: facts that make a test row true together, where its
    test(...) facts are necessary only (val.FloatOperands)"""

    CLAUSE = ("test(val.IsInlineNumber(a), val.IsInlineNumber(b))\n"
              "  sufficient(val.IsInlineFloat(a), val.IsInlineNumber(b))\n"
              "  sufficient(val.IsInlineNumber(a), val.IsInlineFloat(b))")

    def program(self, test):
        return rop_check.check([rop_syntax.parse(SUFFICIENT.replace("TEST", test), "s.rop"),
                                LAYOUTS, *FACTS])

    def test_the_table_carries_each_set_by_operand(self):
        program = self.program(self.CLAUSE)
        self.assertEqual(program.diagnostics, ())
        entry = {e.name: e for e in rop_trace_ops.table(program)[0]}["val.Mixed"]
        F = rop_trace_ops.Fact
        self.assertEqual(entry.sufficient,
                         ((0, 0, frozenset({F.INLINE_FLOAT})), (0, 1, frozenset({F.INLINE_NUMBER})),
                          (1, 0, frozenset({F.INLINE_NUMBER})), (1, 1, frozenset({F.INLINE_FLOAT}))))
        self.assertFalse(entry.tests_decide)

    def test_the_clause_prints_as_parsed(self):
        parsed = rop_syntax.parse(SUFFICIENT.replace("TEST", self.CLAUSE), "s.rop")
        text = printed(parsed, parsed.decls[0])
        self.assertIn("  sufficient(val.IsInlineFloat(a), val.IsInlineNumber(b))\n", text)
        self.assertEqual(rop_syntax.parse(text, "s.rop").decls[0].sufficient,
                         parsed.decls[0].sufficient)

    def test_decides_after_the_sets(self):
        program = self.program(self.CLAUSE + " decides")
        self.assertEqual(program.diagnostics, ())
        entry = {e.name: e for e in rop_trace_ops.table(program)[0]}["val.Mixed"]
        self.assertTrue(entry.sufficient_decides)
        parsed = rop_syntax.parse(SUFFICIENT.replace("TEST", self.CLAUSE + " decides"), "s.rop")
        text = printed(parsed, parsed.decls[0])
        self.assertIn("  sufficient(val.IsInlineNumber(a), val.IsInlineFloat(b)) decides\n", text)
        self.assertTrue(rop_syntax.parse(text, "s.rop").decls[0].sufficient_decides)

    def test_it_adds_to_a_test_that_does_not_decide(self):
        for test in ("sufficient(val.IsInlineFloat(a))",
                     "test(val.IsInlineFloat(a)) decides\n  sufficient(val.IsInlineFloat(b))"):
            with self.subTest(test=test):
                self.assertIn("sufficient(...) adds to a test(...) that does not decide",
                              [d.message for d in self.program(test).diagnostics])


class VersionedFactTests(unittest.TestCase):
    """A fact of a type at its version (lib/facts.rop obj.IterSelf): no body,
    and `reads(...)` names the fields whose writes kill it"""

    @classmethod
    def setUpClass(cls):
        cls.program = _program()

    def test_its_kill_set_is_what_it_reads(self):
        for fact in ("obj.IterSelf", "obj.IterByIndex", "obj.HasIternextValue"):
            with self.subTest(fact=fact):
                self.assertEqual(rop_layouts.kill_fields(self.program.layouts,
                                                         self.program.macros, fact),
                                 {"Object.type", "Type.version"})
        # A fact of static types reads nothing that a write changes
        self.assertEqual(rop_layouts.kill_fields(self.program.layouts, self.program.macros,
                                                 "obj.ExactAnyDict"), frozenset())

    def test_the_clause_prints_as_parsed(self):
        src = "fact obj.Mine(%v: B)\n  implies(val.IsObject(v))\n  reads(Object.type, Type.version);\n"
        parsed = rop_syntax.parse(src, "f.rop")
        self.assertEqual(parsed.decls[0].reads, ("Object.type", "Type.version"))
        self.assertEqual(printed(parsed, parsed.decls[0]), src.rstrip("\n"))

    def test_each_is_logged_through_the_row_that_decides_it(self):
        F = rop_trace_ops.Fact
        self.assertEqual(rop_trace_ops.versioned_deciders(self.program),
                         {F.ITER_SELF: "obj.IterSelf", F.ITER_BY_INDEX: "obj.IterByIndex",
                          F.HAS_ITERNEXT_VALUE: "obj.HasIternextValue"})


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
        F = rop_trace_ops.Fact
        for arm, ty in (("Unpack.Tuple", "PyTuple_Type"), ("Unpack.List", "PyList_Type")):
            with self.subTest(arm=arm):
                self.assertTrue(rop_templates.admission_decided(program, program.arms[arm]))
                facts = {(f, t and t.value) for f, t, _ in
                         rop_record.admission_facts(program, program.arms[arm])}
                self.assertIn(("obj.IsExact", ty), facts)
                self.assertNotIn("obj.HasLength", {f for f, _ in facts})


def locals_program(overs: str) -> "rop_check.Program":
    return rop_check.check([rop_syntax.parse(LOCALS.replace("OVERS", overs), "m.rop"), LAYOUTS, *FACTS])


class LocalsArmTests(unittest.TestCase):
    """Slot-class members (`over(locals: ...)`): one arm per combination of
    the family's Src and Dst homes, T or L each, read from the word's flags"""

    def test_each_member_is_an_arm_with_its_letters(self):
        program = locals_program("over(locals: TLL, TTL; rest)")
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(list(program.arms), ["F.Fast_TLL", "F.Fast_TTL", "F.Fast"])
        self.assertEqual(program.arms["F.Fast_TLL"].locals, "TLL")
        self.assertIsNone(program.arms["F.Fast"].locals)
        ls = program.locals_sets["F.Fast"]
        self.assertEqual([name for name, _ in ls.operands], ["dst", "x", "y"])
        self.assertEqual(rop_check.fixed_locals(program, program.arms["F.Fast_TTL"]),
                         {"dst": False, "x": False, "y": True})

    def test_the_row_reads_the_operands_flags(self):
        ls = locals_program("over(locals: TLL; rest)").locals_sets["F.Fast"]
        # dst, x and y sit in fields A, B and C: bits 0, 1 and 2 of the
        # nibble; field D's bit is not an operand's
        row = ls.row()
        self.assertEqual({i for i, arm in enumerate(row) if arm == "F.Fast_TLL"}, {6, 14})
        self.assertEqual(set(row) - {"F.Fast_TLL"}, {"F.Fast"})

    def test_a_qualified_member_belongs_to_one_member_arm(self):
        program = locals_program("over(op: A, B) over(locals: A.TLL, TTT; rest)")
        self.assertEqual(program.diagnostics, ())
        self.assertEqual(list(program.arms), ["F.Fast_A_TLL", "F.Fast_A_TTT", "F.Fast_A",
                                              "F.Fast_B_TTT", "F.Fast_B"])
        self.assertEqual(program.locals_sets["F.Fast_B"].arms, {"TTT": "F.Fast_B_TTT"})

    def test_refusals(self):
        cases = [
            ("over(locals: TL; rest)", "over(locals): member TL does not match F's "
             "locals operands (dst, x, y): 3 letters, each T or L"),
            ("over(locals: TLX; rest)", "over(locals): member TLX does not match F's "
             "locals operands (dst, x, y): 3 letters, each T or L"),
            ("over(op: A) over(locals: C.TLL; rest)", "over(locals): C in C.TLL is not "
             "a member of the arm's over(...) (one of A)"),
            ("over(locals: B.TLL; rest)", "over(locals): B in B.TLL is not a member of "
             "the arm's over(...)"),
            ("over(locals: TLL, TLL; rest)", "over(locals): a member is listed twice "
             "for one arm"),
            ("over(locals: TLL)", "over(locals): without rest, every combination of "
             "dst, x, y is a member: an install meets any word"),
            ("over(op: A) over(op: B)", "over(op): an arm states one set over an enum "
             "operand; a second one is over locals"),
        ]
        for overs, message in cases:
            with self.subTest(overs=overs):
                program = locals_program(overs)
                self.assertEqual([d.message for d in program.diagnostics], [message])

    def test_the_clause_prints_as_parsed(self):
        source = LOCALS.replace("OVERS", "over(op: A) over(locals: A.TLL; rest)")
        parsed = rop_syntax.parse(source, "m.rop")
        (arm,) = [d for d in parsed.decls if isinstance(d, rop_model.Arm)]
        self.assertIn("over(op: A) over(locals: A.TLL; rest)", printed(parsed, arm))

    def test_a_member_arm_tests_no_flag_and_closes_no_vacant_destination(self):
        text = _cases_text()
        body = text[text.index("TARGET(GetAttr_Shape_TL)"):]
        body = body[:body.index("\n        }\n")]
        # obj is a local: no flag test, no take; dst is a vacant temporary
        self.assertNotIn("if (!(ir_word & IR_F_LOCAL", body)
        self.assertNotIn("old_dst", body)
        self.assertIn("assert(PyValue_IsNull(*home_dst));", body)
        self.assertIn("assert((ir_word & (IR_F_LOCAL_A | IR_F_LOCAL_B)) == "
                      "(IR_F_LOCAL_B));", body)
        rest = text[text.index("TARGET(GetAttr_Shape)"):]
        rest = rest[:rest.index("\n        }\n")]
        self.assertIn("if (!(ir_word & IR_F_LOCAL_B))", rest)
        self.assertIn("old_dst = IR_HOME_LOAD(home_dst, A, 0);", rest)

    def test_only_a_member_drops_an_old_value(self):
        # A projection is a temporary but not vacant: an arm without members
        # (ForIter.Generic's pair cursor) loads and closes its old value
        text = _cases_text()
        body = text[text.index("TARGET(ForIter_Generic)"):]
        body = body[:body.index("\n        }\n")]
        self.assertIn("old_pair_cursor = IR_HOME_LOAD(home_pair_cursor, B, 1);", body)
        self.assertNotIn("assert(PyValue_IsNull(", body)

    def test_the_metadata_lists_rows_and_declared_arms(self):
        entries = {e.dotted: e for e in _arm_entries()}
        self.assertEqual(entries["GetAttr.Shape_TL"].declared, "GetAttr_Shape")
        row = entries["GetAttr.Shape"].locals_row
        self.assertEqual(len(row), 16)
        self.assertEqual(set(row), {"GetAttr_Shape", "GetAttr_Shape_TL"})


class EnvironmentTests(unittest.TestCase):
    def test_table_covers_implicit_names_the_checker_knows(self):
        import rop_catalog
        self.assertLessEqual(set(rop_catalog.ENVIRONMENT_C), set(rop_catalog.ENVIRONMENT))

    def test_each_name_has_its_c_expression_in_the_cases(self):
        import io
        program = rop_check.check([rop_syntax.parse(ENVIRONMENT, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        self.assertEqual(p.left_out, {})
        out = io.StringIO()
        rop_generator.write_cases(out, p, [])
        self.assertIn("probe_c(tstate, frame, this_instr, next_instr)", out.getvalue())


INDEXED = """\
family py.F(dst: Dst, x: Src, fb: Fb<Attr>)
  exits(next, miss);

extern obj.Classify(%v: B, %f: Fb<Attr>)
  cases(first(%r: Recipe<Attr>), second(), none())
  effects(reads)
  c classify_c as case_index
  evidence(
    review: "r",
    contract: "c");

arm py.F.Sort shared
  effects()
  feedback()
  exits(next, miss)
{
^entry:
  %x_v = frame.Use x : B
  obj.Classify %x_v, %fb -> first ^A, second ^B, cold none ^C
^A(%r: Recipe<Attr>):
  cf.Exit next
^B:
  cf.Exit next
^C:
  cf.Miss
}
"""


class IndexedConventionTests(unittest.TestCase):
    def test_case_index_row_switches_on_the_result(self):
        program = rop_check.check([rop_syntax.parse(INDEXED, "t.rop"), LAYOUTS, *FACTS])
        self.assertEqual(program.diagnostics, ())
        p = rop_generator.lower_all(rop_verify.verified(program), rop_generator.number_arms(program))
        self.assertEqual(p.left_out, {})
        text = "\n".join(p.lowered["F.Sort"].body)
        self.assertIn("classify_c(", text)
        self.assertIn("&out1", text)
        # The case that falls through needs no test
        self.assertIn("== 1", text)
        self.assertIn("== 2", text)


class GeneratedAddIntTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.products = products()

    def test_metadata_lists_every_arm_in_definition_order(self):
        import io
        out = io.StringIO()
        rop_generator.write_metadata(out, self.products, [])
        text = out.getvalue()
        for i, name in enumerate(self.products.program.arms):
            handler = rop_generator.handler(name)
            self.assertIn(f"#define {handler} (ROP_FIRST_HANDLER + {i})", text)

    def test_add_int_is_emitted(self):
        self.assertIn("Add.Int", self.products.lowered)

    def test_arms_left_out_say_what_blocks_them(self):
        for arm, why in self.products.left_out.items():
            with self.subTest(arm):
                self.assertIn("pending", why)

    def test_add_int_shape(self):
        """About 17 statements (each operation is assigned to a local of its
        own), one type test, no NULL test on the fitting path"""
        low = self.products.lowered["Add.Int"]
        hot = []
        for line in low.body:
            if line.startswith(("rop_Add_Int_Overflow:", "rop_Add_Int_Tail0_0:")):
                break
            hot.append(line.strip())
        statements = [line for line in hot
                      if line.endswith(";") and not line.startswith("goto")]
        self.assertLessEqual(len(statements), 19, hot)
        tests = [line for line in hot if "BothInlineInt" in line]
        self.assertEqual(len(tests), 1)
        self.assertFalse(any("IsNull" in line for line in hot))

    def test_pc_is_published_at_escape_points(self):
        # Rule HT-R1: an arm without an escape point on its fast path never
        # stores the pc there; its outlined overflow region publishes it
        # before the allocation that may read it
        low = self.products.lowered["Add.Int_TLL"]
        self.assertFalse(low.publish_entry)
        self.assertNotIn("IR_PUBLISH_IP();", low.body)
        (region,) = low.cold
        body = [line.strip() for line in region.body]
        publish = body.index("IR_PUBLISH_IP();")
        box = next(i for i, line in enumerate(body) if "_PyValue_BoxInt64" in line)
        self.assertLess(publish, box)
        # The poll publishes only on its slow path, out of line, before
        # the poll
        low = self.products.lowered["Jump.Poll"]
        self.assertFalse(low.publish_entry)
        self.assertNotIn("IR_PUBLISH_IP();", low.body)
        (region,) = low.cold
        body = [line.strip() for line in region.body]
        self.assertEqual(body.count("IR_PUBLISH_IP();"), 1)
        # the poll runs under its honesty scope (pycore_honesty.h)
        call = body[body.index("IR_PUBLISH_IP();") + 1]
        self.assertTrue(call.startswith("ret1 = _PyRop_Extern("), call)
        self.assertIn("_PyRop_Poll(tstate", call)
        # The instrumentation check is a pc escape on the fast path: the
        # arm publishes there, before it, not on entry
        low = self.products.lowered["Resume.Poll"]
        self.assertFalse(low.publish_entry)
        body = [line.strip() for line in low.body]
        self.assertEqual(body.count("IR_PUBLISH_IP();"), 1)
        call = body[body.index("IR_PUBLISH_IP();") + 1]
        self.assertTrue(call.startswith("instrumentation_current = _PyRop_Extern("), call)
        self.assertIn("_PyRop_Instrum", call)

    def test_the_poll_is_cold(self):
        # Rule HT-R3: an event is rare beside the words that test for one,
        # so every arm that polls does it out of line, the split ones too,
        # whose blocks after a transfer are their completions'
        polls = [name for name, low in self.products.lowered.items()
                 if any("_PyRop_Poll(" in line for line in low.body)]
        self.assertEqual(polls, [])
        for name in ("Jump.Poll", "Jump.Warm", "Resume.Poll", "Resume.Warm"):
            low = self.products.lowered[name]
            self.assertTrue(any(any("_PyRop_Poll(" in line for line in c.body)
                                for c in low.cold), name)

    def test_handler_entry_stores_the_pc_by_rule(self):
        text = _cases_text()
        add = text[text.index("TARGET(Add_Int_TLL)"):]
        add = add[:add.index("TARGET(", 10)]
        self.assertIn("IR_PUBLISH_IP_ENTRY();", add)
        self.assertNotIn("frame->instr_ptr = next_instr;", add)
        poll = text[text.index("TARGET(Resume_Poll)"):]
        poll = poll[:poll.index("TARGET(", 10)]
        self.assertNotIn("frame->instr_ptr = next_instr;", poll)
        self.assertIn("IR_PUBLISH_IP();", poll)

    def test_value_api_only(self):
        for low in self.products.lowered.values():
            text = "\n".join(low.decls + low.body)
            self.assertIsNone(re.search(r"\.bits\b|_PyValue_BITS", text), text)

    def test_generated_files_are_current(self):
        sources = sorted(str(p.relative_to(ROOT)) for p in _source_files())
        for name, writer in (("Python/generated_rop_cases.c.h", rop_generator.write_cases),
                             ("Python/generated_rop_completions.c.h",
                              rop_generator.write_completions)):
            out = io.StringIO()
            writer(out, self.products, sources)
            self.assertEqual((ROOT / name).read_text(), out.getvalue(), name)


def c_function(text: str, symbol: str) -> tuple[str, str] | None:
    "The parameters and body of a C function definition in text"
    m = re.search(rf"^{re.escape(symbol)}\(([^)]*)\)\s*\{{", text, re.M)
    if m is None:
        return None
    i, depth = m.end(), 1
    while depth:
        depth += {"{": 1, "}": -1}.get(text[i], 0)
        i += 1
    return m.group(1), text[m.end():i]


class FeedbackLayoutTests(unittest.TestCase):
    """The rows read feedback entries through the entry layouts of
    lib/layouts.rop, the one statement of each field's C member"""

    @classmethod
    def setUpClass(cls):
        cls.products = products()

    def test_rows_declare_the_entry_fields_their_c_reads(self):
        # Scans each row's C body for reads through its entry pointer: the
        # body only, not the functions it calls
        headers = sorted((ROOT / "Include" / "internal").glob("*.h"))
        sources = sorted((ROOT / "Python").glob("*.c"))
        text = "\n".join(p.read_text() for p in headers + sources)
        program = self.products.program
        checked = 0
        for name, x in program.externs.items():
            fbs = [p for p in x.params if isinstance(p.type, rop_model.SchemaType)
                   and p.type.ctor is rop_catalog.SchemaCtor.Fb]
            if not fbs or x.c is None:
                continue
            found = c_function(text, x.c.symbol)
            if found is None:
                continue
            params, body = found
            pointer = re.search(r"\b_PyFb\w+\s*\*\s*(\w+)", params)
            if pointer is None:
                continue
            layout = program.layouts.of_schema_type(fbs[0].type)
            declared = {a.field for a in x.contract.feedback
                        if a.mode is rop_catalog.AccessMode.read}
            if layout is None or "entry" in declared:
                continue
            # A plain store is a write, not a read
            reads = re.findall(rf"\b{pointer.group(1)}->([\w.]+)\b(?!\s*=[^=])", body)
            for member in reads:
                field = next((f.name for f in layout.fields if member == f.member), None) or next(
                    (f.name for f in layout.fields
                     if member in f.aliases or f.member.startswith(member + ".")), None)
                with self.subTest(row=name, member=member):
                    self.assertIn(f"entry.{field}", declared, f"{x.c.symbol} reads {member}")
            checked += 1
        self.assertGreater(checked, 5)


def _mutated_files(edits_by_file) -> list["rop_model.SourceFile"]:
    """Parsed register_ops/*.rop files with edits_by_file applied, reusing
    cached parses for every untouched file."""
    files = []
    for path in _rop_files():
        edits = edits_by_file.get(path.name)
        text, parsed = _parse_rop(path)
        if not edits:
            files.append(parsed)
            continue
        for old, new in edits:
            assert old in text, old
            text = text.replace(old, new, 1)
        files.append(rop_syntax.parse(text, str(path)))
    return files


def mutated_program(filename: str, old: str, new: str) -> "rop_check.Program":
    """The checked definitions with the first `old` of filename replaced"""
    return rop_check.check(_mutated_files({filename: ((old, new),)}))


def _lower_subset(program: "rop_check.Program", arm_names) -> "rop_generator.Products":
    """Lower only arm_names of program into a Products, avoiding full-table
    lowering and template building when a test inspects specific arms."""
    numbers = rop_generator.number_arms(program)
    points = rop_generator.point_numbers(program)
    generic_c = {f: rop_generator.c_name(f"{f}.{fam.generic}") if fam.generic else None
                 for f, fam in program.families.items()}
    generic_arms = {f: f"{f}.{fam.generic}" if fam.generic else None
                    for f, fam in program.families.items()}
    lowered = {
        name: rop_cgen.lower_arm(program, program.arms[name], numbers, points, generic_c)
        for name in arm_names
    }
    return rop_generator.Products(program, numbers, points, lowered, {}, generic_arms)


def edited_products(filename: str, edits, also=None, *, arms=None) -> "rop_generator.Products":
    """The lowered products of the definitions with each (old, new) of
    edits applied once to filename, and of also's edits (by file name) to
    theirs"""
    by_file = {filename: edits, **(also or {})}
    program = rop_verify.verified(rop_check.check(_mutated_files(by_file)))
    assert not program.diagnostics, program.diagnostics
    if arms is not None:
        return _lower_subset(program, arms)
    return rop_generator.lower_all(program, rop_generator.number_arms(program))


def edited_diagnostics(filename: str, old: str, new: str) -> list[str]:
    """The checker's messages for the definitions with old replaced by new
    once in filename"""
    return [f"{d.definition}: {d.message}"
            for d in mutated_program(filename, old, new).diagnostics]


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
        cls.entries = {rop_trace_ops.op_id(e.name): e
                       for e in _trace_ops_table()[0]}

    def ops_of(self, tpl):
        return [op for b in tpl.blocks for op in b.ops]

    def test_each_witnessed_requirement_names_its_check(self):
        for arm in ("GetItem.UnicodeAsciiChar",):
            with self.subTest(arm=arm):
                tpl = self.tpls[arm]
                ops = self.ops_of(tpl)
                (op, by, want), = tpl.witnesses
                self.assertEqual(self.entries[ops[op].op].witnessed, ("obj.InBounds(k, v)",))
                self.assertEqual(want, 1)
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
                with self.assertRaisesRegex(rop_trace_ops.ContractError,
                                            f"{name}: declared inlines, but {why}"):
                    rop_templates.build_all(products)

    def test_a_requirement_no_check_establishes_is_refused(self):
        # The bound comes from a leaf's case: the verifier proves it, but no
        # check the trace can carry establishes it
        products = edited_products("items.rop", [
            ("""  %str_in_bounds = obj.StrInBounds %l, %i : Bool
  cf.Check %str_in_bounds
  %item = obj.UnicodeAsciiChar %l, %i : Maybe<B>""",
             """  obj.StrInBoundsProbe %l, %i -> yes ^Within, cold no ^Raced
^Raced:
  cf.Miss
^Within:
  %item = obj.UnicodeAsciiChar %l, %i : Maybe<B>"""),
            ("// The cached one-character string of an ASCII character at an in-bounds index", """\
extern obj.StrInBoundsProbe(%v: B, %k: B)
  cases(yes(), no())
  effects(reads)
  requires(obj.IsExact(v, str), val.IsInlineInt(k))
  ensures(yes.obj.InBounds(k, v))
  c _PyRop_StrInBoundsProbe as bool_cases
  evidence(review: "r", contract: "c");

// The cached one-character string of an ASCII character at an in-bounds index"""),
        ], arms=("GetItem.UnicodeAsciiChar",))
        with self.assertRaisesRegex(rop_trace_ops.ContractError,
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
        F = rop_trace_ops.Fact
        program = self.products.program
        decided = {arm: rop_templates.admission_decided(program, program.arms[arm])
                   for arm in ("TestBranch.Set_CONTAINS", "TestBranch.Dict_CONTAINS",
                               "Binary.Int", "Add.Int", "GetItem.ListIndex",
                               "GetItem.Getitem", "Binary.Float_NB_MULTIPLY", "IterOpen.Self",
                               "IterOpen.Indexed")}
        # GetItem.Getitem's only test (obj.GetItemFrameReady) declares no
        # facts: the log's facts never select it (unit RF's deltablue log)
        self.assertEqual(decided, {"TestBranch.Set_CONTAINS": True,
                                   "TestBranch.Dict_CONTAINS": True,
                                   "Binary.Int": True, "Add.Int": True,
                                   "GetItem.ListIndex": True, "GetItem.Getitem": False,
                                   "Binary.Float_NB_MULTIPLY": True, "IterOpen.Self": True,
                                   "IterOpen.Indexed": True})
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
        (exc,) = arms["ExceptEnter.Install"].signature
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
        found = self.diagnostics("exceptions.rop", "arm py.Reraise.Origin(exc: Exception)",
                                 "arm py.Reraise.Origin(lasti: Src<int>, exc: Exception)")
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


class SyntaxFormTests(unittest.TestCase):
    OLD = "family F(x: Src) exits(next);\n"

    def test_old_form_is_refused(self):
        with self.assertRaises(rop_syntax.RopError):
            rop_syntax.parse(self.OLD, "old.rop")

    def test_comments_round_trip(self):
        for path in _rop_files():
            with self.subTest(path=path.name):
                text, parsed = _parse_rop(path)
                again = rop_print.print_file(parsed)
                self.assertEqual(parsed, rop_syntax.parse(again, str(path)))
                comments = lambda s: [l.strip() for l in s.splitlines()
                                      if l.strip().startswith("//")]
                self.assertEqual(comments(text), comments(again))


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
        return {e.name: e for e in rop_trace_ops.table(program)[0]}["val.IsInt"]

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
        by_id = {rop_trace_ops.op_id(n): e for n, e in self.entries.items()}
        for tag, (op, n) in guards.items():
            with self.subTest(tag=tag):
                self.assertTrue(by_id[op].tests_decide)
        program = mutated_program("val.rop", "test(val.IsObject(v)) decides",
                                  "test(val.IsObject(v))")
        entries = rop_trace_ops.table(program)[0]
        mutated = rop_templates.kind_guards(program, {e.name: e for e in entries})
        self.assertNotEqual(mutated, guards)

    def test_a_macro_that_tests_more_does_not_decide(self):
        program = rop_verify.verified(mutated_program(
            "calls.rop", "test(obj.IsExact(fn, function))",
            "test(obj.IsExact(fn, function)) decides"))
        self.assertEqual([d.definition for d in program.diagnostics if "decides" in d.message],
                         ["obj.FunctionVersion"])


class TraceOpNamesTests(unittest.TestCase):
    """The trace IR's operand names and views (rop_trace_ops, jit.md §4.3)"""

    @classmethod
    def setUpClass(cls):
        cls.program = _program()
        cls.entries = {e.name: e for e in _trace_ops_table()[0]}

    def view(self, name):
        return "\n".join(rop_trace_ops.view_lines(self.entries[name]))

    def build(self, name):
        return "\n".join(rop_trace_ops.builder_lines(self.entries[name]))

    def test_every_operand_has_a_name(self):
        for e in self.entries.values():
            with self.subTest(op=e.name):
                self.assertEqual(len(e.names), len(e.args))
                self.assertEqual(len(set(e.names)), len(e.names))

    def test_row_names_come_from_the_signature(self):
        self.assertEqual(self.entries["arith.AddChecked"].names, ("a", "b"))
        self.assertEqual(self.entries["val.FloatWord"].names, ("z",))
        for name, e in self.entries.items():
            if not e.args:
                continue
            row = self.program.externs.get(name)
            if row is None:
                continue
            with self.subTest(op=name):
                # A value-span parameter expands to (ptr, length), and an out
                # slot is the last operand (rop_trace_ops).
                expected = []
                for p in rop_trace_ops.wired_params(row):
                    if rop_trace_ops.value_span(p.type) is not None:
                        expected.extend((p.name, f"{p.name}_n"))
                    else:
                        expected.append(p.name)
                if e.out:
                    expected.append("out_slot")
                self.assertEqual(e.names, tuple(expected))

    def test_refused_names(self):
        e = self.entries["arith.AddChecked"]
        for names, imm in (((), None), (("a", "a"), None), (("a", "b"), "a"),
                           (("a", "if"), None), (("a", "1b"), None)):
            with self.subTest(names=names, imm=imm):
                bad = dataclasses.replace(e, names=names, imm=imm)
                with self.assertRaises(rop_trace_ops.OpNamesError):
                    rop_trace_ops.check_names([bad])
        rop_trace_ops.check_names([e])

    def test_frame_flags(self):
        """new_frame from a declared NewFrame result; dead_frame, the
        DeadFrame operand (from 1) that the row does not borrow"""
        flags = {name: (self.entries[name].new_frame, self.entries[name].dead_frame)
                 for name in ("frame.Allocate", "frame.PushGetitem", "own.RetireFrame",
                              "own.RetireFixed", "frame.Unobserved")}
        self.assertEqual(flags, {"frame.Allocate": (True, 0), "frame.PushGetitem": (True, 0),
                                 "own.RetireFrame": (False, 2),
                                 "own.RetireFixed": (False, 2),
                                 "frame.Unobserved": (False, 0)})

    def test_row_view(self):
        v = self.view("arith.AddChecked")
        self.assertIn("_PyJitRef a; _PyJitRef b; int64_t ncase;", v)
        self.assertIn("_PyJitView_Check(ins, _PyJIT_OP_arith_AddChecked, 2, 2)", v)
        self.assertIn("_PyJitV_arith_AddChecked_of(const _PyJitIR *ir, uint32_t k)", v)
        self.assertIn("_PyJitV_arith_AddChecked_from(const _PyJitIns *ins", v)

    def test_primitive_view(self):
        v = self.view("own.Close")
        self.assertIn("_PyJitRef value;", v)
        self.assertNotIn("imm", v)
        self.assertIn("_PyJitRef obj; _PyJitRef offset;", self.view("obj.AddressAt"))

    def test_field_view(self):
        v = self.view("obj.StoreField")
        self.assertIn("_PyJitRef obj; _PyJitRef index; _PyJitRef value; uint16_t field; "
                      "int64_t at;", v)
        self.assertIn("ins->nargs == 3 ? x[1] : _PyJIT_NO_REF", v)
        self.assertIn("int64_t at;", self.view("obj.LoadField"))
        self.assertNotIn("value", self.view("obj.LoadField"))

    def test_trace_op_views(self):
        self.assertIn("int64_t value;", self.view("trace.Const"))
        self.assertIn("_PyJitRef entry; _PyJitRef back;", self.view("trace.Phi"))
        self.assertIn("_PyJitRef cond;", self.view("trace.Guard"))
        self.assertIn("_PyJitRef value; int64_t index;", self.view("trace.Result"))
        self.assertEqual(self.view("trace.Loop"), "")

    def test_builders(self):
        self.assertIn("_PyJitB_trace_Phi(_PyJitRef entry, _PyJitRef back, int64_t not_nan)",
                      self.build("trace.Phi"))
        self.assertIn("_PyJitB_obj_LoadField(_PyJitRef obj, _PyJitRef index, "
                      "uint16_t field, int64_t at)", self.build("obj.LoadField"))
        self.assertIn("_PyJitB_trace_Loop(void)", self.build("trace.Loop"))

    def test_call_residual_is_gone(self):
        self.assertNotIn("trace.CallResidual", self.entries)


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
        entries = {rop_trace_ops.op_id(e.name): e.name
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


class TraceCallTests(unittest.TestCase):
    """How a trace calls a row's C function directly (rop_trace_ops, the
    module docstring): a struct by value, a span's held case, a struct
    payload or second payload word in the out slot, the outcome table, and
    the C type of every handle a row passes"""

    @classmethod
    def setUpClass(cls):
        cls.program = _program()
        entries, cls.calls, cls.refused = _trace_ops_table()
        cls.entries = {e.name: e for e in entries}

    def adapter(self, row):
        e = self.entries[row]
        return "\n".join(rop_trace_ops.adapter_lines(self.calls[e.callee], e.callee,
                                                     self.program))

    def outcomes(self, row):
        """Each case's tests, as (test, part) pairs, and its payload part"""
        return [(tuple((t.test, t.part.name) for t in o.tests), o.payload.name)
                for o in self.entries[row].outcomes]

    def test_struct_payload_is_its_out_slot(self):
        e = self.entries["fb.PolyMethod"]
        self.assertIs(e.lowering, rop_trace_ops.Lowering.CALL)
        self.assertEqual(e.names[-1], "out_slot")
        self.assertEqual(e.args[-1], rop_trace_ops.Rep.PTR)
        self.assertEqual((e.struct, e.out), ("_PyAttrRecipe", "_PyAttrRecipe"))
        self.assertEqual(e.cases, (rop_trace_ops.Rep.PTR, rop_trace_ops.Rep.NONE))
        self.assertIs(e.out_kind, rop_trace_ops.OutKind.SLOT)
        self.assertEqual(self.outcomes("fb.PolyMethod"),
                         [((("TRUE", "R0"),), "SLOT"), ((("FALSE", "R0"),), "NONE")])
        self.assertIn("(_PyAttrRecipe *)(uintptr_t)args[3])", self.adapter("fb.PolyMethod"))
        # The call writes the recipe's fields
        index = rop_trace_ops.field_index(self.program)
        self.assertIn(index["AttrRecipe.type_version"], e.writes)

    def test_struct_operand_is_by_value(self):
        e = self.entries["obj.ValueGetsetRead"]
        self.assertIs(e.lowering, rop_trace_ops.Lowering.CALL)
        self.assertEqual(e.structs, 0b1)
        self.assertIsNone(e.out)
        self.assertIn("_PyAttr_GetSetRead(*(const _PyAttrRecipe *)(uintptr_t)args[0], "
                      "(PyValueBorrow){args[1]})", self.adapter("obj.ValueGetsetRead"))
        self.assertIn("_PyTRACE_CS_AGG(sizeof(_PyAttrRecipe), 0)",
                      rop_trace_ops.call_csig(self.calls[e.callee]))

    def test_span_that_holds_is_the_case_after_the_declared(self):
        e = self.entries["obj.ListCopyItems"]
        self.assertEqual(e.cases, (rop_trace_ops.Rep.PTR, rop_trace_ops.Rep.NONE,
                                   rop_trace_ops.Rep.NONE, rop_trace_ops.Rep.WORD))
        self.assertEqual(e.owned, 0b1000)
        self.assertEqual(e.held, (3, 0))
        self.assertEqual(self.entries["obj.TupleItemsHeld"].held, (1, 0))
        # Through the out parameter: the span in the result area, its hold
        # (M1) what tells the held case from the declared one
        self.assertIs(e.out_kind, rop_trace_ops.OutKind.AREA)
        self.assertEqual(self.outcomes("obj.ListCopyItems"), [
            ((("ZERO", "R0"), ("NULL", "M1")), "M0"),
            ((("POSITIVE", "R0"),), "NONE"),
            ((("NEGATIVE", "R0"),), "NONE"),
            ((("ZERO", "R0"), ("NONNULL", "M1")), "M1"),
        ])
        self.assertIn("(_PyRopItems *)&parts[_PyTRACE_PART_M0]",
                      self.adapter("obj.ListCopyItems"))
        # By value: three words, a result in memory
        self.assertEqual(self.outcomes("obj.TupleItemsHeld"),
                         [((("NULL", "M1"),), "M0"), ((("NONNULL", "M1"),), "M1")])
        self.assertIn("memcpy(&parts[_PyTRACE_PART_M0], &r, sizeof(r));",
                      self.adapter("obj.TupleItemsHeld"))

    def test_second_payload_word_is_in_the_out_slot(self):
        e = self.entries["obj.IndexedStep"]
        self.assertIs(e.lowering, rop_trace_ops.Lowering.CALL)
        self.assertEqual((e.struct, e.out), (None, "uint64_t"))
        self.assertEqual(e.names, ("it", "c", "out_slot"))
        self.assertIn("(PyValue *)(uintptr_t)args[2])", self.adapter("obj.IndexedStep"))
        self.assertEqual([p for _, p in self.outcomes("obj.IndexedStep")], ["R1", "R1", "NONE"])

    def test_case_payload_is_the_index_and_the_payload(self):
        self.assertEqual(self.outcomes("arith.FloatPower"),
                         [((("INDEX", "R0"),), "R1"), ((("INDEX", "R0"),), "NONE")])
        self.assertIn("parts[1] = _PyTrace_DoubleBits(r.payload);",
                      self.adapter("arith.FloatPower"))

    def test_names_and_sites_have_c_types(self):
        for row, ctype in (("obj.ValueSetattr", "(PyObject *)(uintptr_t)args[1]"),
                           ("frame.Poll", "(_PyInstr *)(uintptr_t)args[2]")):
            with self.subTest(row=row):
                self.assertIs(self.entries[row].lowering,
                              rop_trace_ops.Lowering.CALL)
                self.assertIn(ctype, self.adapter(row))

    def test_refused_rows_by_class(self):
        # Before these conventions: 53 rows with a parameter of no C type,
        # 12 struct operands, 6 with two payload words, 7 value spans
        def count(text):
            return sum(text in r for r in self.refused)
        self.assertEqual(count("struct"), 0)
        self.assertEqual(count("two payload words"), 0)
        # A span of homes (the retiring leaves, rotate_homes) has no C type
        self.assertEqual(sorted(r.split(":")[0] for r in self.refused if "no C type" in r),
                         ["frame.RotateHomes", "own.RetireFailedCall",
                          "own.RetireSources"])
        self.assertEqual(count("a value span"), 0)

    def test_restartable_extern_aspect_and_layouts(self):
        e = self.entries["obj.ListEnsureRoom"]
        self.assertTrue(e.restartable)
        self.assertIn(rop_trace_ops.Aspect.RESTARTABLE, e.aspects)
        index = rop_trace_ops.field_index(self.program)
        for field_name in (
            "DictIter.dict", "DictIter.pos", "DictIter.len", "DictIter.used",
            "Dict.used", "DictKeys.log2_size", "DictKeys.indices",
            "DictKeyEntry.hash", "DictKeyEntry.key", "DictKeyEntry.value",
            "Set.mask", "Set.table", "Set.used", "Set.fill", "Set.finger",
            "CodeExec.jit_entries", "CodeExec.jit_entry0",
            "CodeExec.jit_fast_entry", "CodeExec.jit_leaf_entry",
            "Type.hash", "Type.as_mapping", "Type.prop_bloom",
            "Type.value_getattro", "Type.value_setattro",
        ):
            self.assertIn(field_name, index)

    def test_static_field_heap_class_and_guard(self):
        HC = rop_trace_ops.HeapClass
        by_name = {f"{lay.name}.{f.name}": rop_trace_ops.field_heap_class(lay, f)
                   for lay, f in rop_trace_ops.fields(self.program)}
        for name in (
            "List.size", "List.items", "List.allocated",
            "Tuple.items",
            "Dict.used", "Dict.keys", "Dict.values", "Dict.watcher_tag",
            "DictKeys.version", "DictKeys.nentries", "DictKeys.indices",
            "DictKeyEntry.hash", "DictKeyEntry.key", "DictKeyEntry.value",
            "UnicodeEntry.key", "UnicodeEntry.value",
            "Set.fill", "Set.used", "Set.mask", "Set.table", "Set.finger",
            "DictIter.dict", "DictIter.used", "DictIter.pos", "DictIter.len",
            "ListIter.seq", "ListIter.index", "TupleIter.seq",
            "Enumerate.index", "RangeIter.start", "RangeIter.len",
        ):
            self.assertEqual(by_name[name], HC.CONTAINERS, name)
        for name in (
            "InlineValues.size", "InlineValues.valid",
            "InlineValues.shape", "InlineValues.values",
            "ManagedDictPointer.dict",
        ):
            self.assertEqual(by_name[name], HC.SHAPES, name)
        for name in (
            "Object.type", "Type.version", "Type.flags", "Type.attr_flags",
            "HeapType.getitem", "HeapType.init",
        ):
            self.assertEqual(by_name[name], HC.PYTHON, name)
        for name in (
            "Tuple.size", "Type.basicsize", "Type.as_mapping",
            "DictKeys.kind", "InlineValues.capacity",
            "Unicode.flags", "Unicode.length", "Unicode.hash",
            "Frame.slots", "Frame.flags", "Thread.eval_breaker",
            "AttrEntry.shape", "CallEntry.binding",
        ):
            self.assertEqual(by_name[name], HC.NONE, name)
        # Unrecognized layout with a mutable field must fail code generation
        fake_lay = rop_model.Layout(
            name="UnclassifiedContainer", parent=None,
            ctype="PyFakeObject", fields=(),
        )
        fake_field = rop_model.LayoutField(
            name="items",
            kind=rop_model.ScalarType(rop_catalog.Scalar.Size),
            mutability=rop_catalog.Mutability.mutable,
            member="items",
        )
        with self.assertRaisesRegex(ValueError, r"heap\(\.\.\.\) annotation"):
            rop_trace_ops.field_heap_class(fake_lay, fake_field)

    def test_size_inline_is_macro_and_len_inlines_five_containers(self):
        self.assertNotIn("val.SizeInline", self.entries)
        self.assertIn("val.SizeInline", self.program.macros)
        len_macro = self.program.macros["builtins.Len"]
        fields_loaded = {
            f"{arg.layout}.{arg.field}"
            for blk in len_macro.graph.blocks
            for stmt in blk.stmts
            if isinstance(stmt, rop_model.Let)
            and isinstance(stmt.value, rop_model.Call)
            and stmt.value.callee == "obj.LoadField"
            for arg in stmt.value.args
            if isinstance(arg, rop_model.FieldRef)
        }
        for expected in ("List.size", "Unicode.length", "Dict.used",
                         "Tuple.size", "Set.used"):
            self.assertIn(expected, fields_loaded)

    def test_iter22a_rop_templates_and_fastpaths(self):
        # ExceptMatch.Match, ExceptGroupMatch.Split, and GetAttr.PointerSlot
        # must all lower to traceable templates (no _PyTRACE_TPL_UNSUPPORTED).
        tpl_path = ROOT / "Python" / "jit" / "generated" / "generated_jit_templates.h"
        tpl_text = tpl_path.read_text(encoding="utf-8")
        # Only the enum definition itself should mention _PyTRACE_TPL_UNSUPPORTED
        # (zero unsupported ops emitted into any arm template).
        self.assertEqual(tpl_text.count("_PyTRACE_TPL_UNSUPPORTED"), 1)
        for arm_name in ("ExceptMatch.Match", "ExceptGroupMatch.Split",
                         "GetAttr.PointerSlot"):
            self.assertIn(arm_name, self.program.arms)
            self.assertIn(f'{{"{arm_name}", 1,', tpl_text)
        # ForIter.Slot loads Type.value_iternext directly (no obj.HasIternextValue).
        foriter_slot = self.program.arms["ForIter.Slot"]
        callees = {
            stmt.value.callee
            for blk in foriter_slot.graph.blocks
            for stmt in blk.stmts
            if isinstance(stmt, rop_model.Let)
            and isinstance(stmt.value, rop_model.Call)
        }
        self.assertNotIn("obj.HasIternextValue", callees)
        # Send.Complete uses own.CloseCompletedReceiver matching ForIter.Complete.
        send_complete = self.program.completions["Send.Complete"]
        send_callees = {
            stmt.value.callee
            for blk in send_complete.graph.blocks
            for stmt in blk.stmts
            if isinstance(stmt, rop_model.Let)
            and isinstance(stmt.value, rop_model.Call)
        }
        self.assertIn("own.CloseCompletedReceiver", send_callees)

    def test_iter24b_super_mem_cast_and_arm_effects(self):
        # All 8 Super* arms generate real method-JIT templates via TAKE_SPAN
        # lowering of own.RetireSources (nblocks > 0), and GetMethod.LazyDict,
        # CellRead.Get, Contains.Set generate traceable templates.
        tpl_path = ROOT / "Python" / "jit" / "generated" / "generated_jit_templates.h"
        tpl_text = tpl_path.read_text(encoding="utf-8")
        for arm_name in (
            "SuperAttr.Generic", "SuperAttr.Builtin",
            "SuperAttrExplicit.Generic", "SuperAttrExplicit.Builtin",
            "SuperMethod.Generic", "SuperMethod.Builtin",
            "SuperMethodExplicit.Generic", "SuperMethodExplicit.Builtin",
        ):
            self.assertIn(arm_name, self.program.arms)
            self.assertRegex(
                tpl_text,
                rf'\{{"{arm_name}", 1, 0, 1, 0, [01], 255, 0, 0, 0, 0, [1-9]',
            )
        for arm_name in ("GetMethod.LazyDict", "CellRead.Get", "Contains.Set"):
            self.assertIn(arm_name, self.program.arms)
            self.assertIn(f'{{"{arm_name}", 1,', tpl_text)

        # mem.* dialect and arith.Cast are wired into syntax/layouts/checker.
        self.assertIn("mem", rop_syntax.DIALECTS)
        self.assertEqual(rop_layouts.CAST, "arith.Cast")
        for op in ("mem.Load8", "mem.Load16", "mem.Load32", "mem.Load64"):
            self.assertIn(op, rop_layouts.MEM_LOADS)
        for op in ("mem.Store8", "mem.Store16", "mem.Store32", "mem.Store64"):
            self.assertIn(op, rop_layouts.MEM_STORES)
        self.assertIn("obj.SetContainsFast", self.program.macros)

        # Generated _PyRop_ArmEffects[] encodes branch polarity and purity.
        meta_text = (ROOT / "Include" / "internal" / "pycore_rop_metadata.h").read_text(
            encoding="utf-8"
        )
        self.assertIn("_PyRop_ArmEffects[ROP_NUM_ARMS]", meta_text)
        self.assertIn("_PyRegCfg_ScanPureCatch", meta_text)
        bif_lines = [
            l for l in meta_text.splitlines()
            if "_PyROP_ARM_EFF_BRANCH_IF_FALSE" in l and "[ROP_HANDLER_" in l
        ]
        self.assertEqual(len(bif_lines), 11)
        for l in bif_lines:
            self.assertNotIn("BRANCH_IF_TRUE", l)
            self.assertNotIn("Observed", l)
            self.assertNotIn("Keep", l)


if __name__ == "__main__":
    unittest.main()
