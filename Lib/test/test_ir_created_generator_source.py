"""Direct creation keeps the checked call prefix and terminal ownership boundary."""

import io
from pathlib import Path
import tempfile
import unittest

from test import test_tools

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import analyzer
    import cwriter
    import ir_error_effects
    import ir_generator
    import ir_metadata_generator


class CreatedGeneratorSourceTests(unittest.TestCase):
    def source(self):
        return (Path(__file__).resolve().parents[2] / "Python/bytecodes.c").read_text()

    def analyze(self, source):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.c"
            path.write_text(source)
            return analyzer.analyze_files([str(path)])

    def test_wide_ir_call_members_keep_roles_base_and_real_terminal(self):
        analysis = self.analyze(self.source())
        formats = ir_generator.compute_formats(analysis)
        ids, bases, flags = ir_metadata_generator.handler_facts(analysis, formats)
        instructions = ir_generator.handler_instructions(analysis)
        names = ("CALL_PY_CREATE_EXACT_ARGS", "CALL_NO_SELF_PY_CREATE_EXACT_ARGS")
        self.assertNotIn(names[0], analysis.opmap)
        self.assertIn(names[0], analysis.ir_only)
        self.assertNotIn(names[0], [member.name for member in analysis.families["CALL"].members])
        for name in names:
            self.assertGreater(ids[name], 255)
            self.assertEqual(ir_metadata_generator.shadow_of(name, analysis), "CALL")
            self.assertIn("_PyIR_H_SPECIALIZED", flags[name])
            self.assertEqual(bases[name], "CALL_NO_SELF" if "NO_SELF" in name else "CALL")
            self.assertEqual(formats[name].roles, formats["CALL"].roles)
            self.assertIn("_PyIR_LEARNED_ONLY", ir_generator.handler_effects(
                name, instructions[name], formats[name], False))
            self.assertIsNone(ir_error_effects.analyze_error_effects(instructions[name]))
            self.assertEqual(ir_generator.normal_transfer_kind(instructions[name], formats[name]),
                             "_PyIR_TRANSFER_UNKNOWN")
            for record in (False, True):
                output = io.StringIO()
                writer = cwriter.CWriter(output, 0, False)
                emitter = ir_generator.IREmitter(writer, analysis, formats)
                ir_generator.generate_handler(name, instructions[name], formats[name],
                                               emitter, writer, record)
                body = output.getvalue()
                call = body.index("call_create_generator_exact(")
                error = body.index("if (call_result.status < 0)", call)
                resume = body.index("next_instr = frame->return_pc;", error)
                self.assertLess(call, error)
                self.assertLess(error, resume)
                target = "CALL_NO_SELF" if "NO_SELF" in name else "CALL"
                self.assertIn(f"JUMP_TO_PREDICTED({target});", body[:error])
                self.assertNotIn("_PyFrame_ReserveForCall", body)
                self.assertNotIn("_PyFrame_CopyCreatedGenerator", body)
                self.assertNotIn("IR_STORE_DST(", body)
                self.assertNotIn("_PyOpcode_Deopt[opcode]", body)
                self.assertTrue(emitter.call_finished)
                self.assertTrue(emitter.call_normal_drained)

    def test_changed_prefix_or_terminal_cannot_use_creation_protocol(self):
        source = self.source()
        replacements = (
            ("IR_CREATE_GENERATOR_EXACT();", "IR_CREATE_GENERATOR_EXACT(); opaque();"),
            ("DEOPT_IF(IS_PEP523_HOOKED(tstate));",
             "DEOPT_IF(IS_PEP523_HOOKED(tstate)); opaque();"),
            ("EXIT_IF(func->func_version != func_version);",
             "EXIT_IF(func->func_version != func_version); frame->base[0] = PyValue_NULL;"),
            ("(callable, self_or_null, args[oparg] -- res)) {\n            IR_CREATE",
             "(callable, args[oparg] -- res)) {\n            IR_CREATE"),
        )
        for old, new in replacements:
            with self.subTest(replacement=new):
                self.assertIn(old, source)
                analysis = self.analyze(source.replace(old, new))
                with self.assertRaisesRegex(SyntaxError, "checked prefix"):
                    formats = ir_generator.compute_formats(analysis)
                    ir_generator.validate_guarded_python_call(
                        analysis.ir_only["CALL_PY_CREATE_EXACT_ARGS"],
                        formats["CALL_PY_CREATE_EXACT_ARGS"])

    def test_ordinary_exact_call_keeps_existing_frame_path(self):
        analysis = self.analyze(self.source())
        inst = analysis.instructions["CALL_PY_EXACT_ARGS"]
        self.assertFalse(ir_generator.uses_call_transaction(inst))
        self.assertIn("_INIT_CALL_PY_EXACT_ARGS", [part.name for part in inst.parts
                                                 if isinstance(part, analyzer.Uop)])
        self.assertNotIn("IR_CREATE_GENERATOR_EXACT", [token.text for part in inst.parts
                         if isinstance(part, analyzer.Uop) for token in part.body.tokens()])

    def test_allocation_keeps_input_owners_until_final_frame_commit(self):
        root = Path(__file__).resolve().parents[2]
        source = (root / "Python/ceval.c").read_text()
        start = source.index("call_create_generator_exact(PyThreadState")
        provider = source[start:source.index("\n/* Publish result", start)]
        allocate = provider.index("_Py_MakeCoro(func, code)")
        transfer = provider.index("child->owned_slots[i] = window[source];")
        initialize = provider.index("_PyFrame_InitializeOwnedCode(")
        complete = provider.index("gen->gi_frame_state = FRAME_CREATED;")
        root_result = provider.index("_PyThreadState_PushTransitionRoots(")
        publish = provider.index("_PyFrame_SetReturnValueFrom(frame, &roots.result);")
        refresh = provider.index("call_transaction_refresh(")
        self.assertLess(allocate, transfer)
        self.assertLess(transfer, initialize)
        self.assertLess(initialize, complete)
        self.assertLess(complete, root_result)
        self.assertLess(root_result, publish)
        self.assertLess(publish, refresh)
        self.assertEqual(provider.count("call_transaction_refresh("), 1)
        self.assertNotIn("window[source] =", provider[:allocate])
        self.assertNotIn("window[0] =", provider[:allocate])
        self.assertIn("int source = i + 2 - has_self;", provider)
        self.assertIn("_PyValue_FromObjectKnownSteal((PyObject *)gen)", provider)
        for removed in ("_PyTransitionPrefix", "PyMem_Malloc", "PyMem_Free",
                        "PyValue_FromObjectSteal", "goto error"):
            self.assertNotIn(removed, provider)
        failure = provider[provider.index("if (gen == NULL)"):transfer]
        failure = failure[:failure.index("return (_PyCallResult){-1, NULL};")]
        self.assertIn("Py_DECREF(code);", failure)
        self.assertIn("_PyErr_SetRaisedException(tstate, exc);", failure)
        self.assertNotIn("window[", failure)
        self.assertNotIn("PyValue_XCLOSE", failure)

        header = (root / "Include/internal/pycore_interpframe.h").read_text()
        start = header.index("_PyFrame_InitializeImpl(")
        body = header[start:header.index("/* Consumes func, locals and", start)]
        self.assertLess(body.index("frame->f_funcobj = func_obj;"),
                        body.index("frame->f_executable = owned_code ? code :"))
        self.assertIn("(PyCodeObject *)Py_NewRef(code);", body)
        self.assertIn("code, base, previous, 0);", header)
        self.assertIn("code, base, previous, 1);", header)


if __name__ == "__main__":
    unittest.main()
