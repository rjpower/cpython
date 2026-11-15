"""Builder argument spans have no implicit result home."""

from dataclasses import replace
import io
from pathlib import Path
import unittest
from unittest import mock

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_generator
    import ir_numbers


class BuilderResultSourceTests(unittest.TestCase):
    def setUp(self):
        source = Path(__file__).resolve().parents[2] / "Python/bytecodes.c"
        self.analysis = analyzer.analyze_files([str(source)], numbers=ir_numbers.load_table())
        self.formats = ir_generator.compute_formats(self.analysis)

    def emit(self, name, record=False):
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        emitter = ir_generator.IREmitter(writer, self.analysis, self.formats)
        instruction = ir_generator.handler_instructions(self.analysis)[name]
        ir_generator.generate_handler(name, instruction, self.formats[name],
                                      emitter, writer, record)
        return output.getvalue(), emitter

    def test_actual_builders_publish_independent_results(self):
        for name in ("BUILD_LIST", "BUILD_TUPLE"):
            fmt = self.formats[name]
            self.assertTrue(fmt.window)
            self.assertTrue(fmt.independent_result)
            self.assertEqual(ir_generator.handler_output_kind(
                self.analysis.instructions[name], fmt), "_PyIR_OUTPUT_REGISTER_DST")
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    body, emitter = self.emit(name, record)
                    self.assertEqual(len(emitter.final_output_receipts), 1)
                    binding = next(iter(emitter.final_output_receipts))
                    self.assertEqual(binding.source_home_policy, "NO_SOURCE_HOME")
                    self.assertIn("IR_CLEAR_SLOTS(window, oparg);", body)
                    self.assertNotIn("&window[1]", body)
                    self.assertNotIn("IR_PUBLISH_TEMP(window[", body)
                    self.assertNotIn("IR_MOVE_TO_DST", body)
                    self.assertEqual(body.count("IR_STORE_FRESH_DST(IR_A(ir_word),"), 1)
                    self.assertNotIn("IR_STORE_DST(", body)
                    self.assertLess(body.index("IR_CLEAR_SLOTS(window, oparg)"),
                                    body.index("IR_STORE_FRESH_DST(IR_A(ir_word),"))
                    self.assertLess(body.index("IR_STORE_FRESH_DST(IR_A(ir_word),"),
                                    body.index("finish_displaced_local("))
                    self.assertEqual(emitter.ownership_events, [
                        ir_generator.OwnershipEvent("_PyIR_OWNER_NORMAL_CLEAR_INPUTS")])
                    self.assertIsNone(emitter.error_checkpoint_sites.get(0))
        self.assertFalse(self.formats["BUILD_MAP"].independent_result)
        self.assertEqual(ir_generator.handler_output_kind(
            self.analysis.instructions["BUILD_MAP"], self.formats["BUILD_MAP"]),
            "_PyIR_OUTPUT_WINDOW_DST_FIRST")

    def test_independent_geometry_cannot_fall_back_to_staging(self):
        helper = ir_generator.HELPERS["PyValue_FromObjectSteal"]
        with mock.patch.dict(ir_generator.HELPERS, {
                "PyValue_FromObjectSteal": replace(helper, result_owned=False)}):
            for name in ("BUILD_LIST", "BUILD_TUPLE"):
                with self.subTest(name=name), self.assertRaisesRegex(
                        SyntaxError, "final owner receipt"):
                    self.emit(name)
        original_helper = ir_generator.IREmitter.home_helper

        def missing_native_origin(emitter, *args):
            result = original_helper(emitter, *args)
            emitter.steal_success_native = None
            return result

        with mock.patch.object(ir_generator.IREmitter, "home_helper", missing_native_origin):
            for name in ("BUILD_LIST", "BUILD_TUPLE"):
                with self.subTest(name=name), self.assertRaisesRegex(
                        SyntaxError, "final owner receipt"):
                    self.emit(name)
        for name in ("BUILD_LIST", "BUILD_TUPLE"):
            inst = self.analysis.instructions[name]
            part = inst.parts[0]
            original = part.body.body
            part.body.body = original[:-1]
            try:
                with self.subTest(name=name), self.assertRaisesRegex(
                        SyntaxError, "successful steal contract"):
                    self.emit(name)
            finally:
                part.body.body = original


if __name__ == "__main__":
    unittest.main()
