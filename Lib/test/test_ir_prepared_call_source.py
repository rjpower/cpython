"""Prepared execution composes the reached local snapshot and ordinary CALL."""

from pathlib import Path
from dataclasses import replace
import io
import tempfile
import unittest
from unittest import mock

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_generator
    import ir_metadata_generator


class PreparedCallSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.analysis = analyzer.analyze_files([
            str(Path(__file__).resolve().parents[2] / "Python/bytecodes.c")])
        cls.formats = ir_generator.compute_formats(cls.analysis)

    def emit(self, analysis, name, record, *, prefix=False, body_only=False):
        formats = ir_generator.compute_formats(analysis)
        instruction = ir_generator.handler_instructions(analysis)[name]
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        emitter = ir_generator.IREmitter(writer, analysis, formats)
        emitter.handler_format = formats[name]
        emitter.allowed_error_checkpoints = None
        ir_generator.generate_handler(name, instruction, formats[name], emitter,
                                      writer, record, body_only=body_only,
                                      prepared_prefix=prefix)
        return output.getvalue(), emitter

    def test_each_span_reuses_the_complete_ordinary_call_body(self):
        gen = ir_generator
        for name, span in gen.prepared_calls(self.analysis).items():
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    ordinary, emitter = self.emit(
                        self.analysis, span.consumer, record, body_only=True)
                    output = io.StringIO()
                    writer = cwriter.CWriter(output, 0, False)
                    checkpoints = {span.consumer: tuple(
                        cp for cp in emitter.error_checkpoint_sites.values() if cp.id)}
                    gen.generate_prepared_call(name, span, self.analysis, self.formats,
                        {span.consumer} if record else set(), writer, checkpoints)
                    body = output.getvalue()
                    prefix, inner = body.split(
                        "ir_word = FT_ATOMIC_LOAD_UINT64_RELAXED(*next_instr);", 1)
                    self.assertIn("IR_PUBLISH_CANONICAL_TEMP(IR_SLOT(IR_A(ir_word)), value);", prefix)
                    self.assertNotIn("IR_STORE_CANONICAL_DST", prefix)
                    self.assertNotIn("PyValue ir_displaced", prefix)
                    self.assertNotIn("DISPATCH();", prefix)
                    # Ignore only the extra lexical envelope's indentation.
                    self.assertEqual([line.strip() for line in inner.strip().splitlines()][:-1],
                                     [line.strip() for line in ordinary.strip().splitlines()])
                    self.assertLess(inner.index("frame->instr_ptr = next_instr;"),
                                    inner.index("call_transaction_begin("))

    def test_snapshot_receipt_survives_result_rename_but_not_source_changes(self):
        body = "assert(!PyValue_IsNull(GETLOCAL(oparg))); result = PyValue_DUP(GETLOCAL(oparg));"
        variants = [(body, True)]
        for replacement in (
                "result = GETLOCAL(oparg);",
                "result = PyValue_XDUP(GETLOCAL(oparg));",
                "result = PyValue_DUP(GETLOCAL(oparg)); result = PyValue_None;",
                "result = PyValue_DUP(GETLOCAL(oparg)); opaque(&result);",
                "PyValue_DUP local; result = PyValue_DUP(GETLOCAL(oparg));"):
            variants.append((body.replace("result = PyValue_DUP(GETLOCAL(oparg));", replacement), False))
        for changed, positive in variants:
            with self.subTest(body=changed):
                with tempfile.TemporaryDirectory() as directory:
                    path = Path(directory) / "source.c"
                    path.write_text("// BEGIN BYTECODES //\npure inst(LOAD_FAST_BORROW, "
                                    f"(-- result)) {{ {changed} }}\n// END BYTECODES //\n")
                    analysis = analyzer.analyze_files([str(path)])
                if positive:
                    for record in (False, True):
                        text, _ = self.emit(analysis, "LOAD_FAST_BORROW", record, prefix=True)
                        self.assertIn("IR_PUBLISH_CANONICAL_TEMP(IR_SLOT(IR_A(ir_word)), result);", text)
                else:
                    for record in (False, True):
                        with self.assertRaises(SyntaxError):
                            self.emit(analysis, "LOAD_FAST_BORROW", record, prefix=True)

    def test_final_publication_requires_the_actual_current_owner(self):
        original = ir_generator.IRStack.store

        def without_owner(stack, writer, value, offset, canonical_result=None):
            value.owns_value = False
            return original(stack, writer, value, offset, canonical_result)

        for record in (False, True):
            with self.subTest(record=record), mock.patch.object(
                    ir_generator.IRStack, "store", without_owner):
                with self.assertRaisesRegex(ir_generator.StackError, "final canonical owner"):
                    self.emit(self.analysis, "LOAD_FAST_BORROW", record, prefix=True)

    def test_private_domain_and_pending_alias_do_not_claim_a_combined_graph(self):
        gen = ir_generator
        output = io.StringIO()
        gen.generate_ir_targets([], self.analysis, output)
        targets = output.getvalue()
        self.assertIn("[370] = _TAIL_CALL_LOAD_FAST_BORROW,", targets)
        self.assertNotIn("_TAIL_CALL_LOAD_FAST_CALL_PENDING(", targets)
        ids, bases, flags = ir_metadata_generator.handler_facts(self.analysis, self.formats)
        # The body-emission test above checks actual CALL receipts. Here an
        # empty census isolates the public metadata domain from emission cost.
        with mock.patch.object(gen, "boxing_handlers", return_value=set()):
            contracts = gen.handler_contracts(self.analysis, self.formats)
        header = io.StringIO()
        with mock.patch.object(ir_metadata_generator, "handler_contracts", return_value=contracts):
            ir_metadata_generator.generate_ir_metadata([], self.analysis, header)
        for selector in ("Extent", "Head", "Prefix", "Window"):
            self.assertIn(f"_PyIR_PreparedCall{selector}(int ", header.getvalue())
        for name in gen.prepared_handlers(self.analysis):
            self.assertEqual(bases[name], "LOAD_FAST_BORROW")
            self.assertIn("_PyIR_H_SPECIALIZED", flags[name])
            self.assertNotIn("_PyIR_H_PRISTINE", flags[name])
            self.assertIn("_PyIR_EXECUTION_ONLY", contracts[name].effects)
            self.assertEqual(ids[name], gen.handler_ids(self.analysis)[name])
            if name != gen.PREPARED_PENDING:
                self.assertTrue(self.formats[name].runs_code)
                self.assertEqual(self.formats[name], replace(
                    self.formats[gen.PREPARED_PREFIX], runs_code=True))
                self.assertEqual(contracts[name].transfer_kind, "_PyIR_TRANSFER_UNKNOWN")
                self.assertFalse(contracts[name].ownership_events)
                self.assertFalse(contracts[name].error_checkpoints)
                self.assertIsNone(contracts[name].normal_storage)
            else:
                self.assertIs(self.formats[name], self.formats[gen.PREPARED_PREFIX])
                self.assertFalse(self.formats[name].runs_code)
