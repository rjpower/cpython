"""Computed-goto targets enter fresh handler scopes and retain exit protocols."""

import io
from pathlib import Path
import re
import tempfile
import unittest

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import ir_generator
    import ir_numbers
    import parser


class EngineSourceTests(unittest.TestCase):
    def test_table_holes_and_handler_owner_scopes(self):
        source = """
        inst(LOAD_CONST, (-- value)) {
            value = PyValue_FromInlineInt(oparg);
        }
        inst(POP_TOP, (value --)) {
            PyValue_CLOSE(value);
        }
        label(error) {
            IR_PROCESS_ERROR(RAISE, 0);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(parser.BEGIN_MARKER + source + parser.END_MARKER)
            analysis = analyzer.analyze_files([str(path)], ir_numbers.load_table())
            cases, targets = io.StringIO(), io.StringIO()
            ir_generator.generate_ir([str(path)], analysis, cases, False)
            ir_generator.generate_ir_targets([str(path)], analysis, targets)

        body, table = cases.getvalue(), targets.getvalue()
        labels = re.findall(r"(?:TARGET|LABEL)\((\w+)\)\s*\{", body)
        self.assertCountEqual(labels, ["LOAD_CONST", "POP_TOP", "error",
                                       "UNKNOWN_OPCODE"])
        self.assertEqual(len(labels), len(set(labels)))
        entries = re.findall(r"\[(\d+)\] = &&TARGET_(\w+),", table)
        self.assertEqual(len(entries), ir_generator.num_handlers(analysis))
        handlers = {value: name for name, value in
                    ir_generator.handler_ids(analysis).items()}
        for index, name in entries:
            self.assertEqual(name, handlers.get(int(index), "UNKNOWN_OPCODE"))
            self.assertIn(name, labels)
        self.assertNotIn("_TAIL_CALL_", table)
        self.assertNotIn("Py_PRESERVE_NONE_CC", table)
        for name in labels:
            marker = "LABEL" if name == "error" else "TARGET"
            start = body.index(f"{marker}({name})")
            following = re.search(r"(?:TARGET|LABEL)\(", body[start + 1:])
            end = start + 1 + following.start() if following else len(body)
            scope = body[start:end]
            self.assertIn("_PyValueTemps *const value_temps = NULL;", scope)
        unknown = body[body.index("TARGET(UNKNOWN_OPCODE)"):]
        self.assertIn("int opcode = IR_HANDLER(*next_instr);", unknown)
        self.assertIn("PROCESS_ERROR_AT(RAISE, 0, next_instr);", unknown)

    def test_dispatch_preserves_bridge_and_same_word_contracts(self):
        root = Path(__file__).resolve().parents[2]
        macros = (root / "Python/ceval_macros.h").read_text()

        def macro(name):
            start = macros.index(f"#define {name}(")
            following = re.search(r"\n(?![ \t])", macros[start:])
            return macros[start:start + following.start()]

        dispatch = macro("DISPATCH")
        self.assertLess(dispatch.index("finish_value_bridges("),
                        dispatch.index("NEXTOPARG();"))
        self.assertLess(dispatch.index("NEXTOPARG();"),
                        dispatch.index("DISPATCH_GOTO();"))
        predicted = macro("JUMP_TO_PREDICTED")
        self.assertIn("next_instr = this_instr;", predicted)
        self.assertNotIn("NEXTOPARG", predicted)
        same = macro("DISPATCH_SAME_OPARG")
        self.assertIn("opcode = IR_HANDLER(*next_instr);", same)
        self.assertNotIn("ir_word =", same)
        label = macro("JUMP_TO_LABEL")
        self.assertLess(label.index("finish_value_bridges("),
                        label.index("goto TARGET_##name;"))
        error = macro("PROCESS_ERROR_AT")
        self.assertLess(error.index("value_temps);"),
                        error.index("frame = tstate->current_frame;"))
        self.assertIn("return PyValue_NULL;", error)
        self.assertIn("goto *instruction_targets[opcode];", macro("DISPATCH_GOTO"))


if __name__ == "__main__":
    unittest.main()
