"""The native envelope shares parsed lowering and closes both error routes."""

import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_generator


class NativeCalloutSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def analyze(self, source):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(source)
            analysis = analyzer.analyze_files([str(path)])
        return analysis, ir_generator.compute_formats(analysis)

    def test_normal_and_abrupt_contract_requires_the_complete_source(self):
        analysis, formats = self.analyze(self.source)
        self.assertTrue(ir_generator.native_append_contract(analysis, formats))
        mutations = (
            ("callable = result;", "callable = temp;"),
            ("PyValue_CLOSE(temp);", "PyValue_CLOSE(temp); PyValue_CLOSE(temp);"),
            ("IR_CLOSE_INPUTS(args);", "(void)args;"),
            ("ERROR_NO_POP();\n            }\n            PyValue temp = callable;",
             "(void)result;\n            }\n            PyValue temp = callable;"),
            ("int err = check_periodics_at_end(tstate, frame);", "int err = 0;"),
            ("PyValue item = TAKE(v);", "PyValue item = PyValue_DUP(v);"),
            ("ERROR_IF(err < 0);\n        }\n\n        inline_ok inst(SET_ADD",
             "(void)err;\n        }\n\n        inline_ok inst(SET_ADD"),
        )
        for old, new in mutations:
            with self.subTest(new=new):
                self.assertIn(old, self.source)
                altered, altered_formats = self.analyze(self.source.replace(old, new))
                self.assertFalse(ir_generator.native_append_contract(altered, altered_formats))

    def test_shared_lowering_publishes_retires_polls_then_takes(self):
        analysis, formats = self.analyze(self.source)
        out = io.StringIO()
        ir_generator.generate_native_append(analysis, formats, cwriter.CWriter(out, 0, False))
        body = out.getvalue()
        operations = ("_PyValue_VectorcallTstate(", "IR_PUBLISH_TEMP(window[0], callable)",
                      "PyValue_CLOSE(temp)", "_PyFrame_CloseHomeRange(frame, args, oparg)",
                      "PyValue_XCLOSE(value)", "check_periodics_at_end(tstate, frame)",
                      "call_transaction_refresh(tstate, frame, this_instr)",
                      "native_append_ready(tstate, frame, this_instr, next_instr, native_list_home)",
                      "IR_CONSUME_INPUT(IR_B(ir_word), v)", "_PyList_AppendTakeValue(")
        positions = [body.index(operation) for operation in operations]
        self.assertEqual(positions, sorted(positions))
        self.assertNotIn("PROCESS_ERROR_AT", body)
        self.assertNotIn("DISPATCH()", body)
        self.assertNotIn("call_transaction_run_vector", body)
        self.assertEqual(body.count("_PyValue_VectorcallTstate("), 1)
        self.assertIn("CALL_TRANSACTION_VECTOR, native_holes)", body)
        self.assertIn("frame->instr_ptr + 1, NATIVE_EDGE_ERROR", body)

    def test_retained_list_requires_the_checked_owning_publication(self):
        analysis, formats = self.analyze(self.source)
        self.assertTrue(ir_generator.retained_list_publication(
            analysis.instructions["BUILD_LIST"], formats["BUILD_LIST"]))
        for replacement in ("list = PyValue_FromObjectBorrow(list_o);", "(void)list_o;"):
            changed = self.source.replace("list = PyValue_FromObjectSteal(list_o);", replacement)
            analysis, formats = self.analyze(changed)
            self.assertFalse(ir_generator.retained_list_publication(
                analysis.instructions["BUILD_LIST"], formats["BUILD_LIST"]))

    def test_for_prefix_requires_every_native_and_generator_sibling(self):
        analysis, formats = self.analyze(self.source)
        self.assertTrue(ir_generator.retained_for_prefix(analysis, formats))
        mutations = (
            ("next = PyValue_XDUP(PyList_GET_VALUE(list_o, PyValue_UntagIndex(null_or_index)));",
             "slots[0] = PyValue_NULL; next = PyValue_None;"),
            ("IR_ENTER_GENERATOR(gen, _PY_IR_FOR_ITER);", "IR_ENTER_GENERATOR(gen, _PY_IR_SEND);"),
            ("next = item;\n        }\n\n        macro(FOR_ITER)",
             "frame->return_slot = 0; next = item;\n        }\n\n        macro(FOR_ITER)"),
        )
        for old, new in mutations:
            with self.subTest(new=new):
                self.assertIn(old, self.source)
                analysis, formats = self.analyze(self.source.replace(old, new))
                self.assertFalse(ir_generator.retained_for_prefix(analysis, formats))
        analysis, formats = self.analyze(self.source)
        analysis.families["FOR_ITER"].members.pop()
        self.assertFalse(ir_generator.retained_for_prefix(analysis, formats))

    def test_nonzero_error_checkpoint_cannot_be_discarded(self):
        analysis, formats = self.analyze(self.source)
        out = cwriter.CWriter(io.StringIO(), 0, False)
        with patch.object(ir_generator.IREmitter, "record_error_checkpoint", return_value=1):
            with self.assertRaisesRegex(SyntaxError, "complete phase0 error route"):
                ir_generator.generate_native_append(analysis, formats, out)

    def test_both_self_forms_use_one_cached_home_entry(self):
        analysis, formats = self.analyze(self.source)
        handlers = ir_generator.handler_instructions(analysis)
        names = [name for name in handlers
                 if ir_generator.canonical_handler(name) == "CALL_METHOD_DESCRIPTOR_FAST"]
        self.assertEqual(len(names), 2)
        for name in names:
            with self.subTest(name=name):
                out = io.StringIO()
                writer = cwriter.CWriter(out, 0, False)
                emitter = ir_generator.IREmitter(writer, analysis, formats)
                ir_generator.generate_handler(name, handlers[name], formats[name], emitter, writer, False)
                body = out.getvalue()
                self.assertEqual(body.count("native_value_append("), 1)
                # Shared feedback entry0 contains only a header. The payload
                # read must remain behind this short-circuit in both forms.
                self.assertEqual(body.count("native_fb->binding_flags"), 1)
                self.assertIn("if (IR_D(ir_word) != 0 && "
                              "native_fb->binding_flags == "
                              "_Py_CALL_BIND_NATIVE_APPEND) {",
                              " ".join(body.split()))
                self.assertIn("native_fb->binding.native_append.list_home", body)
                self.assertIn("PROCESS_ERROR_AT(RAISE, 0, next_instr - 1)", body)
                self.assertIn("call_transaction_run_vector", body)


if __name__ == "__main__":
    unittest.main()
