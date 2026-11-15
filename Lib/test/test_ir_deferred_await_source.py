"""Source receipts for stable private-await continuation boundaries."""

import io
from dataclasses import replace
from pathlib import Path
import unittest
from unittest import mock

from test import test_tools


@unittest.skipIf(test_tools.basepath is None, "needs the source tree")
class DeferredAwaitSourceTests(unittest.TestCase):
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

    def emit(self, name, record):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        output = io.StringIO()
        out = self.writer(output, 0, False)
        emitter = gen.IREmitter(out, self.analysis, formats)
        emitter.handler_format = formats[name]
        gen.generate_handler(name, gen.handler_instructions(self.analysis)[name],
                             formats[name], emitter, out, record)
        return output.getvalue()

    def test_real_child_entry_receipt_distinguishes_send_from_for(self):
        for record in (False, True):
            send = self.emit("SEND_GEN", record)
            self.assertLess(send.index("_PyAwait_ArmSendYield(frame, this_instr, next_instr)"),
                            send.index("ir_resumed_frame->previous = frame"))
            self.assertLess(send.index("_PyIR_PHASE_AWAIT_SEND_CHILD"),
                            send.index("ir_resumed_frame->previous = frame"))
            self.assertLess(send.index("_PyIR_PHASE_AWAIT_SEND_CHILD"),
                            send.index("frame = tstate->current_frame"))
            self.assertNotIn("_PyIR_PHASE_AWAIT_SEND_CHILD",
                             self.emit("FOR_ITER_GEN", record))
            self.assertNotIn("_PyAwait_ArmSendYield", self.emit("FOR_ITER_GEN", record))

    def test_generic_send_publishes_before_selecting_yield_target(self):
        for record in (False, True):
            body = self.emit("SEND", record)
            publish = body.rindex("IR_PUBLISH_TEMP(window[2]")
            arm = body.rindex("_PyAwait_ArmSendYield")
            self.assertLess(publish, arm)
            self.assertIn("next_instr = frame->return_pc", body[arm:])
            self.assertNotIn("_PyAwait_PrepareSuspend", body)

    def test_yield_dispatches_live_target_without_parent_classification(self):
        for record in (False, True):
            for name in ("YIELD_VALUE", "INSTRUMENTED_YIELD_VALUE",
                         "YIELD_DELEGATED", "INSTRUMENTED_YIELD_DELEGATED"):
                with self.subTest(name=name, record=record):
                    body = self.emit(name, record)
                    self.assertNotIn("ir_await_send_child", body)
                    self.assertNotIn("FRAME_OWNED_BY_AWAIT", body)
                    self.assertNotIn("_PyIR_PHASE_AWAIT_SEND_CHILD", body)
                    self.assertNotIn("_PyAwait_PrepareSuspend", body)
                    if "DELEGATED" in name:
                        publish = body.index("_PyFrame_SetReturnValue(frame, outgoing)")
                        self.assertLess(publish, body.rindex("next_instr = frame->return_pc"))
                    else:
                        self.assertIn("IR_STORE_", body)
                        self.assertNotIn("next_instr = frame->return_pc", body)
        macros = (Path(test_tools.basepath) / "Python/ceval_macros.h").read_text()
        for name in ("IR_STORE_RETURN", "IR_STORE_CANONICAL_RETURN"):
            body = macros.split(f"#define {name}(V)", 1)[1].split("while (0)", 1)[0]
            self.assertLess(body.index("_PyFrame_SetReturnValue"),
                            body.index("next_instr = frame->return_pc"))

    def test_yield_target_has_only_semantic_error_and_terminal_reload(self):
        output = io.StringIO()
        self.gen.emit_await_yield_target(self.analysis, self.writer(output, 0, False))
        body = output.getvalue()
        self.assertIn("int opcode = AWAIT_SEND_YIELDED", body)
        begin = body.index("_PyAwait_BeginSendYield(frame)")
        prepare = body.index("_PyAwait_PrepareSuspend")
        self.assertLess(begin, prepare)
        self.assertIn("PROCESS_ERROR_AT(RAISE, 0, ir_send_site)", body)
        self.assertLess(prepare, body.index("frame = ir_heap"))
        self.assertIn("slots = _PyFrame_Slots(frame)", body)
        self.assertIn("next_instr = frame->instr_ptr + 1", body)
        for forbidden in ("SAVE_STACK", "frame->instr_ptr = next_instr",
                          "next_instr +=", "IR_PUBLISH", "IR_FB", "PyValue temp"):
            self.assertNotIn(forbidden, body)

    def test_yield_target_has_no_semantic_format_or_public_writer_ingress(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        ids, bases, flags = self.metadata.handler_facts(self.analysis, formats)
        self.assertEqual(ids["AWAIT_SEND_YIELDED"], 385)
        self.assertGreater(gen.num_handlers(self.analysis), ids["AWAIT_SEND_YIELDED"])
        self.assertEqual(bases["AWAIT_SEND_YIELDED"], "AWAIT_SEND_YIELDED")
        self.assertEqual(set(flags["AWAIT_SEND_YIELDED"]),
                         {"_PyIR_H_METADATA", "_PyIR_H_IR_ONLY", "_PyIR_H_DISPATCH"})
        self.assertNotIn("AWAIT_SEND_YIELDED", formats)
        self.assertNotIn("AWAIT_SEND_YIELDED", gen.handler_instructions(self.analysis))
        root = Path(test_tools.basepath)
        public = (root / "Objects/codeobject.c").read_text()
        self.assertIn("execution-only continuation target", public)
        writer = (root / "Python/ir.c").read_text().split("_PyIR_ReplaceHandler(", 1)[1]
        self.assertLess(writer.index("_PyIR_IsAwaitYieldTarget(handler)"),
                        writer.index("_PyIR_SetHandler"))

    def test_number_checker_reserves_only_the_known_static_target(self):
        import analyzer

        gen = self.gen
        numbers = gen.ir_numbers
        table = replace(self.analysis.numbers,
                        numbers=dict(self.analysis.numbers.numbers))
        with (mock.patch.object(analyzer, "analyze_files", return_value=self.analysis),
              mock.patch.object(self.analysis, "numbers", table)):
            self.assertEqual(numbers.check_numbers([]), [])
            inst = self.analysis.instructions["YIELD_VALUE"]
            producer = inst.parts[-1]
            with mock.patch.object(producer.body, "body", producer.body.body[:-1]):
                self.assertEqual(gen.await_yield_target_ids(self.analysis), {})
                self.assertEqual(numbers.check_numbers([]), [])
            table.numbers["UNKNOWN_EXECUTION_TARGET"] = table.num_handlers
            problems = numbers.check_numbers([])
            self.assertEqual(len(problems), 1)
            self.assertIn("UNKNOWN_EXECUTION_TARGET", problems[0])
            del table.numbers["UNKNOWN_EXECUTION_TARGET"]
            del table.numbers["AWAIT_SEND_YIELDED"]
            self.assertIn("has no line", numbers.check_numbers([])[0])

    def test_send_error_zero_retains_published_yielded_owner(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        for record in (False, True):
            output = io.StringIO()
            out = self.writer(output, 0, False)
            emitter = gen.IREmitter(out, self.analysis, formats)
            emitter.handler_format = formats["SEND"]
            gen.generate_handler("SEND", gen.handler_instructions(self.analysis)["SEND"],
                                 formats["SEND"], emitter, out, record)
            receipt = next(event for event in emitter.ownership_events
                           if event.kind == "_PyIR_OWNER_NORMAL_COMPLETION")
            self.assertEqual((receipt.flags, receipt.src, receipt.dst, receipt.extent),
                             (3, 3, 1, 2))
            # SEND is a window operation. Error0 retains its complete
            # initialized NULL-control extent, not a PRE-SEND projection.
            self.assertNotIn(0, emitter.error_checkpoint_sites)
            body = output.getvalue()
            self.assertLess(body.rindex("IR_PUBLISH_TEMP(window[2]"),
                            body.rindex("_PyAwait_ArmSendYield"))

    def test_terminal_parent_control_survives_automatic_invalidation(self):
        names = ("RETURN_VALUE", "RETURN_VALUE_EMPTY",
                 "INSTRUMENTED_RETURN_VALUE", "INSTRUMENTED_RETURN_VALUE_EMPTY",
                 "YIELD_VALUE", "INSTRUMENTED_YIELD_VALUE")
        for record in (False, True):
            for name in names:
                with self.subTest(name=name, record=record):
                    body = self.emit(name, record)
                    switch = ("frame = tstate->current_frame = dying->previous;"
                              if "RETURN" in name else
                              "frame = tstate->current_frame = frame->previous;")
                    before, after = body.split(switch, 1)
                    self.assertIn("frame->phase_state = 0;", before)
                    self.assertNotIn("frame->phase_state = 0;", after)
                    if "RETURN" in name:
                        self.assertIn("_PyEval_FrameClearAndPop", after)
                        self.assertIn("_PyEval_ReturnResumable", after)
                    else:
                        self.assertLess(after.index("_PyCode_InstrHandler"),
                                        after.index("IR_STORE_"))

        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        for name in names:
            inst = gen.handler_instructions(self.analysis)[name]
            switch = gen.terminal_parent_switch(inst)
            self.assertIsNotNone(switch)
            part = next(part for part in inst.parts
                        if switch in part.body.body)
            # Moving the handoff ahead of its checked preparation must not
            # carry control authority to the caller alias.
            statements = list(part.body.body)
            index = statements.index(switch)
            statements[index - 1], statements[index] = statements[index], statements[index - 1]
            with mock.patch.object(part.body, "body", statements):
                self.assertIsNone(gen.terminal_parent_switch(inst))
                self.assertEqual(gen.await_protocol_handlers(self.analysis, formats), ())

    def test_return_partitions_before_retirement_without_saved_residence(self):
        for record in (False, True):
            for name in ("RETURN_VALUE", "RETURN_VALUE_EMPTY",
                         "INSTRUMENTED_RETURN_VALUE", "INSTRUMENTED_RETURN_VALUE_EMPTY"):
                with self.subTest(name=name, record=record):
                    body = self.emit(name, record)
                    parent = body.index("frame = tstate->current_frame = dying->previous;")
                    branch = body.index("if (dying->owner == FRAME_OWNED_BY_THREAD)")
                    retire = body.index("temp = _PyEval_FrameClearAndPop", branch)
                    resumable = body.index("_PyEval_ReturnResumable(tstate, dying, temp)")
                    publish = body.index("_PyFrame_SetReturnValue(frame, temp)")
                    self.assertLess(parent, branch)
                    self.assertLess(branch, retire)
                    self.assertLess(retire, resumable)
                    self.assertLess(resumable, publish)
                    self.assertEqual(body.count("_PyEval_ReturnResumable("), 1)
                    self.assertEqual(body.count("_PyFrame_SetReturnValue(frame, temp)"), 1)
                    self.assertNotIn("generator_return", body)
                    self.assertNotIn("_PyFrame_IsGeneratorReturn", body)
                    self.assertNotIn("_PyEval_CompleteGeneratorReturn", body)

    def test_resumable_return_requires_complete_residence_and_retirement_recipe(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        for name in ("RETURN_VALUE", "RETURN_VALUE_EMPTY",
                     "INSTRUMENTED_RETURN_VALUE", "INSTRUMENTED_RETURN_VALUE_EMPTY"):
            inst = gen.handler_instructions(self.analysis)[name]
            transfer = inst.parts[-1]
            # Removing either the residence arm or its publication terminal
            # revokes canonical transport and the private suspension closure.
            for index in (-3, -1):
                with self.subTest(name=name, index=index):
                    changed = list(transfer.body.body)
                    del changed[index]
                    with mock.patch.object(transfer.body, "body", changed):
                        self.assertFalse(gen.canonical_frame_transfer_input(inst))
                        self.assertIsNone(gen.terminal_parent_switch(inst))
                        self.assertEqual(gen.await_protocol_handlers(self.analysis, formats), ())
                        if index == -1:
                            with self.assertRaisesRegex(SyntaxError, "complete recipe"):
                                self.emit(name, False)

    def test_return_retirement_requires_the_reached_thread_guard(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        for name in ("RETURN_VALUE", "RETURN_VALUE_EMPTY",
                     "INSTRUMENTED_RETURN_VALUE", "INSTRUMENTED_RETURN_VALUE_EMPTY"):
            inst = gen.handler_instructions(self.analysis)[name]
            branch = next(stmt for stmt in inst.parts[-1].body.body
                          if isinstance(stmt, gen.IfStmt))
            changed = [replace(token, text="FRAME_OWNED_BY_GENERATOR")
                       if token.text == "FRAME_OWNED_BY_THREAD" else token
                       for token in branch.condition]
            with self.subTest(name=name), mock.patch.object(branch, "condition", changed):
                self.assertFalse(gen.canonical_frame_transfer_input(inst))
                self.assertIsNone(gen.terminal_parent_switch(inst))
                self.assertEqual(gen.await_protocol_handlers(self.analysis, formats), ())
                with self.assertRaisesRegex(SyntaxError, "complete recipe"):
                    self.emit(name, False)

    def test_embedded_entry_preserves_generic_view_readers(self):
        root = Path(test_tools.basepath)
        source = (root / "Objects/genobject.c").read_text()
        entry = source.split("(gen_send_value_ex)(", 1)[1].split(
            "PyValue result = _PyEval_EvalFrameValue", 1)[0]
        self.assertIn("assert(gen->gi_active_frame == NULL)", entry)
        self.assertIn("_PyGen_EmbeddedFrame(gen)", entry)
        self.assertIn("_PyGen_EmbeddedExceptionState(gen)", entry)
        self.assertNotIn("_PyGen_Frame(gen)", entry)
        self.assertNotIn("_PyGen_ExceptionState(gen)", entry)
        reader = source.split("gen_yieldfrom_ref(PyGenObject", 1)[1].split(
            "// Send 'arg'", 1)[0]
        self.assertIn("prior_state == FRAME_SUSPENDED_YIELD_FROM", reader)
        self.assertIn("_PyGen_EmbeddedFrame(gen)", reader)
        header = (root / "Include/internal/pycore_genobject.h").read_text()
        generic = header.split("_PyGen_Frame(PyGenObject", 1)[1].split(
            "static inline", 1)[0]
        self.assertIn("gen->gi_active_frame != NULL ?", generic)
        for record in (False, True):
            for name in ("YIELD_VALUE", "INSTRUMENTED_YIELD_VALUE",
                         "YIELD_DELEGATED", "INSTRUMENTED_YIELD_DELEGATED"):
                with self.subTest(name=name, record=record):
                    body = self.emit(name, record)
                    self.assertIn("_PyGen_FromEmbeddedFrame(frame)", body)
                    self.assertNotIn("_PyGen_GetGeneratorFromFrame(frame)", body)

    def test_embedded_yield_requires_complete_suspension_recipe(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        for name in ("YIELD_VALUE", "INSTRUMENTED_YIELD_VALUE"):
            inst = self.analysis.instructions[name]
            transfer = inst.parts[-1]
            cast = next(stmt for stmt in transfer.body.body
                        if isinstance(stmt, gen.SimpleStmt) and any(
                            token.text == "_PyGen_FromEmbeddedFrame"
                            for token in stmt.contents))
            changed = [replace(token, text="_PyGen_GetGeneratorFromFrame")
                       if token.text == "_PyGen_FromEmbeddedFrame" else token
                       for token in cast.contents]
            with self.subTest(name=name), mock.patch.object(cast, "contents", changed):
                self.assertFalse(gen.canonical_frame_transfer_input(inst))
                self.assertFalse(gen.abrupt_suspend_contract(inst, formats[name]))
                self.assertIsNone(gen.terminal_parent_switch(inst))
                self.assertEqual(gen.await_protocol_handlers(self.analysis, formats), ())

    def test_embedded_yield_cast_does_not_restage_taken_owner(self):
        for record in (False, True):
            for name in ("YIELD_VALUE", "INSTRUMENTED_YIELD_VALUE"):
                with self.subTest(name=name, record=record):
                    body = self.emit(name, record)
                    cast = "PyGenObject *gen = _PyGen_FromEmbeddedFrame(frame);"
                    before_cast = body.split(cast, 1)[0].rsplit(
                        "frame->instr_ptr++;", 1)[1]
                    # The fixed-offset cast cannot call out. The taken owner
                    # stays in C until the real suspension publication.
                    self.assertEqual(before_cast.strip(), "")
                    self.assertNotIn("IR_PUBLISH_TEMP(window[0], retval)", body)

    def test_modified_yield_body_cannot_gain_continuation_receipt(self):
        gen = self.gen
        inst = self.analysis.instructions["YIELD_VALUE"]
        self.assertTrue(gen.yield_to_caller_source(inst))
        transfer = inst.parts[-1]
        with mock.patch.object(transfer.body, "body", transfer.body.body[:-1]):
            self.assertFalse(gen.yield_to_caller_source(inst))

    def test_private_entry_requires_complete_suspension_protocol(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        self.assertEqual(gen.await_protocol_handlers(self.analysis, formats),
                         ("YIELD_DELEGATED", "INSTRUMENTED_YIELD_DELEGATED"))
        # A bare YIELD still has its ordinary child-to-parent bridge, but is
        # never a private-frame suspension entry.
        self.assertNotIn("YIELD_VALUE",
                         gen.await_protocol_handlers(self.analysis, formats))
        for name in ("SEND", "SEND_GEN", "YIELD_VALUE",
                     "INSTRUMENTED_YIELD_VALUE"):
            with self.subTest(name=name):
                inst = gen.handler_instructions(self.analysis)[name]
                send = gen.send_source_contract(inst, formats[name])
                producer = (send[-1] if send else next(
                    part for part in reversed(inst.parts)
                    if isinstance(part, gen.Uop)))
                with mock.patch.object(producer.body, "body", producer.body.body[:-1]):
                    self.assertEqual(gen.await_protocol_handlers(
                        self.analysis, formats), ())
                    self.assertEqual(gen.await_yield_target_ids(self.analysis), {})
                    output = io.StringIO()
                    gen.emit_await_yield_target(self.analysis,
                                               self.writer(output, 0, False))
                    self.assertEqual(output.getvalue(), "")

    def test_resumable_completion_selects_live_control_after_matching_clear(self):
        root = Path(test_tools.basepath)
        ceval = (root / "Python/ceval.c").read_text()
        resumable = ceval.split("\n_PyEval_ReturnResumable(", 1)[1]
        resumable = resumable.split("\nPyValue\n", 1)[0]
        prefix, branches = resumable.split(
            "if (dying->owner == FRAME_OWNED_BY_AWAIT) {", 1)
        for snapshot in ("parent =", "semantic_next =", "return_pc", "phase_state"):
            self.assertNotIn(snapshot, prefix)
        await_arm, generator_arm = branches.split("}\n    else {", 1)
        generator_arm, terminal = generator_arm.split("}\n    return ", 1)
        for arm, clear in ((await_arm, "clear_await_frame"),
                           (generator_arm, "clear_gen_frame")):
            self.assertIn("result = " + clear + "(tstate, dying, result,", arm)
            _, after_clear = arm.split("_PyIR_RETIRE_NORMAL_RETURN);", 1)
            self.assertNotIn("dying", after_clear)
            self.assertLess(after_clear.index("parent = tstate->current_frame"),
                            after_clear.index("semantic_next ="))
        self.assertNotIn("_PyFrame_TakeLogicalReturnPC", await_arm)
        self.assertLess(await_arm.index("assert(!_PyFrame_HasAwaitYieldTarget(parent))"),
                        await_arm.index("semantic_next = parent->return_pc"))
        self.assertIn("semantic_next = _PyFrame_TakeLogicalReturnPC(parent)",
                      generator_arm)
        self.assertIn("_PyEval_CompleteGeneratorReturn(tstate, parent, result, semantic_next)",
                      terminal)
        self.assertEqual(ceval.count("_PyEval_CompleteGeneratorReturn("), 2)

        completion = ceval.split("\n_PyEval_CompleteGeneratorReturn(", 1)[1]
        completion = completion.split("\nstatic PyValue\n", 1)[0]
        self.assertNotIn("_PyFrame_TakeLogicalReturnPC", completion)
        self.assertNotIn("_PyFrame_LogicalReturnPC", completion)
        for assertion in ("frame == tstate->current_frame", "_PyValue_IsHome(value)",
                          "!_PyFrame_HasAwaitYieldTarget(frame)",
                          "semantic_next == frame->return_pc"):
            self.assertIn("assert(" + assertion + ")", completion)
        self.assertIn("exit = semantic_next + IR_DS(word)", completion)
        sentinel = completion.split(
            "if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {", 1)[1]
        sentinel = sentinel.split("}\n    _PyInstr *site", 1)[0]
        self.assertLess(sentinel.index("_PyFrame_SetReturnValue(frame, value)"),
                        sentinel.index("return (_PyIRStepResult){frame->return_pc"))
        self.assertNotIn("semantic_next", sentinel)

    def test_completion_receipt_excludes_real_child_send(self):
        root = Path(test_tools.basepath)
        ceval = (root / "Python/ceval.c").read_text()
        completion = ceval.split("_PyEval_CompleteGeneratorReturn(", 1)[1]
        completion = completion.split("static PyValue", 1)[0]
        self.assertIn("frame->phase_state == _PyIR_PHASE_AWAIT_WAIT", completion)
        self.assertNotIn("frame->phase_state &", completion)
        shared = ceval.split("complete_step_impl(", 1)[1]
        shared = shared.split("_PyEval_CompleteForIter(", 1)[0]
        pre = shared.index("kind, 0,")
        committed = shared.index("frame->return_pc = exit")
        self.assertLess(shared.index("assert(!_PyFrame_HasAwaitYieldTarget(frame))"),
                        committed)
        consume = shared.index("frame->phase_state = 0", committed)
        post = shared.index("kind, 1, 0")
        self.assertLess(pre, committed)
        self.assertLess(committed, consume)
        self.assertLess(consume, post)

    def test_entry_context_requires_real_coroutine_residence(self):
        root = Path(test_tools.basepath)
        ceval = (root / "Python/ceval.c").read_text()
        context = ceval.split("private_await_context(", 1)[1]
        context = context.split("\nint\n_PyEval_CanDeferAwait", 1)[0]
        self.assertIn("caller->owner != FRAME_OWNED_BY_AWAIT", context)
        self.assertIn("caller->owner != FRAME_OWNED_BY_GENERATOR", context)
        self.assertIn("!PyCoro_CheckExact(_PyGen_GetGeneratorFromFrame(caller))", context)
        self.assertIn("#ifdef Py_GIL_DISABLED\n    return 0;", context)
        qualify = ceval.split("\n_PyEval_CanDeferAwait(", 1)[1]
        qualify = qualify.split("static Py_NO_INLINE _PyCallResult", 1)[0]
        self.assertIn("_PyIR_CodeHasAwaitSuspensionCoverage(code)", qualify)
        self.assertIn("code->_co_firsttraceable != 1", qualify)
        entry = ceval.split("\ncall_enter_private_await(", 1)[1]
        entry = entry.split("/* The handlers' calls", 1)[0]
        self.assertIn("_PyFbCall_AwaitVersion(feedback) != epoch", entry)
        self.assertLess(entry.index("_PyFbCall_AwaitVersion(feedback)"),
                        entry.index("_PyThreadState_PushAwaitFrame"))
        specialize = (root / "Python/specialize.c").read_text()
        self.assertIn("_PyFbCall_SetAwaitVersion(fb, await_epoch)", specialize)
        self.assertIn("boundary = _PyFrame_AwaitRecord(parent)->eval_boundary", entry)
        self.assertLess(entry.index("parent->owner == FRAME_OWNED_BY_AWAIT"),
                        entry.index("while (boundary->owner"))

    def test_private_initializer_uses_shared_guards_and_push(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        inst = gen.handler_instructions(self.analysis)["CALL_AWAIT_EXACT_ARGS"]
        init, push = gen.private_await_entry_source(inst, formats["CALL_AWAIT_EXACT_ARGS"])
        self.assertIs(push, self.analysis.uops["_PUSH_FRAME"])
        for record in (False, True):
            body = self.emit("CALL_AWAIT_EXACT_ARGS", record)
            enter = body.index("call_enter_private_await(")
            version = body.index("func->func_version != func_version")
            error = body.index("ir_await_entry.status < 0")
            restore = body.index("frame->phase_state = _PyIR_PHASE_AWAIT_WAIT", enter)
            switch = body.index("frame = tstate->current_frame = temp", restore)
            self.assertLess(version, enter)
            self.assertLess(enter, error)
            self.assertLess(error, restore)
            self.assertLess(restore, switch)
            self.assertIn("PROCESS_ERROR_AT(RAISE, 0, next_instr - 1)", body[error:restore])
            self.assertIn("JUMP_TO_PREDICTED(CALL_NO_SELF)", body)
            self.assertEqual(body.count("call_enter_private_await("), 1)
            out = self.writer(io.StringIO(), 0, False)
            emitter = gen.IREmitter(out, self.analysis, formats)
            emitter.handler_format = formats["CALL_AWAIT_EXACT_ARGS"]
            gen.generate_handler("CALL_AWAIT_EXACT_ARGS", inst,
                                 formats["CALL_AWAIT_EXACT_ARGS"], emitter, out, record)
            self.assertIsNone(emitter.error_source)
            self.assertFalse(emitter.ownership_events)
            self.assertFalse(emitter.error_checkpoint_sites)
            ordinary = self.emit("CALL_NO_SELF_PY_EXACT_ARGS", record)
            self.assertNotIn("_PyIR_PHASE_AWAIT_WAIT", ordinary)
            self.assertNotIn("call_enter_private_await", ordinary)
        for part in (*inst.parts[1:5], init, push):
            if not isinstance(part, gen.Uop):
                continue
            with self.subTest(part=part.name):
                with mock.patch.object(part.body, "body", part.body.body[:-1]):
                    with self.assertRaisesRegex(SyntaxError, "checked CALL/PUSH recipe"):
                        self.emit("CALL_AWAIT_EXACT_ARGS", False)

    def test_cold_nomination_and_writers_preserve_private_boundary(self):
        root = Path(test_tools.basepath)
        replay = (root / "Objects/codeobject.c").read_text()
        prefix = replay.split("semantic_await_prefix(", 1)[1]
        prefix = prefix.split("static void\nsemantic_enqueue", 1)[0]
        self.assertIn("block_at[pc] != block_at[pc + 2]", prefix)
        self.assertIn("SEM_NO_HOME", prefix)
        self.assertIn("SEM_MAY_OWNER", prefix)
        self.assertNotIn("SEM_NULL", prefix)
        replay_body = replay.split("normal_transfer_proof(", 1)[1]
        self.assertLess(replay_body.index("while (work.count)"),
                        replay_body.index("semantic_await_prefix(image"))
        self.assertIn("semantic_await_prefix(image, &work, state, block_at, i)", replay_body)
        cold = (root / "Python/ir.c").read_text()
        writer = cold.split("_PyIR_ReplaceHandler(", 1)[1]
        writer = writer.split("static _PyCodeExec", 1)[0]
        self.assertIn("i - 3", writer)
        self.assertIn("!(specialize && (head == i ||", writer)
        self.assertIn("i == head + 3 &&", writer)
        self.assertIn("_PyIR_AwaitContinuationRewrite(previous, handler)", writer)
        self.assertLess(writer.index("_PyIR_AwaitOrdinary(current)"),
                        writer.index("_PyIR_SetHandler(&words[i], handler)"))
        for filename in ("Python/specialize.c", "Python/instrumentation.c"):
            source = (root / filename).read_text()
            self.assertIn("_PyIR_ReplaceHandler(", source)
            self.assertNotIn("_PyIR_SetHandler(", source)
        specialize = (root / "Python/specialize.c").read_text()
        nomination = specialize.split("uint32_t await_epoch;", 1)[1]
        nomination = nomination.split("if (argcount ==", 1)[0]
        self.assertLess(nomination.index("_PyIR_AwaitPrefixWidth"),
                        nomination.index("_PyEval_CanDeferAwait"))
        self.assertIn("specialize(instr, CALL_AWAIT_EXACT_ARGS)", nomination)

    def test_send_refinement_requires_complete_source_and_actual_contracts(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        contracts = gen.handler_contracts(self.analysis, formats)
        expected = ("SEND", "SEND_ASYNC_GEN", "SEND_GEN", "SEND_VIRTUAL")
        self.assertEqual(gen.await_continuation_handlers(
            self.analysis, formats, contracts), expected)
        self.assertNotEqual(contracts["SEND"].writes, contracts["SEND_GEN"].writes)
        for field, value in (("imm", "_PyIR_LOC_CD"),
                             ("fb", "_PyIR_LOC_B"),
                             ("dst_offset", 1), ("forward", False),
                             ("fb_layout", "_PyFbCall")):
            with self.subTest(field=field):
                changed = {**formats, "SEND_GEN": replace(formats["SEND_GEN"],
                                                         **{field: value})}
                self.assertEqual(gen.await_continuation_handlers(
                    self.analysis, changed, contracts), ())
        for field, value in (("ownership_events", ()), ("abrupt_operands", False),
                             ("error_routes", ()), ("output_kind", "_PyIR_OUTPUT_WINDOW")):
            with self.subTest(field=field):
                changed = {**contracts, "SEND_GEN": replace(contracts["SEND_GEN"],
                                                           **{field: value})}
                self.assertEqual(gen.await_continuation_handlers(
                    self.analysis, formats, changed), ())
        inst = self.analysis.instructions["SEND_GEN"]
        producer = gen.send_source_contract(inst, formats["SEND_GEN"])[-1]
        with mock.patch.object(producer.body, "body", producer.body.body[:-1]):
            self.assertEqual(gen.await_continuation_handlers(
                self.analysis, formats, contracts), ())
        output = io.StringIO()
        self.metadata.emit_await_selectors(self.analysis, formats, contracts,
                                          self.writer(output, 0, False))
        predicate = output.getvalue().split("_PyIR_AwaitContinuationRewrite", 1)[1]
        for name in expected:
            self.assertEqual(predicate.count(f"case {name}:"), 2)
        self.assertIn("switch (previous)", predicate)
        self.assertIn("switch (handler)", predicate)
        self.assertEqual(predicate.count("default: return 0"), 2)
        self.assertNotIn("YIELD_DELEGATED", predicate)

    def test_full_metadata_preserves_opaque_private_control_output(self):
        gen = self.gen
        output = io.StringIO()
        self.metadata.generate_ir_metadata(
            [str(Path(test_tools.basepath) / "Python/bytecodes.c")],
            self.analysis, output)
        row = next(line for line in output.getvalue().splitlines()
                   if line.lstrip().startswith("[CALL_AWAIT_EXACT_ARGS] = { .flags ="))
        self.assertIn(".output_kind = _PyIR_OUTPUT_OUTCOME", row)
        self.assertIn(".transfer_kind = _PyIR_TRANSFER_UNKNOWN", row)
        self.assertIn(".owner_events = 0,", row)
        self.assertIn(".error_routes = 0,", row)
        self.assertNotIn("_PyIR_ERROR_PROGRAM", row)
        formats = gen.compute_formats(self.analysis)
        insts = gen.handler_instructions(self.analysis)
        private = {name for name, inst in insts.items()
                   if gen.private_await_entry_source(inst, formats[name]) is not None}
        self.assertEqual(private, {"CALL_AWAIT_EXACT_ARGS"})
        cohorts = gen.contract_cohorts(self.analysis, formats)
        self.assertIn(["CALL_AWAIT_EXACT_ARGS"], cohorts)
        ordinary = next(cohort for cohort in cohorts if "CALL" in cohort)
        self.assertIn("CALL_AWAIT_PENDING", ordinary)
        control = {name: variant for name, variant in gen.EXECUTION_VARIANTS.items()
                   if name not in private}
        baseline = io.StringIO()
        with mock.patch.dict(gen.EXECUTION_VARIANTS, control, clear=True), \
             mock.patch.dict(self.analysis.instructions, {
                 name: inst for name, inst in self.analysis.instructions.items()
                 if name not in private}, clear=True), \
             mock.patch.dict(self.analysis.ir_only, {
                 name: inst for name, inst in self.analysis.ir_only.items()
                 if name not in private}, clear=True):
            self.metadata.generate_ir_metadata(
                [str(Path(test_tools.basepath) / "Python/bytecodes.c")],
                self.analysis, baseline)
        def rows(text):
            return {line.split("]", 1)[0].strip(): line.strip()
                    for line in text.splitlines() if "] = { .flags =" in line}
        expected = rows(baseline.getvalue())
        actual = rows(output.getvalue())
        self.assertEqual({name: actual[name] for name in expected}, expected)
        inst = insts["CALL_AWAIT_EXACT_ARGS"]
        init, _ = gen.private_await_entry_source(inst, formats[inst.name])
        with mock.patch.object(init.body, "body", init.body.body[:-1]):
            with self.assertRaisesRegex(SyntaxError, "checked CALL/PUSH recipe"):
                gen.handler_output_kind(inst, formats[inst.name])

    def test_private_selectors_have_balanced_scopes_and_role_preserving_misses(self):
        gen = self.gen
        formats = gen.compute_formats(self.analysis)
        output = io.StringIO()
        writer = self.writer(output, 0, False)
        contracts = gen.handler_contracts(self.analysis, formats)
        self.metadata.emit_await_selectors(self.analysis, formats, contracts, writer)
        self.assertEqual(writer.indents, [0])
        body = output.getvalue()
        self.assertIn("return CALL_AWAIT_PENDING;", body)
        self.assertIn("case CALL_AWAIT_EXACT_ARGS: return CALL_NO_SELF_PY_EXACT_ARGS;", body)
        self.assertIn("if (handler == CALL_AWAIT_EXACT_ARGS) return handler;", body)
        self.assertIn("return _PyIR_AwaitOrdinary(handler);", body)
        ids = gen.handler_ids(self.analysis)
        self.assertEqual(ids["CALL_AWAIT_PENDING"], 383)
        self.assertEqual(ids["CALL_AWAIT_EXACT_ARGS"], 384)
        self.assertNotIn(385, ids.values())
        all_ids, bases, flags = self.metadata.handler_facts(self.analysis, formats)
        self.assertEqual(bases["CALL_AWAIT_EXACT_ARGS"], "CALL_NO_SELF")
        self.assertNotIn("_PyIR_H_PRISTINE", flags["CALL_AWAIT_EXACT_ARGS"])
        root = Path(test_tools.basepath)
        public = (root / "Objects/codeobject.c").read_text()
        self.assertIn("_PyIR_FormatOf(handler)->effects & _PyIR_LEARNED_ONLY", public)
        specialize = (root / "Python/specialize.c").read_text()
        ordinary = specialize.split("specialize(_PyInstr *instr, int specialized_opcode)", 1)[1]
        ordinary = ordinary.split("static void", 1)[0]
        self.assertNotIn("_PyOpcode_Deopt[specialized_opcode]", ordinary)
        self.assertIn("_PyIR_BaseOpcode(specialized_opcode)", ordinary)

    def test_parsed_body_and_native_alias_inherit_actual_call_roles(self):
        gen = self.gen
        variants = {
            "AWAIT_TEST_PENDING": gen.ExecutionVariant(
                "CALL_NO_SELF", family_required=False, learned_only=True,
                target_alias=True),
            "AWAIT_TEST_ACTIVE": gen.ExecutionVariant(
                "CALL_NO_SELF_PY_EXACT_ARGS", learned_only=True,
                body_source="CALL_PY_EXACT_ARGS"),
        }
        numbers = {"AWAIT_TEST_PENDING": 383, "AWAIT_TEST_ACTIVE": 384}
        with mock.patch.dict(gen.EXECUTION_VARIANTS, variants), \
             mock.patch.dict(self.analysis.numbers.numbers, numbers):
            formats = gen.compute_formats(self.analysis)
            insts = gen.handler_instructions(self.analysis)
            self.assertIs(formats["AWAIT_TEST_ACTIVE"],
                          formats["CALL_NO_SELF_PY_EXACT_ARGS"])
            self.assertIs(insts["AWAIT_TEST_ACTIVE"],
                          self.analysis.instructions["CALL_PY_EXACT_ARGS"])
            self.assertEqual(gen.call_role_variant("AWAIT_TEST_ACTIVE"),
                             gen.call_role_variant("CALL_NO_SELF_PY_EXACT_ARGS"))
            self.assertEqual(gen.canonical_handler("AWAIT_TEST_ACTIVE"),
                             "CALL_PY_EXACT_ARGS")
            output = io.StringIO()
            gen.generate_ir_targets([], self.analysis, output)
            targets = output.getvalue()
            self.assertIn("[383] = _TAIL_CALL_CALL_NO_SELF,", targets)
            self.assertNotIn("_TAIL_CALL_AWAIT_TEST_PENDING(", targets)
            self.assertIn("[384] = _TAIL_CALL_AWAIT_TEST_ACTIVE,", targets)
            self.assertEqual(gen.handler_effects(
                "AWAIT_TEST_PENDING", insts["AWAIT_TEST_PENDING"],
                formats["AWAIT_TEST_PENDING"], False).count("_PyIR_LEARNED_ONLY"), 1)
        with mock.patch.dict(gen.EXECUTION_VARIANTS, {
                "BAD_ALIAS": gen.ExecutionVariant(
                    "CALL_NO_SELF", family_required=False,
                    body_source="CALL", target_alias=True)}):
            with self.assertRaisesRegex(ValueError, "native alias"):
                gen.execution_variants(self.analysis)


if __name__ == "__main__":
    unittest.main()
