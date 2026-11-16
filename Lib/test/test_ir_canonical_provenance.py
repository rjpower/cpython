"""Canonical reader results preserve bits, independently of owner proofs."""

import gc
import io
import math
from pathlib import Path
import re
import tempfile
import unittest
from unittest import mock
import weakref

from test import test_tools
from test.test_generated_cases import SequentialNumbers


test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_generator
    import ir_numbers
    from stack import Local, PointerOffset, Stack


class CanonicalProvenanceSourceTests(unittest.TestCase):
    def analyze(self, source):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            numbers = ir_numbers.load_table()
            if "// BEGIN BYTECODES //" not in source:
                source = "// BEGIN BYTECODES //\n" + source + "\n// END BYTECODES //\n"
                numbers = SequentialNumbers()
            path.write_text(source)
            return analyzer.analyze_files([str(path)], numbers=numbers)

    def emit(self, source, name="LOAD_CONST", record=False):
        analysis = self.analyze(source)
        formats = ir_generator.compute_formats(analysis)
        out = io.StringIO()
        writer = cwriter.CWriter(out, 0, False)
        emitter = ir_generator.IREmitter(writer, analysis, formats)
        instruction = ir_generator.handler_instructions(analysis)[name]
        ir_generator.generate_handler(name, instruction, formats[name], emitter, writer, record)
        return out.getvalue(), emitter

    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def test_actual_readers_publish_canonical_without_error_authority(self):
        source = self.source()
        for name in ("LOAD_ATTR_SLOT", "LOAD_ATTR_WITH_HINT", "LOAD_GLOBAL_MODULE",
                     "LOAD_GLOBAL_BUILTIN", "LOAD_DEREF"):
            for record in (False, True):
                with self.subTest(name=name, record=record):
                    body, emitter = self.emit(source, name, record)
                    self.assertIsNone(emitter.error_source)
                    self.assertIn("IR_STORE_CANONICAL_", body)
                    self.assertNotIn("IR_STORE_DST(", body)
                    self.assertNotIn("IR_STORE_TEMP_DST(", body)
                    self.assertNotIn("IR_STORE_TEMP(", body)
                    if name.startswith("LOAD_ATTR"):
                        early = body.index("IR_STORE_CANONICAL_TEMP_DST(")
                        retire = body.index("retire_published_values(")
                        final = body.index("IR_STORE_CANONICAL_DST(")
                        self.assertLess(early, retire)
                        self.assertLess(retire, final)

    def test_copy_dup_take_and_distinct_branch_results(self):
        source = """
        op(_READ, (-- first)) {
            first = _PyCell_GetValue(cell);
        }
        op(_COPY, (first -- result)) {
            result = TAKE(first);
        }
        macro(LOAD_CONST) = _READ + _COPY;
        """
        for record in (False, True):
            body, _ = self.emit(source, record=record)
            self.assertIn("IR_STORE_CANONICAL_", body)
        for expression in ("found", "PyValue_DUP(found)", "PyValue_XDUP(found)"):
            release = "PyValue_XCLOSE(found);" if expression != "found" else ""
            source = f"""
            inst(LOAD_CONST, (-- result)) {{
                PyValue found = _PyCell_GetValue(cell);
                result = {expression};
                {release}
            }}
            """
            with self.subTest(expression=expression):
                body, _ = self.emit(source)
                self.assertIn("IR_STORE_CANONICAL_", body)
        body, _ = self.emit("""
        inst(LOAD_CONST, (-- result)) {
            PyValue found = _PyCell_GetValue(cell);
            PyValueBorrow borrowed = PyValue_Borrow(found);
            result = PyValue_XDUP(borrowed);
            PyValue_XCLOSE(found);
        }
        """)
        self.assertIn("IR_STORE_CANONICAL_DST(", body)
        source = """
        inst(LOAD_CONST, (-- result)) {
            if (oparg) {
                result = _PyCell_GetValue(first_cell);
            }
            else {
                result = _PyCell_GetValue(second_cell);
            }
        }
        """
        body, _ = self.emit(source)
        self.assertIn("IR_STORE_CANONICAL_", body)
        body, _ = self.emit(source.replace("_PyCell_GetValue(second_cell)", "unknown_value"))
        self.assertRegex(body, r"IR_STORE_(DST|TEMP)\(")
        self.assertNotIn("IR_STORE_CANONICAL_", body)

    def test_mutation_escape_and_unknown_result_clear_fact(self):
        template = """
        inst(LOAD_CONST, (-- result)) {{
            result = _PyCell_GetValue(cell);
            {change}
        }}
        """
        for change in ("result = unknown_value;", "result = provider();",
                       "opaque(&result);", "PyValue_CLEAR(result);",
                       "if ((result = unknown_value, 0)) {}",
                       "while ((result = unknown_value, 0)) {}"):
            with self.subTest(change=change):
                try:
                    body, _ = self.emit(template.format(change=change))
                except SyntaxError:
                    if change in ("result = unknown_value;", "opaque(&result);"):
                        raise
                    continue
                stores = re.findall(r"\b(IR_STORE_\w+)\(", body)
                self.assertIn(stores[-1], ("IR_STORE_DST", "IR_STORE_TEMP"))
        # A scoped declaration has its own binding; it cannot poison or
        # manufacture the outer result's representation.
        body, _ = self.emit(template.format(change="{ PyValue result = unknown_value; }"))
        self.assertIn("IR_STORE_CANONICAL_", body)
        body, _ = self.emit("""
        inst(LOAD_CONST, (-- result)) {
            result = unknown_value;
            { PyValue result = _PyCell_GetValue(cell); }
        }
        """)
        self.assertNotIn("IR_STORE_CANONICAL_", body)

    def test_reader_receipt_requires_direct_unshadowed_signature(self):
        source = "inst(LOAD_CONST, (-- result)) { result = _PyCell_GetValue(cell); }"
        for replacement in ("_PyCell_GetValue()", "_PyCell_GetValue(cell, other)",
                            "(*_PyCell_GetValue)(cell)", "opaque(_PyCell_GetValue(cell))"):
            with self.subTest(replacement=replacement):
                body, _ = self.emit(source.replace("_PyCell_GetValue(cell)", replacement))
                self.assertNotIn("IR_STORE_CANONICAL_", body)
        for declaration in ("PyValue (*_PyCell_GetValue)(PyCellObject *) = replacement;",
                            "#define _PyCell_GetValue replacement\n"):
            with self.subTest(declaration=declaration):
                body, _ = self.emit(source.replace("{ result", "{ " + declaration + " result"))
                self.assertNotIn("IR_STORE_CANONICAL_", body)

    def test_local_fact_copy_kill_reload_and_unknown_owner(self):
        value = Local.register("value")
        value.canonical_bits = True
        copy = value.copy()
        self.assertTrue(copy.canonical_bits)
        copy.kill()
        self.assertFalse(copy.canonical_bits)
        self.assertTrue(value.canonical_bits)
        value.in_local = False
        value.memory_offset = PointerOffset.zero()
        stack = Stack()
        stack.variables = [value]
        stack.logical_sp = stack.logical_sp.push(value.item)
        stack.pop(value.item, cwriter.CWriter.null())
        self.assertFalse(value.canonical_bits)
        # A representation bit creates neither an owning result nor a
        # storage-graph token, including for a nullable getter result.
        actions = []
        original = ir_generator.IRStack.home_action

        def action(stack, kind, *args, **kwargs):
            actions.append(kind)
            return original(stack, kind, *args, **kwargs)

        with mock.patch.object(ir_generator.IRStack, "home_action", action):
            body, emitter = self.emit("""
            inst(LOAD_CONST, (-- result)) { result = _PyCell_GetValue(cell); }
            """)
        self.assertIsNone(emitter.error_source)
        self.assertNotIn("_PyIR_OWNER_STORAGE_RESULT", actions)


