"""Normal result receipts must follow the complete reached producer."""

from dataclasses import replace
import io
from pathlib import Path
import unittest
from unittest import mock

from test import test_tools


@unittest.skipIf(test_tools.basepath is None, "needs the source tree")
class NormalResultSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        test_tools.skip_if_missing("cases_generator")
        with test_tools.imports_under_tool("cases_generator"):
            import analyzer
            import ir_generator
            import ir_metadata_generator
            from cwriter import CWriter
        cls.gen = ir_generator
        cls.metadata = ir_metadata_generator
        cls.writer = CWriter
        cls.analysis = analyzer.analyze_files([
            str(Path(test_tools.basepath) / "Python/bytecodes.c")])
        cls.formats = ir_generator.compute_formats(cls.analysis)

    names = ("LOAD_GLOBAL", "LOAD_GLOBAL_MODULE", "LOAD_GLOBAL_BUILTIN")

    def emit(self, name, record):
        gen = self.gen
        output = io.StringIO()
        out = self.writer(output, 0, False)
        emitter = gen.IREmitter(out, self.analysis, self.formats)
        emitter.handler_format = self.formats[name]
        gen.generate_handler(name, self.analysis.instructions[name],
                             self.formats[name], emitter, out, record)
        return output.getvalue(), emitter

    def test_complete_producers_keep_runtime_bodies_and_ignore_instruction_name(self):
        gen = self.gen
        event = [gen.OwnershipEvent("_PyIR_OWNER_NORMAL_RESULT")]
        for name in self.names:
            inst = self.analysis.instructions[name]
            self.assertIsNotNone(gen.normal_result_source(inst, self.formats[name]))
            self.assertIsNotNone(gen.normal_result_source(
                replace(inst, name="renamed_instruction"), self.formats[name]))
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    body, emitter = self.emit(name, record)
                    self.assertEqual(emitter.ownership_events, event)
                    with mock.patch.object(gen, "normal_result_source", return_value=None):
                        old_body, old = self.emit(name, record)
                    self.assertEqual(body, old_body)
                    self.assertNotEqual(old.ownership_events, event)

    def test_modified_source_loses_the_optional_receipt(self):
        gen = self.gen
        for name in self.names:
            inst = self.analysis.instructions[name]
            source = gen.normal_result_source(inst, self.formats[name])
            part = source.producer
            text = " ".join(token.text for token in part.body.tokens())
            changes = (("IR_FINISH_VALUE_OPERATION ( ) ;", ""),
                       ("ERROR_IF ( PyValue_IsNull ( res [ 0 ] ) ) ;", ""),
                       ("value_load_global", "unknown_provider")) if source.array else (
                       ("PyValue_XDUP", "PyValue_Borrow"),
                       ("DEOPT_IF ( PyValue_IsNull ( found ) ) ;", ""),
                       ("index >=", "index >"),
                       ("entries [ index ]", "entries [ 0 ]"))
            for before, after in changes:
                with self.subTest(name=name, before=before):
                    self.assertIn(before, text)
                    changed = gen.Parser(text.replace(before, after), "<mutation>").block()
                    with mock.patch.object(part, "body", changed):
                        self.assertIsNone(gen.normal_result_source(inst, self.formats[name]))
            for extra in ("res = PyValue_NULL;", "opaque(&res);", "PyValue_XDUP(found);"):
                with self.subTest(name=name, extra=extra):
                    changed = gen.Parser(text[:-1] + extra + "}", "<mutation>").block()
                    with mock.patch.object(part, "body", changed):
                        self.assertIsNone(gen.normal_result_source(inst, self.formats[name]))

    def test_reached_publication_is_required_and_family_coverage_intersects(self):
        gen = self.gen
        original = gen.IREmitter.write_output_home

        def unpublished(emitter, *args):
            result = original(emitter, *args)
            emitter.normal_result_written = False
            return result

        for record in (False, True):
            with mock.patch.object(gen.IREmitter, "write_output_home", unpublished):
                _, emitter = self.emit("LOAD_GLOBAL", record)
            self.assertNotIn(gen.OwnershipEvent("_PyIR_OWNER_NORMAL_RESULT"),
                             emitter.ownership_events)
            store = gen.IRStack.store

            def unrecorded(stack, *args, **kwargs):
                result = store(stack, *args, **kwargs)
                stack.normal_result_stores.clear()
                return result

            with mock.patch.object(gen.IRStack, "store", unrecorded):
                _, emitter = self.emit("LOAD_GLOBAL_MODULE", record)
            self.assertNotIn(gen.OwnershipEvent("_PyIR_OWNER_NORMAL_RESULT"),
                             emitter.ownership_events)
        source_query = gen.normal_result_source

        def missing(inst, fmt):
            if inst is self.analysis.instructions["LOAD_GLOBAL_MODULE"]:
                return None
            return source_query(inst, fmt)

        with mock.patch.object(gen, "normal_result_source", missing):
            rows = gen.handler_contracts(self.analysis, self.formats)
        for name in self.names:
            self.assertNotIn(gen.OwnershipEvent("_PyIR_OWNER_NORMAL_RESULT"),
                             rows[name].ownership_events)

    def test_full_metadata_adds_only_normal_result_authority(self):
        gen = self.gen
        rows = gen.handler_contracts(self.analysis, self.formats)
        with mock.patch.object(gen, "normal_result_source", return_value=None):
            old = gen.handler_contracts(self.analysis, self.formats)
        changed = {name for name in rows if rows[name] != old[name]}
        self.assertEqual(changed, set(self.names))
        for name in self.names:
            self.assertEqual(replace(rows[name],
                ownership_events=old[name].ownership_events), old[name])
            self.assertEqual(rows[name].transfer_kind, "_PyIR_TRANSFER_UNKNOWN")
            self.assertEqual(rows[name].error_routes, ())
            self.assertEqual(rows[name].error_checkpoints, ())
            self.assertIsNone(rows[name].normal_storage)
        output = io.StringIO()
        self.metadata.generate_ir_metadata([], self.analysis, output)
        self.assertIn("_PyIR_OWNER_NORMAL_RESULT", output.getvalue())
        self.assertEqual(rows["CALL_AWAIT_EXACT_ARGS"].ownership_events, ())
        self.assertEqual(rows["CALL"].ownership_events,
                         (gen.OwnershipEvent("_PyIR_OWNER_CALL_DRAIN"),))
        root = Path(test_tools.basepath)
        source = (root / "Objects/codeobject.c").read_text()
        arm = source.split("case _PyIR_OWNER_NORMAL_RESULT:", 1)[1].split("case ", 1)[0]
        self.assertLess(arm.index("SEM_MAY_OWNER"), arm.index("semantic_leaf_step("))
        self.assertLess(arm.index("semantic_leaf_step("), arm.index("semantic_set_facts("))
        self.assertIn("home >= nl && home != IR_NO_DST", arm)
        # Global labels use a fresh emitter without emit_handler's setup.
        output = io.StringIO()
        writer = self.writer(output, 0, False)
        emitter = gen.IREmitter(writer, self.analysis, self.formats)
        gen.generate_ir_labels(self.analysis, emitter)
        self.assertIn("LABEL(error)", output.getvalue())
        self.assertIsNone(emitter.normal_result_source)
