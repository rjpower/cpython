"""Reached storage-role receipts for list iteration and append."""

from dataclasses import replace
import io
from pathlib import Path
import re
import tempfile
import unittest
from unittest import mock

from test import test_tools


@unittest.skipIf(test_tools.basepath is None, "needs the source tree")
class RoleLoweringSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import analyzer
            import ir_generator
            import ir_metadata_generator
            from cwriter import CWriter
        cls.gen = ir_generator
        cls.analyzer = analyzer
        cls.metadata = ir_metadata_generator
        cls.writer = CWriter
        cls.analysis = analyzer.analyze_files([
            str(Path(test_tools.basepath) / "Python/bytecodes.c")])

    def emit(self, name, record):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        output = io.StringIO()
        out = self.writer(output, 0, False)
        emitter = gen.IREmitter(out, self.analysis, formats)
        emitter.handler_format = formats[name]
        gen.generate_handler(name, gen.handler_instructions(self.analysis)[name],
                             formats[name], emitter, out, record)
        return output.getvalue(), emitter

    def test_body_only_local_commit_preserves_completion_and_cursor(self):
        for record in (False, True):
            with self.subTest(record=record):
                ordinary, old = self.emit("FOR_ITER_LIST", record)
                body, current = self.emit(self.gen.ROLE_FOR, record)
                prefix = "IR_PUBLISH_TEMP(window[1], null_or_index);"
                self.assertEqual(ordinary.split(prefix)[0].replace(
                    "TARGET(FOR_ITER_LIST)", "TARGET(FOR_ITER_LIST_LOCAL)"),
                    body.split(prefix)[0])
                self.assertEqual(old.normal_completions, current.normal_completions)
                self.assertEqual(old.error_checkpoint_sites, current.error_checkpoint_sites)
                self.assertEqual(old.boxes, current.boxes)
                self.assertNotIn("IR_PUBLISH_TEMP(window[2], next)", body)
                self.assertNotIn("IR_MOVE_TO_DST", body)
                self.assertNotIn("IR_IS_LOCAL", body)
                self.assertNotIn("_PyValue_Publish(&next)", body)
                acquire = body.index("next = PyValue_XDUP(")
                clear = body.index("window[2] = PyValue_NULL;")
                publish = body.index("_PyFrame_ReplaceKnownHome(")
                self.assertLess(acquire, body.index(prefix))
                self.assertLess(body.index(prefix), clear)
                self.assertLess(clear, publish)
                self.assertLess(publish, body.index("IR_RETIRE_LOCAL(ir_old)"))
                self.assertLess(body.index("_PyEval_CompleteForIter("), acquire)
                self.assertIn("finish_displaced_local(", body)

    def test_consumed_append_preserves_provider_error_and_owner_transfer(self):
        for record in (False, True):
            with self.subTest(record=record):
                ordinary, old = self.emit("LIST_APPEND", record)
                body, current = self.emit(self.gen.ROLE_APPEND, record)
                expected = ordinary.replace("TARGET(LIST_APPEND)", "TARGET(LIST_APPEND_TEMP)")
                expected = expected.replace(
                    "IR_CONSUME_INPUT(IR_B(ir_word), v)",
                    "_PyFrame_TakeKnownHome(frame, &IR_SLOT(IR_B(ir_word)), PyValue_Borrow(v))")
                expected = expected.replace("IR_TAKE(v, ir_own_B)", "ir_own_B")
                self.assertEqual(body, expected)
                self.assertEqual(current.consumed_takes, {"B"})
                self.assertEqual(old.error_checkpoint_sites, current.error_checkpoint_sites)
                self.assertEqual(old.ownership_events, current.ownership_events)
                self.assertEqual(old.boxes, current.boxes)
                self.assertLess(body.index("_PyFrame_TakeKnownHome("),
                                body.index("_PyList_AppendTakeValue("))
                self.assertLess(body.index("_PyList_AppendTakeValue("),
                                body.index("PROCESS_ERROR_AT("))

    def test_changed_or_unreached_acquisition_cannot_authorize_a_store(self):
        gen = self.gen
        inst = self.analysis.instructions["FOR_ITER_LIST"]
        fmt = gen.compute_formats(self.analysis)["FOR_ITER_LIST"]
        parts = [part for part in inst.parts if isinstance(part, gen.Uop)]
        recipe = gen.for_local_result_source(inst, fmt)
        self.assertIsNotNone(recipe)
        # A declaration naming the right result is insufficient: it must
        # identify the actual reached acquisition statement.
        missing = replace(recipe, acquisition=parts[-1].body.body[0])
        for record in (False, True):
            with mock.patch.object(gen, "for_local_result_source", return_value=missing):
                with self.assertRaisesRegex(gen.StackError, "reached owning acquisition"):
                    self.emit(gen.ROLE_FOR, record)
        original = parts[-1].body.body
        for changed in (original[:-2] + original[-1:],
                        original + original[-2:-1],
                        original[-2:] + original[:-2]):
            with mock.patch.object(parts[-1].body, "body", changed):
                self.assertIsNone(gen.for_local_result_source(inst, fmt))
        # A changed bound/completion arm cannot reuse unchanged item source.
        with mock.patch.object(parts[1].body, "body", []):
            self.assertIsNone(gen.for_local_result_source(inst, fmt))
            self.assertNotIn(gen.ROLE_FOR, gen.handler_ids(self.analysis))
            self.assertNotIn(gen.ROLE_PENDING, gen.handler_ids(self.analysis))
            for record in (False, True):
                self.emit("FOR_ITER_LIST", record)
        append = self.analysis.instructions["LIST_APPEND"]
        with mock.patch.object(append.parts[0].body, "body", append.parts[0].body.body[1:]):
            for record in (False, True):
                self.assertNotIn(gen.ROLE_APPEND, gen.handler_ids(self.analysis))
                with self.assertRaisesRegex(SyntaxError, "still live at ERROR_IF"):
                    self.emit("LIST_APPEND", record)
        source = (Path(test_tools.basepath) / "Python/bytecodes.c").read_text()
        begin = source.index("replaced op(_ITER_NEXT_LIST,")
        end = source.index("macro(FOR_ITER_LIST)", begin)
        for result in ("renamed_item", "ir_old"):
            changed = source[:begin] + re.sub(r"\bnext\b", result, source[begin:end]) + source[end:]
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "bytecodes.c"
                path.write_text(changed)
                analysis = self.analyzer.analyze_files([str(path)])
            with mock.patch.object(self, "analysis", analysis):
                if result == "ir_old":
                    self.assertNotIn(gen.ROLE_FOR, gen.handler_ids(analysis))
                    self.assertNotIn(gen.ROLE_PENDING, gen.handler_ids(analysis))
                else:
                    for record in (False, True):
                        body, _ = self.emit(gen.ROLE_FOR, record)
                        self.assertIn("PyValue_Borrow(ir_old), renamed_item);", body)

    def test_private_roles_have_ordinary_metadata_and_bounded_selectors(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        ids, bases, flags = self.metadata.handler_facts(self.analysis, formats)
        for name, base in ((gen.ROLE_PENDING, "FOR_ITER"),
                           (gen.ROLE_FOR, "FOR_ITER"),
                           (gen.ROLE_APPEND, "LIST_APPEND")):
            self.assertEqual(bases[name], base)
            self.assertIn("_PyIR_H_IR_ONLY", flags[name])
            self.assertNotIn("_PyIR_H_PRISTINE", flags[name])
            inst = gen.handler_instructions(self.analysis)[name]
            self.assertIn("_PyIR_EXECUTION_ONLY",
                          gen.handler_effects(name, inst, formats[name], False))
        self.assertEqual((ids[gen.ROLE_PENDING], ids[gen.ROLE_FOR], ids[gen.ROLE_APPEND]),
                         (379, 380, 381))
        self.assertIs(formats[gen.ROLE_PENDING], formats["FOR_ITER"])
        self.assertIs(formats[gen.ROLE_FOR], formats["FOR_ITER_LIST"])
        output = io.StringIO()
        self.metadata.generate_role_selectors(self.writer(output, 0, False), self.analysis)
        self.assertIn("return _PyIR_RoleOrdinary(handler);", output.getvalue())
        targets = io.StringIO()
        gen.generate_ir_targets([], self.analysis, targets)
        self.assertIn("[379] = _TAIL_CALL_FOR_ITER,", targets.getvalue())
        self.assertNotIn("_TAIL_CALL_FOR_ITER_LOCAL_PENDING", targets.getvalue())


if __name__ == "__main__":
    unittest.main()
