"""Audited pre-effect arithmetic cuts keep entry and owner effects once-only."""

import gc
import io
from pathlib import Path
import re
import sys
import tempfile
import unittest
import weakref

from test import test_tools


test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_generator
    import ir_numbers


class PreEffectSplitSourceTests(unittest.TestCase):
    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def analyze(self, source):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(source)
            return analyzer.analyze_files([str(path)], numbers=ir_numbers.load_table())

    def emit(self, source, name="BINARY_OP_ADD_INT", record=False, indent=0):
        analysis = self.analyze(source)
        formats = ir_generator.compute_formats(analysis)
        out = io.StringIO()
        writer = cwriter.CWriter(out, indent, False)
        emitter = ir_generator.IREmitter(writer, analysis, formats)
        inst = ir_generator.handler_instructions(analysis)[name]
        ir_generator.generate_handler(name, inst, formats[name], emitter, writer, record)
        self.assertEqual(writer.indents, [level * 4 for level in range(indent + 1)])
        return out.getvalue(), emitter

    def test_actual_arithmetic_entry_and_slow_body_once(self):
        for name in ("BINARY_OP_ADD_INT", "BINARY_OP_SUBTRACT_INT"):
            with self.subTest(name=name):
                text, _ = self.emit(self.source(), name)
                ordinary, _, physical = text.partition("#else\n")
                slow, _, hot = physical.partition(f"TARGET({name})")
                self.assertTrue(hot)
                self.assertEqual(ordinary.count("INSTRUCTION_STATS("), 1)
                self.assertNotIn("INSTRUCTION_STATS(", slow)
                self.assertNotIn("frame->instr_ptr = next_instr;", slow)
                self.assertNotIn("next_instr += 1;", slow)
                self.assertIn("this_instr = next_instr - 1;", slow)
                self.assertIn(f"_PyIR_Slow_{name}(TAIL_CALL_PARAMS)", slow)
                self.assertIn("static Py_NO_INLINE PyValue Py_PRESERVE_NONE_CC", slow)
                self.assertEqual(hot.count("INSTRUCTION_STATS("), 1)
                self.assertEqual(slow.count("STAT_INC(BINARY_OP, hit)"), 1)
                self.assertEqual(hot.count("STAT_INC(BINARY_OP, hit)"), 1)
                self.assertLess(hot.index("Py_MUSTTAIL return"), hot.index("STAT_INC(BINARY_OP, hit)"))
                for body in (ordinary, slow, hot):
                    self.assertEqual(body.count("__builtin_"), 1)
                self.assertNotIn("IR_PRE_EFFECT_SLOW_IF", text)
                self.emit(self.source(), name, indent=2)

    def test_hot_completion_covers_real_local_and_discard_closes(self):
        text, _ = self.emit(self.source())
        hot = text.split("#else\n", 1)[1].split("TARGET(BINARY_OP_ADD_INT)", 1)[1]
        self.assertIn("_PyValue_MayDealloc(IR_SLOT(IR_A(ir_word)))", hot)
        self.assertIn("_PyFrame_ReplaceKnownHome", hot)
        self.assertLess(hot.index("_PyFrame_ReplaceKnownHome"),
                        hot.index("_PyValue_TryXCloseNoReentry(ir_old)"))
        self.assertIn("_PyValue_TryXCloseNoReentry(res)", hot)
        self.assertRegex(hot, r"bool ir_closed = _PyValue_TryXCloseNoReentry\([^;]+;\s*assert\(ir_closed\);")
        self.assertNotIn("assert(_PyValue_TryXCloseNoReentry", hot)
        for ordinary_close in ("IR_RETIRE_LOCAL(", "IR_STORE_CANONICAL_DST(",
                               "PyValue_CLOSE_SPECIALIZED(", "finish_displaced_local(",
                               "retire_published_values("):
            self.assertNotIn(ordinary_close, hot)
        # The public effect/owner receipts still come from the complete
        # ordinary source, not just the physically callback-free arm.
        _, ordinary_emitter = self.emit(self.source(), record=True)
        _, split_emitter = self.emit(self.source())
        self.assertEqual(split_emitter.ownership_events, ordinary_emitter.ownership_events)

    def test_changed_constructor_and_overflow_lose_both_receipts(self):
        source = self.source()
        for old, new in (
            ("res = _PyValue_FromIntScaled(sum);", "res = unknown_value;"),
            ("res = _PyValue_BoxInt64(PyValue_InlineInt64(left) + PyValue_InlineInt64(right));",
             "res = provider(left, right);"),
            ("__builtin_add_overflow(a, b, &sum)", "__builtin_sub_overflow(a, b, &sum)"),
        ):
            with self.subTest(new=new):
                changed = source.replace(old, new, 1)
                analysis = self.analyze(changed)
                formats = ir_generator.compute_formats(analysis)
                inst = ir_generator.handler_instructions(analysis)["BINARY_OP_ADD_INT"]
                self.assertIsNone(ir_generator.canonical_result_source(inst, formats[inst.name]))
                with self.assertRaisesRegex(SyntaxError, "pre-effect split requires"):
                    ir_generator.pre_effect_split_source(inst, formats[inst.name])

    def test_effects_before_cut_and_duplicate_or_changed_cut_refuse(self):
        source = self.source()
        marker = "IR_PRE_EFFECT_SLOW_IF(overflow);"
        for replacement in (
            "STAT_INC(BINARY_OP, hit); " + marker,
            "PyValue owned = PyValue_DUP(left); " + marker,
            "PyValue owned = TAKE(left); " + marker,
            "frame->phase_state = 0; " + marker,
            "DTRACE_FUNCTION_RETURN(); " + marker,
            marker + " " + marker,
            "IR_PRE_EFFECT_SLOW_IF(sum);",
        ):
            with self.subTest(replacement=replacement):
                analysis = self.analyze(source.replace(marker, replacement, 1))
                formats = ir_generator.compute_formats(analysis)
                inst = ir_generator.handler_instructions(analysis)["BINARY_OP_ADD_INT"]
                with self.assertRaisesRegex(SyntaxError, "pre-effect split requires"):
                    ir_generator.pre_effect_split_source(inst, formats[inst.name])
        # Absence of an opt-in cut is ordinary lowering, not a guessed head.
        text, _ = self.emit(source.replace(marker, "", 1))
        self.assertNotIn("_PyIR_Slow_", text)

    def test_record_and_nonparticipant_keep_ordinary_lowering(self):
        text, _ = self.emit(self.source(), record=True)
        self.assertNotIn("_PyIR_Slow_", text)
        self.assertEqual(text.count("INSTRUCTION_STATS("), 1)
        self.assertIn("IR_STORE_CANONICAL_DST(", text)
        text, _ = self.emit(self.source(), "BINARY_OP_MULTIPLY_INT")
        self.assertNotIn("_PyIR_Slow_", text)
        self.assertEqual(text.count("INSTRUCTION_STATS("), 1)


