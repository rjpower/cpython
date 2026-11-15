"""Common-table result receipts survive only for the current checked value."""

import io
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
    import ir_numbers


class CommonConstantSourceTests(unittest.TestCase):
    producer = "value = _PyInterpreter_CommonConstant(tstate->interp, oparg);"

    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def emit(self, source, record, *, name="LOAD_COMMON_CONSTANT"):
        numbers = ir_numbers.parse_table(ir_numbers.TABLE_PATH.read_text())
        if name != "LOAD_COMMON_CONSTANT":
            numbers.numbers[name] = numbers.numbers.pop("LOAD_COMMON_CONSTANT")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(source)
            analysis = analyzer.analyze_files([str(path)], numbers)
        formats = ir_generator.compute_formats(analysis)
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        emitter = ir_generator.IREmitter(writer, analysis, formats)
        ir_generator.generate_handler(name, analysis.instructions[name], formats[name],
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


if __name__ == "__main__":
    unittest.main()