class CanonicalProvenanceRuntimeTests(unittest.TestCase):
    def assert_value(self, actual, expected):
        if isinstance(expected, float) and math.isnan(expected):
            self.assertTrue(math.isnan(actual))
        elif isinstance(expected, (int, float)):
            self.assertEqual(actual, expected)
            if isinstance(expected, float) and expected == 0:
                self.assertEqual(math.copysign(1, actual), math.copysign(1, expected))
        else:
            self.assertIs(actual, expected)

    def test_slot_local_discard_deleted_and_owned_child(self):
        import _testinternalcapi

        class Receiver:
            __slots__ = ("value", "__weakref__")

        def read(receiver):
            result = receiver.value
            return result

        def discard(receiver):
            receiver.value

        receiver = Receiver()
        receiver.value = None
        for _ in range(100):
            read(receiver)
            discard(receiver)
        for function in (read, discard):
            self.assertIn("LOAD_ATTR_SLOT", {word[0] for word in
                          _testinternalcapi.get_ir(function.__code__, True)})
        for value in (None, object(), 41, 1 << 100, 1.25, float("nan")):
            receiver.value = value
            self.assert_value(read(receiver), value)
            self.assertIsNone(discard(receiver))
        del receiver.value
        with self.assertRaises(AttributeError):
            read(receiver)
        with self.assertRaises(AttributeError):
            discard(receiver)

        finalized = []

        class Child:
            def __del__(self):
                finalized.append("child")

        def temporary(make):
            return make().value

        def make():
            receiver = Receiver()
            receiver.value = Child()
            return receiver

        receiver.value = None
        for _ in range(100):
            temporary(lambda: receiver)
        result = temporary(make)
        ref = weakref.ref(result)
        gc.collect()
        self.assertIs(ref(), result)
        self.assertEqual(finalized, [])
        del result
        gc.collect()
        self.assertIsNone(ref())
        self.assertEqual(finalized, ["child"])

        replaced = []

        class Old:
            def __del__(self):
                replaced.append("old")

        def replace(receiver, make):
            result = make()
            result = receiver.value
            return result

        for _ in range(100):
            replace(receiver, lambda: None)
        self.assertIsNone(replace(receiver, Old))
        self.assertEqual(replaced, ["old"])

    def test_globals_builtins_and_cell_mutations(self):
        import _testinternalcapi

        namespace = {"__builtins__": {"fallback": None}, "present": None}
        exec("def global_read(): return present\ndef builtin_read(): return fallback", namespace)
        global_read, builtin_read = namespace["global_read"], namespace["builtin_read"]
        for _ in range(100):
            global_read()
            builtin_read()
        for function, head in ((global_read, "LOAD_GLOBAL_MODULE"),
                               (builtin_read, "LOAD_GLOBAL_BUILTIN")):
            self.assertIn(head, {word[0] for word in _testinternalcapi.get_ir(
                          function.__code__, True)})
        value = None

        def cell_read():
            return value

        self.assertIn("LOAD_DEREF", {word[0] for word in
                      _testinternalcapi.get_ir(cell_read.__code__)})
        for replacement in (None, object(), 43, 1 << 100, -0.0, float("nan")):
            namespace["present"] = replacement
            namespace["__builtins__"]["fallback"] = replacement
            value = replacement
            self.assert_value(global_read(), replacement)
            self.assert_value(builtin_read(), replacement)
            self.assert_value(cell_read(), replacement)
        del namespace["present"]
        del namespace["__builtins__"]["fallback"]
        del value
        for function in (global_read, builtin_read, cell_read):
            with self.subTest(function=function), self.assertRaises(NameError):
                function()

    def test_dictionary_reader_and_unknown_provider(self):
        import _testinternalcapi

        class Receiver:
            pass

        def read(receiver):
            return receiver.value

        receiver = Receiver()
        receiver.value = None
        receiver.__dict__  # Select a real dictionary-backed route.
        for _ in range(100):
            read(receiver)
        heads = {word[0] for word in _testinternalcapi.get_ir(read.__code__, True)}
        self.assertTrue(heads & {"LOAD_ATTR_WITH_HINT", "LOAD_ATTR_SHAPE",
                                "LOAD_ATTR_SHAPE_LOCAL", "LOAD_ATTR_SHAPE_LOCAL_TEMP",
                                "LOAD_ATTR_SHAPE_TEMP", "LOAD_ATTR_INSTANCE_VALUE"}, heads)
        # Head evidence records whether HINT was selected; another policy's
        # route remains a behavior control, not a claimed HINT hit.
        for value in (None, object(), 1 << 100, float("nan")):
            receiver.value = value
            self.assert_value(read(receiver), value)
        del receiver.value
        with self.assertRaises(AttributeError):
            read(receiver)
        calls = []

        class Provider:
            @property
            def value(self):
                calls.append(True)
                return 47

        self.assertEqual(read(Provider()), 47)
        self.assertEqual(calls, [True])