class PreEffectSplitRuntimeTests(unittest.TestCase):
    def test_add_subtract_overflow_aliases_and_consumers(self):
        import _testinternalcapi

        def add(a, b):
            return a + b

        def subtract(a, b):
            return a - b

        def local(a, b):
            a = a + b
            return a

        def discard(a, b):
            a + b

        for _ in range(100):
            self.assertEqual(add(3, 4), 7)
            self.assertEqual(subtract(3, 4), -1)
            self.assertEqual(local(3, 4), 7)
            self.assertIsNone(discard(3, 4))
        for function, head in ((add, "BINARY_OP_ADD_INT"),
                               (subtract, "BINARY_OP_SUBTRACT_INT"),
                               (local, "BINARY_OP_ADD_INT"),
                               (discard, "BINARY_OP_ADD_INT")):
            self.assertIn(head, {row[0] for row in _testinternalcapi.get_ir(function.__code__, True)})
        for a, b in ((0, 0), (41, 41), (1 << 49, 1 << 49),
                     (-(1 << 49), 1 << 49), (1 << 49, -(1 << 49)),
                     (-(1 << 49), (1 << 49) + 1), (1 << 100, 17), (-9, -13)):
            with self.subTest(a=a, b=b):
                self.assertEqual(add(a, b), a + b)
                self.assertEqual(subtract(a, b), a - b)
                self.assertEqual(local(a, b), a + b)
                self.assertIsNone(discard(a, b))

    def test_displaced_owner_finalizes_once_after_publication(self):
        events = []
        observed = []

        class Old:
            def __del__(self):
                frame = sys._getframe(1)
                if frame.f_code is replace.__code__:
                    observed.append(frame.f_locals["result"])
                events.append("old")

        def replace(a, b, make):
            result = make()
            result = a + b
            return result

        for _ in range(100):
            self.assertEqual(replace(3, 4, lambda: None), 7)
        self.assertEqual(replace(3, 4, Old), 7)
        self.assertEqual(events, ["old"])
        self.assertEqual(replace(1 << 49, 1 << 49, Old), 1 << 50)
        self.assertEqual(events, ["old", "old"])
        self.assertEqual(observed, [7, 1 << 50])
        shared = Old()
        reference = weakref.ref(shared)
        self.assertEqual(replace(3, 4, lambda: shared), 7)
        self.assertIs(reference(), shared)
        self.assertEqual(events, ["old", "old"])
        del shared
        gc.collect()
        self.assertIsNone(reference())
        self.assertEqual(events, ["old", "old", "old"])

    def test_trace_and_generic_fallback_effects_once(self):
        calls = []

        def add(a, b):
            return a + b

        for _ in range(100):
            add(3, 4)
        events = []

        def trace(frame, event, argument):
            if frame.f_code is add.__code__:
                events.append(event)
            return trace

        previous = sys.gettrace()
        try:
            sys.settrace(trace)
            self.assertEqual(add(1 << 49, 1 << 49), 1 << 50)
        finally:
            sys.settrace(previous)
        self.assertEqual(events.count("call"), 1)
        self.assertEqual(events.count("return"), 1)

        class Number:
            def __add__(self, other):
                calls.append(other)
                return 47

        self.assertEqual(add(Number(), 9), 47)
        self.assertEqual(calls, [9])


if __name__ == "__main__":
    unittest.main()
