"""The compact executor shares actual source and owning transport."""

from dataclasses import replace
import io
from pathlib import Path
import unittest
import tempfile
from unittest import mock

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_generator
    import ir_metadata_generator


class CompactDomainSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(test_tools.basepath)
        cls.analysis = analyzer.analyze_files([str(cls.root / "Python/bytecodes.c")])
        cls.formats = ir_generator.compute_formats(cls.analysis)

    def emit(self, name, record, *, compact):
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        kind = ir_generator.CompactEmitter if compact else ir_generator.IREmitter
        emitter = kind(writer, self.analysis, self.formats)
        emitter.handler_format = self.formats[name]
        emitter.allowed_error_checkpoints = None
        ir_generator.generate_handler(name,
            ir_generator.handler_instructions(self.analysis)[name],
            self.formats[name], emitter, writer, record)
        return output.getvalue(), emitter

    def test_reached_transport_and_effect_cuts_in_both_modes(self):
        for record in (False, True):
            with self.subTest(record=record):
                body, _ = self.emit("COMPACT_FOR_LIST_LOCAL", record, compact=True)
                self.assertLess(body.index("_PyValue_MayDealloc"), body.index("PyList_GET_VALUE"))
                self.assertLess(body.index("IR_PUBLISH_TEMP(window[1]"), body.index("window[2] = PyValue_NULL"))
                self.assertLess(body.index("_PyFrame_ReplaceKnownHome"), body.index("PyValue_XCLOSE(ir_old)"))
                self.assertNotIn("IR_MOVE_TO_DST", body)
                window, _ = self.emit("COMPACT_FOR_LIST_WINDOW", record, compact=True)
                self.assertIn("IR_PUBLISH_CANONICAL_TEMP(window[2], next)", window)
                for name in ("COMPACT_METHOD_NO_DICT", "COMPACT_METHOD_WITH_VALUES"):
                    pair, emitter = self.emit(name, record, compact=True)
                    self.assertEqual(pair.count("IR_PUBLISH_CANONICAL_TEMP("), 2)
                    self.assertEqual(len(emitter.reached_acquisitions), 2)
                    self.assertNotIn("IR_CONSUME_INPUT(IR_B", pair)
                argument, _ = self.emit("COMPACT_ARGUMENT", record, compact=True)
                self.assertIn("PyValue_DUP(GETLOCAL(oparg))", argument)
                self.assertIn("IR_PUBLISH_CANONICAL_TEMP", argument)
                append, _ = self.emit("COMPACT_APPEND", record, compact=True)
                self.assertLess(append.index("IR_CONSUME_INPUT"), append.index("_PyList_AppendTakeValue"))
                self.assertNotIn("IR_TAKE(", append)
                self.assertIn("COMPACT_APPEND_ERROR", append)
                back, _ = self.emit("COMPACT_BACKWARD", record, compact=True)
                self.assertIn("compact_empty_poll(tstate)", back)
                self.assertNotIn("check_periodics(tstate)", back)

    def test_optional_source_and_reached_acquisition_negatives(self):
        gen = ir_generator
        inst = self.analysis.instructions["FOR_ITER_LIST"]
        self.assertIsNotNone(gen.for_local_result_source(replace(inst, name="RENAMED"), self.formats[inst.name]))
        source = (self.root / "Python/bytecodes.c").read_text()
        acquisition = "next = PyValue_XDUP(PyList_GET_VALUE(list_o, PyValue_UntagIndex(null_or_index)));"
        self.assertEqual(source.count(acquisition), 1)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "changed.c"
            path.write_text(source.replace(acquisition, "next = PyValue_None;"))
            changed = analyzer.analyze_files([str(path)])
            formats = gen.compute_formats(changed)
            self.assertNotIn("COMPACT_FOR_LIST_LOCAL", formats)
            self.assertNotIn("COMPACT_FOR_LOCAL_PENDING", formats)
            # Reanalysis keeps the ordinary source's liveness information
            # consistent with its changed but valid scalar producer.
            with mock.patch.object(self, "analysis", changed), mock.patch.object(self, "formats", formats):
                self.emit("FOR_ITER_LIST", False, compact=False)
        with mock.patch.object(gen.CompactEmitter, "value_pointer_variant",
                               gen.IREmitter.value_pointer_variant):
            # Skip the reached DUP hook while retaining the canonical source
            # declaration: declaration alone must not authorize fresh output.
            original = gen.IREmitter.value_pointer_variant
            def unreceipted(emitter, *args):
                saved = emitter.canonical_acquisitions
                emitter.canonical_acquisitions = {}
                try:
                    return original(emitter, *args)
                finally:
                    emitter.canonical_acquisitions = saved
            with mock.patch.object(gen.CompactEmitter, "value_pointer_variant", unreceipted):
                with self.assertRaisesRegex(gen.StackError, "reached owner"):
                    self.emit("COMPACT_METHOD_NO_DICT", False, compact=True)

    def test_finite_targets_and_real_selector_emission(self):
        gen = ir_generator
        output = io.StringIO()
        gen.generate_ir_targets([], self.analysis, output)
        table = output.getvalue()
        ids = gen.handler_ids(self.analysis)
        for name, variant in gen.COMPACT_VARIANTS.items():
            expected = ("COMPACT_DOMAIN" if not variant.pending and
                        variant.domain_kind in {"for_local", "for_window", "append"}
                        else variant.base)
            self.assertIn(f"[{ids[name]}] = _TAIL_CALL_{expected},", table)
            self.assertNotIn(f"_TAIL_CALL_{name}(", table)
        output = io.StringIO()
        writer = cwriter.CWriter(output, 0, False)
        ir_metadata_generator.generate_compact_selectors(writer, self.formats)
        self.assertEqual(writer.indents, [0])
        self.assertIn("case COMPACT_APPEND: return LIST_APPEND;", output.getvalue())
        self.assertIn("return _PyIR_CompactOrdinary(handler);", output.getvalue())

    def test_executor_scope_and_ordinary_bodies_remain_separate(self):
        gen = ir_generator
        output = io.StringIO()
        gen.generate_compact_domain(self.analysis, self.formats, output)
        body = output.getvalue()
        self.assertIn("!defined(Py_STATS)", body)
        self.assertIn("frame->owner == FRAME_OWNED_BY_THREAD", body)
        self.assertNotIn("instrumentation_is_current", body)
        self.assertIn("COMPACT_APPEND_ERROR", body)
        executor, adapter = body.split("TARGET(COMPACT_DOMAIN)", 1)
        self.assertNotIn("PROCESS_ERROR_AT", executor)
        self.assertNotIn("DISPATCH_GOTO", executor)
        self.assertEqual(adapter.count("value_operation_refresh("), 1)
        self.assertIn("opcode = _PyIR_CompactOrdinary(IR_HANDLER(ir_word))", adapter)
        admission = (self.root / "Objects/codeobject.c").read_text()
        builder = admission.split("\n_PyCode_BuildSemanticPlan(", 1)[1]
        builder = builder.split("\n/* The normalized words", 1)[0]
        self.assertNotIn("executing = NULL", builder)
        self.assertIn("normal_transfer_proof(&image, plan, NULL, executing)", builder)
        nomination = admission.split("/* Only this refinement excludes", 1)[1]
        nomination = nomination.split("int selected = nominate", 1)[0]
        self.assertIn("CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR", nomination)
        selected = (self.root / "Python/generated_ir_cases.c.h").read_text()
        for name in ("FOR_ITER_LIST", "LOAD_ATTR_METHOD_NO_DICT",
                     "LOAD_ATTR_METHOD_WITH_VALUES", "LOAD_FAST_BORROW",
                     "LIST_APPEND", "JUMP_FORWARD", "JUMP_BACKWARD"):
            marker = f"TARGET({name}) {{"
            retained = marker + selected.split(marker, 1)[1].split("\n        TARGET(", 1)[0]
            current, _ = self.emit(name, False, compact=False)
            tokens = lambda source: [t.text for t in gen.tokenize(source) if t.kind != "COMMENT"]
            self.assertEqual(tokens(current), tokens(retained), name)
