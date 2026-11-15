"""Reached owner and publication receipts for attribute storage roles."""

import io
from pathlib import Path
import re
import tempfile
import unittest
from unittest import mock

from test import test_tools


@unittest.skipIf(test_tools.basepath is None, "needs the source tree")
class AttributeRoleSourceTests(unittest.TestCase):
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

    def test_reached_method_pair_has_two_write_only_publications(self):
        for name, variant in self.gen.ROLE_ATTRIBUTES.items():
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    original, old = self.emit(variant.base, record)
                    body, current = self.emit(name, record)
                    self.assertEqual(old.boxes, current.boxes)
                    self.assertEqual(old.error_checkpoint_sites,
                                     current.error_checkpoint_sites)
                    if not variant.temp_fields or not variant.local_fields:
                        continue
                    self.assertIn("self = PyValue_XDUP(owner);", body)
                    self.assertNotIn("IR_CONSUME_INPUT", body)
                    self.assertNotIn("IR_TAKE(", body)
                    self.assertEqual(body.count("IR_PUBLISH_CANONICAL_TEMP("), 2)
                    self.assertEqual(original.count("IR_STORE_CANONICAL_TEMP("), 2)
                    self.assertLess(body.index("attr = PyValue_DUP("),
                                    body.index("IR_PUBLISH_CANONICAL_TEMP("))
                    self.assertLess(body.index("self = PyValue_XDUP("),
                                    body.index("IR_PUBLISH_CANONICAL_TEMP("))
                    self.assertNotIn("assert(PyValue_IsNull(IR_SLOT(IR_A", body)

    def test_alias_publication_and_field_move_precede_retirement(self):
        for record in (False, True):
            body, emitter = self.emit("LOAD_ATTR_CLASS_CONSUMED", record)
            self.assertEqual(emitter.consumed_takes, {"B"})
            acquire = body.index("attr = IR_CANONICAL_HOME_DUP(")
            take = body.index("_PyFrame_TakeKnownHome(")
            publish = body.index("IR_SLOT(IR_A(ir_word)) = attr;")
            retire = body.index("retire_published_values(")
            self.assertLess(acquire, take)
            self.assertLess(take, publish)
            self.assertLess(publish, retire)
            self.assertEqual(body.count("IR_SLOT(IR_A(ir_word)) = attr;"), 1)
            self.assertNotIn("IR_STORE_DST(", body)
            self.assertNotIn("IR_CONSUME_INPUT", body)
            body, emitter = self.emit("STORE_ATTR_SHAPE_LOCAL_CONSUMED", record)
            self.assertEqual(emitter.consumed_takes, {"B"})
            self.assertLess(body.index("_PyFrame_TakeKnownHome("),
                            body.index("*value_ptr = ir_own_B;"))
            self.assertLess(body.index("*value_ptr = ir_own_B;"),
                            body.index("retire_published_values("))
            self.assertNotIn("_PyValue_MayDealloc(receiver)", body)
            self.assertNotIn("PyValue_XCLOSE(receiver)", body)
            self.assertIn("old_value, PyValue_NULL, PyValue_NULL)", body)
        source = (Path(test_tools.basepath) / "Python/bytecodes.c").read_text()
        start = source.index("inline_ok op(_STORE_ATTR_SHAPE,")
        end = source.index("macro(STORE_ATTR_SHAPE)", start)
        original = source[start:end]
        for statement in ("receiver = PyValue_DUP(PyValue_None);",
                          "opaque(&receiver);"):
            # The existing pending-owner contract already rejects mutation
            # or address escape before its matching retirement.
            changed = original.replace("SYNC_SP();", statement + " SYNC_SP();")
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "bytecodes.c"
                path.write_text(source[:start] + changed + source[end:])
                analysis = self.analyzer.analyze_files([str(path)])
            with mock.patch.object(self, "analysis", analysis):
                for record in (False, True):
                    with self.assertRaisesRegex(SyntaxError, "only a published-retirement|code can run"):
                        self.emit("STORE_ATTR_SHAPE_LOCAL_CONSUMED", record)
        changed = original.replace("IR_RETIRE_PUBLISHED_PAIR(old_value, receiver);",
            "IR_RETIRE_PUBLISHED_PAIR(old_value, receiver); "
            "PyValue other = PyValue_DUP(PyValue_None); "
            "receiver = PyValue_DUP(PyValue_None); "
            "IR_RETIRE_PUBLISHED_PAIR(other, receiver);")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "bytecodes.c"
            path.write_text(source[:start] + changed + source[end:])
            analysis = self.analyzer.analyze_files([str(path)])
        with mock.patch.object(self, "analysis", analysis):
            for record in (False, True):
                body, _ = self.emit("STORE_ATTR_SHAPE_LOCAL_CONSUMED", record)
                # A later native owner with the same C spelling is distinct.
                self.assertIn("_PyValue_MayDealloc(receiver)", body)
                self.assertIn("other, receiver, PyValue_NULL)", body)

    def test_missing_reached_acquisition_cannot_publish_pair(self):
        gen = self.gen
        original = gen.IREmitter.take_view
        def missing(emitter, *args):
            result = original(emitter, *args)
            emitter.reached_acquisitions.clear()
            return result
        for record in (False, True):
            with mock.patch.object(gen.IREmitter, "take_view", missing):
                with self.assertRaisesRegex(gen.StackError, "reached canonical owner"):
                    self.emit("LOAD_ATTR_METHOD_NO_DICT_LOCAL_PAIR", record)
        inst = self.analysis.instructions["STORE_ATTR_SHAPE"]
        producer = next(part for part in inst.parts
                        if isinstance(part, gen.Uop) and not part.is_guard())
        original_body = producer.body.body
        take = next(stmt for stmt in original_body
                    if isinstance(stmt, gen.SimpleStmt)
                    and "TAKE" in gen._statement_text(stmt))
        with mock.patch.object(producer.body, "body",
                               [stmt for stmt in original_body if stmt is not take]):
            self.assertNotIn("STORE_ATTR_SHAPE_LOCAL_CONSUMED",
                             gen.execution_variants(self.analysis))
        # Current tokens cannot certify a source AST changed after analysis.
        inst = self.analysis.instructions["LOAD_ATTR_METHOD_WITH_VALUES"]
        producer = [part for part in inst.parts if isinstance(part, gen.Uop)][-1]
        with mock.patch.object(producer.body, "body", producer.body.body[:-2]):
            self.assertNotIn("LOAD_ATTR_METHOD_WITH_VALUES_LOCAL_PAIR",
                             gen.execution_variants(self.analysis))
        source = (Path(test_tools.basepath) / "Python/bytecodes.c").read_text()
        start = source.index("op(_LOAD_ATTR_METHOD_NO_DICT,")
        end = source.index("macro(LOAD_ATTR_METHOD_NO_DICT)", start)
        original = source[start:end]
        for replacement in (
            re.sub(r"\battr\b", "method_value", original),
            original.replace("self = TAKE(owner);", "self = TAKE(owner); opaque(&attr);"),
            original.replace("self = TAKE(owner);", "self = TAKE(owner); attr = PyValue_None;"),
        ):
            changed = source[:start] + replacement + source[end:]
            with tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "bytecodes.c"
                path.write_text(changed)
                analysis = self.analyzer.analyze_files([str(path)])
            with mock.patch.object(self, "analysis", analysis):
                if "method_value" in replacement:
                    for record in (False, True):
                        body, _ = self.emit("LOAD_ATTR_METHOD_NO_DICT_LOCAL_PAIR", record)
                        self.assertIn("IR_SLOT(IR_A(ir_word)), method_value)", body)
                else:
                    self.assertNotIn("LOAD_ATTR_METHOD_NO_DICT_LOCAL_PAIR",
                                     gen.execution_variants(analysis))

    def test_private_metadata_and_real_selector_emission(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        ids, bases, flags = self.metadata.handler_facts(self.analysis, formats)
        names = tuple(gen.ROLE_PENDING) + tuple(gen.ROLE_ATTRIBUTES)
        self.assertEqual([ids[name] for name in names], list(range(386, 393)))
        for name in names:
            base = gen.ROLE_PENDING.get(name)
            if base is None:
                base = self.analysis.instructions[gen.ROLE_ATTRIBUTES[name].base].family.name
            self.assertEqual(bases[name], base)
            self.assertIn("_PyIR_H_IR_ONLY", flags[name])
            self.assertNotIn("_PyIR_H_PRISTINE", flags[name])
            self.assertIn("_PyIR_EXECUTION_ONLY", gen.handler_effects(
                name, gen.handler_instructions(self.analysis)[name], formats[name], False))
        output = io.StringIO()
        self.metadata.generate_role_selectors(self.writer(output, 0, False), self.analysis)
        self.assertIn("previous == LOAD_ATTR_LOCAL_PAIR_PENDING", output.getvalue())
        self.assertIn("handler == LOAD_ATTR_METHOD_NO_DICT", output.getvalue())
        targets = io.StringIO()
        gen.generate_ir_targets([], self.analysis, targets)
        self.assertIn("[386] = _TAIL_CALL_LOAD_ATTR,", targets.getvalue())
        self.assertIn("[379] = _TAIL_CALL_UNKNOWN_OPCODE,", targets.getvalue())
        self.assertNotIn("_TAIL_CALL_FOR_ITER_LIST_LOCAL", targets.getvalue())
        self.assertNotIn("_TAIL_CALL_LIST_APPEND_TEMP", targets.getvalue())


if __name__ == "__main__":
    unittest.main()
