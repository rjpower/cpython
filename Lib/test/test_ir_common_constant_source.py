"""Common-table result receipts survive only for the current checked value."""

import io
from dataclasses import replace
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_error_effects
    import ir_generator
    import ir_metadata_generator
    import ir_numbers


class CommonConstantSourceTests(unittest.TestCase):
    producer = "value = _PyInterpreter_CommonConstant(tstate->interp, oparg);"

    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def analyze(self, source, name="LOAD_COMMON_CONSTANT"):
        numbers = ir_numbers.parse_table(ir_numbers.TABLE_PATH.read_text())
        if name != "LOAD_COMMON_CONSTANT":
            numbers.numbers[name] = numbers.numbers.pop("LOAD_COMMON_CONSTANT")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(source)
            analysis = analyzer.analyze_files([str(path)], numbers)
        return analysis

    def emit(self, source, record, *, name="LOAD_COMMON_CONSTANT", handler=None):
        analysis = self.analyze(source, name)
        formats = ir_generator.compute_formats(analysis)
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        emitter = ir_generator.IREmitter(writer, analysis, formats)
        handler = handler or name
        instruction = ir_generator.handler_instructions(analysis)[handler]
        ir_generator.generate_handler(handler, instruction, formats[handler],
                                      emitter, writer, record)
        return output.getvalue(), emitter

    def assert_generic(self, source):
        for record in (False, True):
            with self.subTest(record=record):
                body, _ = self.emit(source, record)
                self.assertNotIn("IR_STORE_CANONICAL_DST(", body)
                self.assertIn("IR_STORE_DST(", body)

    def test_actual_and_renamed_instruction_use_current_result_receipt(self):
        for name in ("LOAD_COMMON_CONSTANT", "RENAMED_COMMON_CONSTANT"):
            source = self.source().replace("LOAD_COMMON_CONSTANT", name)
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    body, emitter = self.emit(source, record, name=name)
                    self.assertIn(self.producer, body)
                    self.assertIn("IR_STORE_CANONICAL_DST(IR_A(ir_word), value)", body)
                    self.assertNotIn("PyValue_DUP(", body)
                    self.assertIsNotNone(emitter.error_source)
                    results = emitter.error_source.value_results
                    self.assertEqual(len(results), 1)
                    result = results[0][1]
                    self.assertTrue(result.result_owned)
                    self.assertTrue(result.result_canonical)
                    self.assertTrue(result.result_nonnull)
                    normal = emitter.error_checkpoint_sites[0]
                    self.assertEqual([action.flags for action in normal.actions
                        if action.kind == "_PyIR_OWNER_STORAGE_RESULT"], [3])
                    self.assertEqual([action.flags for action in normal.actions
                        if action.kind == "_PyIR_OWNER_STORAGE_PUBLISH"], [4])

    def test_missing_or_changed_helper_cannot_certify_publication(self):
        source = self.source()
        with mock.patch.dict(ir_error_effects.HELPERS, clear=False):
            del ir_error_effects.HELPERS["_PyInterpreter_CommonConstant"]
            self.assert_generic(source)
        for replacement in (
                "value = PyValue_DUP(tstate->interp->common_consts[oparg]);",
                "value = opaque_constant(tstate->interp, oparg);",
                "value = _PyInterpreter_CommonConstant(frame, oparg);"):
            with self.subTest(replacement=replacement):
                self.assert_generic(source.replace(self.producer, replacement, 1))

    def test_overwrite_escape_and_shadow_lose_current_result(self):
        source = self.source()
        for replacement in (
                self.producer + " value = opaque_value();",
                self.producer + " mutate(&value);",
                self.producer + " if (oparg) { value = opaque_value(); }",
                "void *_PyInterpreter_CommonConstant; " + self.producer):
            with self.subTest(replacement=replacement):
                self.assert_generic(source.replace(self.producer, replacement, 1))

    def test_temp_refinement_uses_the_same_checked_producer(self):
        for record in (False, True):
            with self.subTest(record=record):
                body, emitter = self.emit(self.source(), record,
                    handler="LOAD_COMMON_CONSTANT_TEMP")
                self.assertIn(self.producer, body)
                self.assertIn("IR_SLOT(IR_A(ir_word)) = value;", body)
                self.assertIn("_PyValue_CheckTemp(", body)
                self.assertNotIn("IR_STORE_DST(", body)
                self.assertNotIn("IR_STORE_TEMP(", body)
                self.assertNotIn("IR_IS_LOCAL(", body)
                self.assertNotIn("PyValue_DUP(", body)
                self.assertTrue(emitter.execution_variant.execution_only)
                self.assertEqual(emitter.error_checkpoint_sites[0].actions,
                    self.emit(self.source(), record)[1].error_checkpoint_sites[0].actions)
                self.assertEqual(ir_generator.canonical_handler(
                    "LOAD_COMMON_CONSTANT_TEMP"), "LOAD_COMMON_CONSTANT")

    def test_temp_refinement_refuses_missing_current_result_authority(self):
        source = self.source()
        helper = ir_error_effects.HELPERS["_PyInterpreter_CommonConstant"]
        for attribute in ("result_owned", "result_canonical"):
            with mock.patch.dict(ir_error_effects.HELPERS,
                    {"_PyInterpreter_CommonConstant": replace(helper, **{attribute: False})}):
                for record in (False, True):
                    with self.subTest(attribute=attribute, record=record):
                        with self.assertRaisesRegex(ir_generator.StackError,
                                "canonical owning-result receipt"):
                            self.emit(source, record, handler="LOAD_COMMON_CONSTANT_TEMP")
        for replacement in (
                "value = opaque_constant(tstate->interp, oparg);",
                self.producer + " value = opaque_value();",
                self.producer + " mutate(&value);",
                "void *_PyInterpreter_CommonConstant; " + self.producer):
            for record in (False, True):
                with self.subTest(replacement=replacement, record=record):
                    with self.assertRaises((SyntaxError, ir_generator.StackError)):
                        self.emit(source.replace(self.producer, replacement, 1), record,
                                  handler="LOAD_COMMON_CONSTANT_TEMP")

    def test_standalone_execution_variant_keeps_ordinary_base_and_shadow(self):
        analysis = self.analyze(self.source())
        formats = ir_generator.compute_formats(analysis)
        name = "LOAD_COMMON_CONSTANT_TEMP"
        _, bases, flags = ir_metadata_generator.handler_facts(analysis, formats)
        self.assertEqual(bases[name], "LOAD_COMMON_CONSTANT")
        self.assertEqual(ir_metadata_generator.shadow_of(name, analysis),
                         "LOAD_COMMON_CONSTANT")
        self.assertIn("_PyIR_H_SPECIALIZED", flags[name])
        self.assertNotIn("_PyIR_H_PRISTINE", flags[name])
        self.assertEqual(formats[name], formats["LOAD_COMMON_CONSTANT"])
        instruction = ir_generator.handler_instructions(analysis)[name]
        self.assertIn("_PyIR_EXECUTION_ONLY",
                      ir_generator.handler_effects(name, instruction, formats[name], False))


if __name__ == "__main__":
    unittest.main()
