"""Sequence step proofs preserve canonical values through final publication."""

from dataclasses import replace
import io
from pathlib import Path
import tempfile
import unittest

from test import test_generated_cases as cases


ir_generator = cases.ir_generator
SOURCE = Path(__file__).resolve().parents[2] / "Python" / "bytecodes.c"


class CanonicalIterationCodegenTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with cases.handle_stderr():
            cls.analysis = cases.analyzer.analyze_files([str(SOURCE)])
        cls.formats = ir_generator.compute_formats(cls.analysis)
        output = io.StringIO()
        ir_generator.generate_ir([str(SOURCE)], cls.analysis, output, False)
        cls.output = output.getvalue()

    def handler(self, name):
        start = self.output.index(f"TARGET({name}) {{")
        end = self.output.find("TARGET(", start + 1)
        return self.output[start:end]

    def test_real_sequence_steps_publish_to_actual_recipient(self):
        for name in ("FOR_ITER_LIST", "FOR_ITER_TUPLE"):
            with self.subTest(name=name):
                handler = self.handler(name)
                cursor = handler.index(
                    "IR_PUBLISH_CANONICAL_TEMP(window[1], null_or_index);")
                recipient = handler.index("IR_STORE_CANONICAL_DST(IR_A(ir_word), next);")
                self.assertLess(handler.index("next = PyValue_XDUP("), cursor)
                self.assertLess(cursor, recipient)
                self.assertIn("&IR_SLOT(IR_A(ir_word)) == &window[2]", handler)
                self.assertEqual(handler.count("IR_STORE_CANONICAL_DST("), 1)
                self.assertNotIn("IR_PUBLISH_TEMP(", handler)
                self.assertNotIn("IR_PUBLISH_CANONICAL_TEMP(window[2]", handler)
                self.assertNotIn("IR_MOVE_TO_DST", handler)
                self.assertLess(handler.index("_PyEval_CompleteStep("),
                                handler.index("next = PyValue_XDUP("))
                self.assertLess(recipient, handler.index("finish_displaced_local("))

    def test_other_iteration_routes_keep_normal_publication(self):
        for name in ("FOR_ITER", "FOR_ITER_RANGE", "FOR_ITER_VIRTUAL",
                     "INSTRUMENTED_FOR_ITER"):
            with self.subTest(name=name):
                handler = self.handler(name)
                self.assertNotIn("IR_STORE_CANONICAL_DST(", handler)
                self.assertNotIn("IR_PUBLISH_CANONICAL_TEMP(", handler)

    def test_proof_is_independent_of_handler_name(self):
        for name in ("FOR_ITER_LIST", "FOR_ITER_TUPLE"):
            inst = replace(self.analysis.instructions[name], name="UNRELATED_NAME")
            self.assertEqual(
                ir_generator.canonical_iteration_outputs(inst, self.formats[name]),
                frozenset({"null_or_index", "next"}))

    def test_changed_geometry_keeps_normal_publication(self):
        for name in ("FOR_ITER_LIST", "FOR_ITER_TUPLE"):
            inst = self.analysis.instructions[name]
            fmt = self.formats[name]
            changed = (
                replace(fmt, window=False), replace(fmt, dst_offset=1),
                replace(fmt, n_inputs=1), replace(fmt, borrow_mask=1),
                replace(fmt, roles=list(reversed(fmt.roles))),
                replace(fmt, fb_layout="_PyFbAttr"), replace(fmt, forward=False),
            )
            for wrong in changed:
                with self.subTest(name=name, wrong=wrong):
                    self.assertFalse(ir_generator.canonical_iteration_outputs(inst, wrong))
            parts = [ir_generator.Skip(2), *inst.parts[1:]]
            self.assertFalse(ir_generator.canonical_iteration_outputs(
                replace(inst, parts=parts), fmt))

    def test_changed_source_chain_keeps_normal_publication(self):
        source = SOURCE.read_text()
        mutations = (
            ("EXIT_IF(Py_TYPE(iter_o) != &PyList_Type);",
             "EXIT_IF(Py_TYPE(iter_o) == &PyList_Type);", "FOR_ITER_LIST"),
            ("next = PyValue_XDUP(PyTuple_GET_VALUE(tuple_o, i));",
             "next = unknown(PyTuple_GET_VALUE(tuple_o, i));", "FOR_ITER_TUPLE"),
            ("next = PyValue_XDUP(PyTuple_GET_VALUE(tuple_o, i));",
             "next = PyValue_XDUP(iter);", "FOR_ITER_TUPLE"),
            ("null_or_index = PyValue_IncrementTaggedIndexNoOverflow(null_or_index);",
             "null_or_index = unknown(null_or_index);", "FOR_ITER_LIST"),
            ("next = PyValue_XDUP(PyTuple_GET_VALUE(tuple_o, i));",
             "next = PyValue_XDUP(PyTuple_GET_VALUE(tuple_o, i)); callback();",
             "FOR_ITER_TUPLE"),
        )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "iteration.c"
            for old, new, name in mutations:
                with self.subTest(new=new):
                    self.assertIn(old, source)
                    path.write_text(source.replace(old, new))
                    with cases.handle_stderr():
                        analysis = cases.analyzer.analyze_files([str(path)])
                    fmt = ir_generator.compute_formats(analysis)[name]
                    self.assertFalse(ir_generator.canonical_iteration_outputs(
                        analysis.instructions[name], fmt))


if __name__ == "__main__":
    unittest.main()
