"""A checked final output binds its recipient without an owned window detour."""

from dataclasses import replace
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
    import ir_generator
    import ir_numbers


class FinalOutputBindingTests(unittest.TestCase):
    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def emit(self, source, name="FOR_ITER_LIST", record=False):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(source)
            analysis = analyzer.analyze_files([str(path)], numbers=ir_numbers.load_table())
        formats = ir_generator.compute_formats(analysis)
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        emitter = ir_generator.IREmitter(writer, analysis, formats)
        instruction = ir_generator.handler_instructions(analysis)[name]
        ir_generator.generate_handler(name, instruction, formats[name], emitter, writer, record)
        return output.getvalue(), emitter

    def test_actual_acquisition_binds_only_the_final_local_arm(self):
        for record in (False, True):
            with self.subTest(record=record):
                body, emitter = self.emit(self.source(), record=record)
                self.assertEqual(emitter.final_output_receipts,
                                 {ir_generator.FINAL_OUTPUT_BINDINGS["_ITER_NEXT_LIST"]})
                direct = body.index("if (IR_IS_LOCAL(IR_A(ir_word))) {", body.index("// _ITER_NEXT_LIST"))
                end = body.index("else {", direct)
                local_arm = body[direct:end]
                self.assertIn("_PyFrame_WriteHome(frame, &window[2], PyValue_NULL);", local_arm)
                self.assertIn("IR_STORE_DST(IR_A(ir_word), next);", local_arm)
                self.assertNotIn("IR_PUBLISH_TEMP(window[2]", local_arm)
                self.assertLess(local_arm.index("_PyFrame_WriteHome("), local_arm.index("IR_STORE_DST("))
                self.assertLess(body.index("PyValue_XDUP(PyList_GET_VALUE("), direct)
                self.assertLess(body.index("IR_PUBLISH_TEMP(window[1]"), direct)
                self.assertIn("if (!IR_IS_LOCAL(IR_A(ir_word))) {", body[end:])
                self.assertIn("IR_MOVE_TO_DST_OR_DISCARD(IR_A(ir_word), window[2]);", body[end:])
                self.assertLess(direct, body.index("finish_displaced_local("))

    def test_placement_requires_the_actual_current_owner_and_unexposed_value(self):
        source = self.source()
        acquisition = "next = PyValue_XDUP(PyList_GET_VALUE(list_o, PyValue_UntagIndex(null_or_index)));"
        for suffix in (" SYNC_SP();", " opaque();", " opaque(&next);",
                       " next = PyValue_None;", " PyValue alias = next;",
                       " if (oparg) {}", " while (0) {}", " for (; 0;) {}"):
            with self.subTest(suffix=suffix):
                body, emitter = self.emit(source.replace(acquisition, acquisition + suffix, 1))
                self.assertFalse(emitter.final_output_receipts)
                self.assertNotIn("IR_STORE_DST(IR_A(ir_word), next);", body)
        for prefix in ("opaque(&next); ", "assert(&next); "):
            with self.subTest(prefix=prefix):
                self.assertFalse(self.emit(source.replace(
                    acquisition, prefix + acquisition, 1))[1].final_output_receipts)
        helper = ir_generator.HELPERS["PyValue_XDUP"]
        self.assertTrue(helper.result_owned)
        self.assertFalse(helper.result_canonical)
        self.assertFalse(helper.result_nonnull)
        with mock.patch.dict(ir_generator.HELPERS, {
                "PyValue_XDUP": replace(helper, result_owned=False)}):
            self.assertFalse(self.emit(source)[1].final_output_receipts)

        with mock.patch.object(ir_generator.IREmitter, "owned_native_result", return_value=None):
            self.assertFalse(self.emit(source)[1].final_output_receipts)
        for trailing in (", PyValue_None", " ? PyValue_None : PyValue_None"):
            with self.subTest(trailing=trailing):
                modified = acquisition[:-1] + trailing + ";"
                self.assertFalse(self.emit(source.replace(acquisition, modified, 1))[1]
                                 .final_output_receipts)
        self.assertFalse(self.emit(source, "INSTRUMENTED_FOR_ITER")[1].final_output_receipts)

    def test_nested_native_dup_remains_an_ordinary_expression(self):
        for record in (False, True):
            with self.subTest(record=record):
                body, emitter = self.emit(self.source(), "UNPACK_SEQUENCE_LIST", record)
                self.assertIn("PyValue_XDUP(items[oparg - 1 - i])", body)
                self.assertFalse(emitter.final_output_receipts)

    def test_declaration_and_native_call_identity_are_checked(self):
        source = self.source()
        binding = ir_generator.FINAL_OUTPUT_BINDINGS["_ITER_NEXT_LIST"]
        for invalid in (replace(binding, output_index=1), replace(binding, edge="COMPLETE"),
                        replace(binding, source_home_policy="KEEP_NULL")):
            with self.subTest(invalid=invalid), mock.patch.dict(
                    ir_generator.FINAL_OUTPUT_BINDINGS, {"_ITER_NEXT_LIST": invalid}):
                with self.assertRaisesRegex(SyntaxError, "BODY outcome"):
                    self.emit(source)
        prefix = "op(_ITER_CHECK_LIST, (iter, null_or_index -- iter, null_or_index)) {"
        for shadow in ('#include "alias.h"\n', '#define PyValue_XDUP replacement\n',
                       "PyValue (*PyValue_XDUP)(PyValueBorrow) = replacement;"):
            with self.subTest(shadow=shadow):
                self.assertFalse(self.emit(source.replace(prefix, prefix + shadow, 1))[1]
                                 .final_output_receipts)
        renamed = source.replace("_ITER_NEXT_LIST", "_RENAMED_FINAL_PRODUCER")
        with mock.patch.dict(ir_generator.FINAL_OUTPUT_BINDINGS,
                             {"_RENAMED_FINAL_PRODUCER": binding}, clear=True):
            self.assertEqual(self.emit(renamed)[1].final_output_receipts, {binding})


if __name__ == "__main__":
    unittest.main()
