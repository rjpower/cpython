"""Host checks for the complete guarded-summary source contract."""

import io
from pathlib import Path
import tempfile
import unittest

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    from cwriter import CWriter
    import ir_generator
    import ir_metadata_generator

ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / "Python/bytecodes.c"


def analyze_source(source=None):
    if source is None:
        return analyzer.analyze_files([str(SOURCE)])
    with tempfile.TemporaryDirectory(prefix="summary-source-") as directory:
        path = Path(directory) / "bytecodes.c"
        path.write_text(source)
        return analyzer.analyze_files([str(path)])


def emit_summary(analysis, name, record):
    formats = ir_generator.compute_formats(analysis)
    out = io.StringIO()
    writer = CWriter(out, 0, False)
    emitter = ir_generator.IREmitter(writer, analysis, formats)
    emitter.handler_format = formats[name]
    ir_generator.generate_handler(name, ir_generator.handler_instructions(analysis)[name],
                                  formats[name], emitter, writer, record)
    return out.getvalue(), emitter, writer


class CallSummaryGeneratorTests(unittest.TestCase):
    def test_existing_method_canonical_outputs_keep_the_shared_guard(self):
        analysis = analyze_source()
        formats = ir_generator.compute_formats(analysis)
        names = ("LOAD_ATTR_METHOD_LAZY_DICT", "LOAD_ATTR_METHOD_NO_DICT",
                 "LOAD_ATTR_METHOD_WITH_VALUES")
        for name in names:
            with self.subTest(name=name):
                inst = analysis.instructions[name]
                self.assertEqual(ir_generator.canonical_output_sources(inst, formats[name]),
                                 frozenset({"attr", "self"}))
                for record in (False, True):
                    code, _, writer = emit_summary(analysis, name, record)
                    self.assertEqual(writer.indents, [0])
                    self.assertIn("_PyIR_TypeVersionMatches(tp, type_version)", code)
                    self.assertNotIn("IR_CANONICAL_OUTPUTS", code)

        source = SOURCE.read_text()
        old = "EXIT_IF(!_PyIR_TypeVersionMatches(tp, type_version));"
        self.assertIn(old, source)
        changed = source.replace(old, "EXIT_IF(!UNRECOGNIZED_TYPE_GUARD(tp, type_version));", 1)
        with self.assertRaisesRegex(SyntaxError, "canonical outputs contain an unrecognized call"):
            emit_summary(analyze_source(changed), names[0], False)

    def test_all_scalar_forms_and_role_variants(self):
        analysis = analyze_source()
        names = ["CALL_PY_SUMMARY_" + str(i) for i in range(4)]
        names += ["CALL_PY_SUMMARY_SELF_" + str(i) for i in range(3)]
        names += ["CALL_NO_SELF_PY_SUMMARY_" + str(i) for i in range(4)]
        ids = ir_generator.handler_ids(analysis)
        self.assertEqual([ids[name] for name in names], list(range(367, 378)))
        variants = ir_generator.call_role_variants(analysis)
        self.assertFalse(any("SUMMARY_SELF" in name for name in variants))
        for name in names:
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    code, emitter, writer = emit_summary(analysis, name, record)
                    self.assertEqual(writer.indents, [0])
                    self.assertEqual(ir_metadata_generator.shadow_of(name, analysis), "CALL")
                    self.assertIn("int opcode = CALL;", code)
                    self.assertNotIn("_PyOpcode_Deopt[opcode]", code)
                    self.assertNotIn("PyValue owners[", code)
                    self.assertNotIn("value_operation_refresh(", code)
                    if record:
                        self.assertFalse(ir_generator.boxes_into_record(code))
                    expected = "CALL_NO_SELF" if name.startswith("CALL_NO_SELF") else "CALL"
                    self.assertIn("JUMP_TO_PREDICTED(" + expected + ")", code)
                    self.assertEqual([event.kind for event in emitter.ownership_events],
                                     ["_PyIR_OWNER_CALL_DRAIN"])

    def test_source_mutations_refuse_the_complete_recipe(self):
        source = SOURCE.read_text()
        mutations = (
            ("IR_TRY_CALL_SUMMARY(res, 3, 0);", "IR_TRY_CALL_SUMMARY(res, 2, 0);"),
            ("PyValue arg_owner2 = TAKE(arg2);", "PyValue arg_owner2 = arg2;"),
            ("IR_SUMMARY_CLOSE(arg_owner2);", "IR_SUMMARY_CLOSE(arg_owner1);"),
            ("IR_SUMMARY_COMMIT(res);", ""),
            ("IR_SUMMARY_FINISH();", ""),
            ("IR_SUMMARY_HOLE(padding);", ""),
            ("EXIT_IF(oparg != 3);", "EXIT_IF(oparg != 2);"),
        )
        for old, new in mutations:
            with self.subTest(mutation=old):
                self.assertIn(old, source)
                changed = source.replace(old, new, 1)
                with self.assertRaisesRegex(SyntaxError, "summary needs"):
                    emit_summary(analyze_source(changed), "CALL_PY_SUMMARY_3", False)

    def test_generic_primitive_semantics_are_required(self):
        source = SOURCE.read_text()
        old = "IR_WRITE_OUTPUT(res, 0, value_load_global(GLOBALS(), BUILTINS(), name));"
        self.assertIn(old, source)
        changed = source.replace(old, "IR_WRITE_OUTPUT(res, 0, PyValue_None);", 1)
        with self.assertRaisesRegex(SyntaxError, "summary generic primitive source changed"):
            emit_summary(analyze_source(changed), "CALL_PY_SUMMARY_0", False)

    def test_short_circuit_source_semantics_are_required(self):
        source = SOURCE.read_text()
        for name in ("JUMP_IF_FALSE_OR_POP", "JUMP_IF_TRUE_OR_POP"):
            with self.subTest(name=name):
                start = source.index("inst(" + name + ",")
                end = source.index("\n        }", start)
                body = source[start:end]
                self.assertIn("JUMPTO(oparg)", body)
                changed = source[:start] + body.replace("JUMPTO(oparg)", "JUMPTO(oparg + 1)", 1) + source[end:]
                with self.assertRaisesRegex(SyntaxError, "summary generic primitive source changed"):
                    emit_summary(analyze_source(changed), "CALL_PY_SUMMARY_0", False)

    def test_generic_primitive_composition_is_required(self):
        source = SOURCE.read_text()
        old = "_SPECIALIZE_LOAD_GLOBAL +"
        self.assertIn(old, source)
        changed = source.replace(old, old + " _CHECK_PEP_523 +", 1)
        with self.assertRaisesRegex(SyntaxError, "summary generic primitive composition changed"):
            emit_summary(analyze_source(changed), "CALL_PY_SUMMARY_0", False)

    def test_scalar_owners_are_captured_before_any_close(self):
        code, _, _ = emit_summary(analyze_source(), "CALL_PY_SUMMARY_SELF_2", False)
        first_close = code.index("summary_close(")
        for home in range(4):
            self.assertLess(code.index(f"window[{home}] = PyValue_NULL;"), first_close)
        self.assertLess(code.index("IR_PUBLISH_TEMP(window[0], res);"), first_close)
        self.assertNotIn("call_summary_path", code[first_close:])
        self.assertNotIn("call_summary_try", code[first_close:])


if __name__ == "__main__":
    unittest.main()
