"""Native invocation acquires one result and retires its input roles once."""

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


class NativeInvokeSourceTests(unittest.TestCase):
    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def emit(self, source, name="CALL_METHOD_DESCRIPTOR_FAST", record=False):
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

    def test_actual_invoke_and_retirement_have_one_ordered_result(self):
        for name in ("CALL_METHOD_DESCRIPTOR_FAST", "CALL_NO_SELF_METHOD_DESCRIPTOR_FAST"):
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    body, emitter = self.emit(self.source(), name, record)
                    self.assertEqual(emitter.native_invoke_calls, 1)
                    self.assertEqual(emitter.native_invoke_retirements, 1)
                    self.assertIsNone(emitter.native_invoke_current)
                    self.assertEqual(body.count("_PyValue_VectorcallTstate("), 1)
                    self.assertEqual(body.count("IR_PUBLISH_TEMP(window[0], result)"), 1)
                    publish = body.index("IR_PUBLISH_TEMP(window[0], result)")
                    null_error = body.index("PROCESS_ERROR_AT(",
                                            body.index("if (PyValue_IsNull(result))"))
                    old_callable = body.index("PyValue ir_native_callable = window[0]")
                    close_callable = body.index("PyValue_XCLOSE(ir_native_callable)")
                    close_args = body.index("_PyFrame_CloseHomeRange(frame, args, oparg)")
                    take_self = body.index("_PyFrame_TakeHome(frame, &window[1])")
                    periodic = body.index("check_periodics_at_end(")
                    final_move = body.index("IR_MOVE_TO_DST_OR_DISCARD(")
                    self.assertLess(null_error, old_callable)
                    self.assertNotIn("IR_PUBLISH_TEMP(", body[:null_error])
                    self.assertNotIn("_PyFrame_TakeHome(", body[:null_error])
                    self.assertNotIn("_PyFrame_CloseHomeRange(", body[:null_error])
                    self.assertLess(old_callable, publish)
                    self.assertNotIn("_PyFrame_TakeHome(frame, &window[0])", body)
                    self.assertNotIn("window[0] = PyValue_NULL", body[:publish])
                    self.assertLess(publish, close_callable)
                    self.assertLess(close_callable, close_args)
                    self.assertLess(close_args, take_self)
                    self.assertLess(take_self, periodic)
                    self.assertLess(periodic, final_move)
                    self.assertIn("if (call_state & CALL_SELF_PRESENT)", body[close_args:take_self])
                    self.assertNotIn("call_clear_owned_slots(", body)
                    self.assertNotIn("// _POP_TOP", body)
                    self.assertTrue(emitter.call_normal_drained)

    def test_plan_signatures_and_actual_receipts_are_required(self):
        source = self.source()
        invoke = "IR_INVOKE_NATIVE_VALUE(result, callable, self_or_null, args, oparg);"
        retire = "IR_RETIRE_NATIVE_INPUTS(result, callable, self_or_null, args, oparg);"
        for replacement in ("", retire + "\n" + retire,
                            "IR_RETIRE_NATIVE_INPUTS(result, self_or_null, callable, args, oparg);",
                            retire + " opaque(&result);"):
            with self.subTest(replacement=replacement), self.assertRaises(SyntaxError):
                self.emit(source.replace(retire, replacement, 1))
        with self.assertRaises(SyntaxError):
            self.emit(source.replace(invoke, "", 1))
        plan = ir_generator.NATIVE_INVOKE_PLANS["_CALL_METHOD_DESCRIPTOR_FAST"]
        for invalid in (replace(plan, output_index=1), replace(plan, retirement=(2, 0, 1)),
                        replace(plan, provider="different_provider")):
            with self.subTest(invalid=invalid), mock.patch.dict(
                    ir_generator.NATIVE_INVOKE_PLANS, {"_CALL_METHOD_DESCRIPTOR_FAST": invalid}):
                with self.assertRaisesRegex(SyntaxError, "result/input roles"):
                    self.emit(source)
        with mock.patch.object(ir_generator.IREmitter, "invoke_native_value", return_value=True):
            with self.assertRaisesRegex(SyntaxError, "acquired result"):
                self.emit(source)
        with mock.patch.object(ir_generator.IREmitter, "retire_native_inputs", return_value=True):
            with self.assertRaises(SyntaxError):
                self.emit(source)

    def test_native_operations_cannot_be_shadowed_or_implicitly_selected(self):
        source = self.source()
        prefix = "op(_GUARD_CALLABLE_METHOD_DESCRIPTOR_FAST, (callable, self_or_null, args[oparg] -- callable, self_or_null, args[oparg])) {"
        for shadow in ('\n#include "alias.h"\n', '\n#define _PyValue_VectorcallTstate replacement\n',
                       "PyValue (*_PyValue_VectorcallTstate)(void) = replacement;"):
            with self.subTest(shadow=shadow), self.assertRaisesRegex(SyntaxError, "unshadowed"):
                self.emit(source.replace(prefix, prefix + shadow, 1))
        with mock.patch.dict(ir_generator.NATIVE_INVOKE_PLANS, {}, clear=True):
            with self.assertRaisesRegex(SyntaxError, "no declared"):
                self.emit(source)
        renamed = source.replace("_CALL_METHOD_DESCRIPTOR_FAST", "_RENAMED_NATIVE_INVOKE")
        with mock.patch.dict(ir_generator.NATIVE_INVOKE_PLANS,
                             {"_RENAMED_NATIVE_INVOKE":
                              ir_generator.NATIVE_INVOKE_PLANS["_CALL_METHOD_DESCRIPTOR_FAST"]},
                             clear=True):
            self.assertEqual(self.emit(renamed)[1].native_invoke_retirements, 1)


if __name__ == "__main__":
    unittest.main()
