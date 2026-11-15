"""Method selection transports an actual owner into the ordinary exact CALL."""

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


class MethodCallSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = Path(__file__).resolve().parents[2]
        cls.body = (cls.source / "Python/bytecodes.c").read_text()
        cls.analysis = analyzer.analyze_files([str(cls.source / "Python/bytecodes.c")])
        cls.formats = ir_generator.compute_formats(cls.analysis)

    def changed(self, old, new):
        self.assertIn(old, self.body)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(self.body.replace(old, new, 1))
            return analyzer.analyze_files([str(path)])

    def ordinary(self, analysis, record):
        gen = ir_generator
        formats = gen.compute_formats(analysis)
        name = gen.METHOD_CONSUMER
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        emitter = gen.IREmitter(writer, analysis, formats)
        emitter.handler_format = formats[name]
        gen.generate_handler(name, gen.handler_instructions(analysis)[name],
                             formats[name], emitter, writer, record, body_only=True)
        return output.getvalue(), emitter

    def compose(self, analysis, record):
        gen = ir_generator
        output = io.StringIO()
        gen.generate_method_call(analysis, gen.compute_formats(analysis),
            {gen.METHOD_PREFIX, gen.METHOD_CONSUMER} if record else set(),
            cwriter.CWriter(output, 0, False), {})
        return output.getvalue()

    def test_current_owner_and_ordinary_body_are_the_only_substitutions(self):
        gen = ir_generator
        self.assertTrue(gen.method_calls(self.analysis))
        for record in (False, True):
            with self.subTest(record=record):
                body = self.compose(self.analysis, record)
                prefix, inner = body.split(
                    "ir_word = FT_ATOMIC_LOAD_UINT64_RELAXED(*next_instr);", 1)
                self.assertEqual(prefix.count("IR_SLOT(IR_A(ir_word)) = PyValue_NULL;"), 1)
                self.assertIn("ir_method_callable = attr;", prefix)
                self.assertIn("IR_PUBLISH_CANONICAL_TEMP(IR_SLOT(IR_A(ir_word) + 1), self);", prefix)
                self.assertNotIn("IR_STORE_CANONICAL_TEMP", prefix)
                self.assertNotIn("DISPATCH();", prefix)
                self.assertLess(prefix.index("frame->owner != FRAME_OWNED_BY_THREAD"),
                                prefix.index("PyValue_DUP("))
                self.assertIn("callable = ir_method_callable;", inner)
                self.assertIn("!PyValue_IsPointerSpace(callable)", inner)
                self.assertNotIn("&window[0]", inner)
                self.assertNotIn("window_base[0] = PyValue_NULL;", inner)
                self.assertIn("_PyFrame_Initialize(tstate, pushed_frame, callable, NULL,", inner)
                ordinary, _ = self.ordinary(self.analysis, record)
                # Compare complete emitted bodies; only the explicit input,
                # its guard address and owner-commit/miss actions may differ.
                lines = [line.strip() for line in inner.strip().splitlines()][:-1]
                lines = [line for line in lines if line !=
                         "IR_PUBLISH_CANONICAL_TEMP(window[0], ir_method_callable);"]
                lines = [line.replace("callable = ir_method_callable;", "callable = window[0];")
                         .replace("PyValue_IsPointerSpace(callable)", "PyValue_IsPointerSpaceAt(&window[0])")
                         .replace("/* The initializer adopted the native callable owner. */",
                                  "window_base[0] = PyValue_NULL;") for line in lines]
                self.assertEqual(lines, [line.strip() for line in ordinary.strip().splitlines()])

    def test_ordinary_marker_lowers_to_the_original_clear(self):
        original = self.changed("IR_CALLABLE_TRANSFERRED(window_base);",
                                "window_base[0] = PyValue_NULL;")
        for record in (False, True):
            with self.subTest(record=record):
                current, current_emitter = self.ordinary(self.analysis, record)
                previous, previous_emitter = self.ordinary(original, record)
                self.assertEqual(current, previous)
                self.assertEqual(ir_generator.handler_receipts(current_emitter),
                                 ir_generator.handler_receipts(previous_emitter))

    def test_source_and_reached_acquisition_are_both_required(self):
        gen = ir_generator
        acquire = "attr = PyValue_DUP(_PyValueGuarded_Load(class_value));"
        for old, new in (
            (acquire, "attr = _PyValueGuarded_Load(class_value);"),
            (acquire, acquire + " attr = PyValue_None;"),
            (acquire, acquire + " PyValue alias = attr; PyValue_CLOSE(alias);"),
            ("self = TAKE(owner);\n            IR_CANONICAL_OUTPUTS(attr, self);",
             "self = owner;\n            IR_CANONICAL_OUTPUTS(attr, self);"),
            ("IR_CALLABLE_TRANSFERRED(window_base);", "window_base[0] = PyValue_NULL;"),
            ("op(_CHECK_PEP_523, (--)) {", "op(_CHECK_PEP_523, (--)) { opaque();"),
        ):
            with self.subTest(new=new):
                changed = self.changed(old, new)
                try:
                    admitted = gen.method_calls(changed)
                except SyntaxError:
                    admitted = False
                self.assertFalse(admitted)
        # The canonical declaration/source query alone cannot mint a current
        # owner if the actual acquisition emitter did not produce its receipt.
        with mock.patch.object(gen.IREmitter, "note_method_acquisition"):
            for record in (False, True):
                with self.subTest(record=record):
                    with self.assertRaisesRegex(gen.StackError, "reached canonical owner"):
                        self.compose(self.analysis, record)
        original = gen.IREmitter.callable_transferred

        def spent(emitter, token, tokens, part, storage, instruction):
            if emitter.call_input is not None:
                storage.inputs[0].owns_value = False
            return original(emitter, token, tokens, part, storage, instruction)

        with mock.patch.object(gen.IREmitter, "callable_transferred", spent):
            for record in (False, True):
                with self.subTest(spent=record):
                    with self.assertRaisesRegex(SyntaxError, "current callable owner"):
                        self.compose(self.analysis, record)

    def test_private_aliases_effects_and_bounded_writer_mapping(self):
        gen = ir_generator
        output = io.StringIO()
        gen.generate_ir_targets([], self.analysis, output)
        self.assertIn("[376] = _TAIL_CALL_LOAD_ATTR,", output.getvalue())
        self.assertIn("[377] = _TAIL_CALL_LOAD_ATTR_METHOD_WITH_VALUES,", output.getvalue())
        self.assertNotIn("_TAIL_CALL_LOAD_ATTR_CALL_PENDING(", output.getvalue())
        self.assertNotIn("_TAIL_CALL_LOAD_FAST_CALL_", output.getvalue())
        for handler in range(370, 375):
            self.assertIn(f"[{handler}] = _TAIL_CALL_UNKNOWN_OPCODE,", output.getvalue())
        self.assertFalse(gen.prepared_calls(self.analysis))
        _, bases, flags = ir_metadata_generator.handler_facts(self.analysis, self.formats)
        with mock.patch.object(gen, "boxing_handlers", return_value=set()):
            contracts = gen.handler_contracts(self.analysis, self.formats)
        header = io.StringIO()
        with mock.patch.object(ir_metadata_generator, "handler_contracts", return_value=contracts):
            ir_metadata_generator.generate_ir_metadata([], self.analysis, header)
        self.assertIn("_PyIR_PreparedCallOrdinaryPrefix(int handler)", header.getvalue())
        self.assertIn("case LOAD_ATTR_METHOD_CALL_PENDING: return LOAD_ATTR_METHOD_WITH_VALUES;",
                      header.getvalue())
        self.assertIn("_PyIR_PreparedCallSelect(int prefix, int consumer)", header.getvalue())
        for name in (*gen.METHOD_ALIASES, gen.METHOD_ACTIVE):
            self.assertEqual(bases[name], "LOAD_ATTR")
            self.assertIn("_PyIR_H_SPECIALIZED", flags[name])
            self.assertIn("_PyIR_EXECUTION_ONLY", contracts[name].effects)
        active = contracts[gen.METHOD_ACTIVE]
        self.assertTrue(self.formats[gen.METHOD_ACTIVE].runs_code)
        self.assertEqual(active.transfer_kind, "_PyIR_TRANSFER_UNKNOWN")
        self.assertFalse(active.ownership_events)
        self.assertFalse(active.error_checkpoints)
        self.assertIsNone(active.normal_storage)
        admission = (self.source / "Objects/codeobject.c").read_text()
        self.assertIn("_PyIR_MethodCallPrefix(IR_HANDLER(words[i]))", admission)
        self.assertNotIn("_PyIR_PreparedCallPrefix(IR_HANDLER(words[i]))", admission)


if __name__ == "__main__":
    unittest.main()
