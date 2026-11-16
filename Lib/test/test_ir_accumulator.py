"""Carried owners retain logical homes without making those cells readable."""

import _opcode
import dis
import gc
import opcode
import operator
import struct
import sys
import unittest
import weakref

from test.support.ir_semantics import semantic_table
from test import support
from test.test_ir_completion import exception_entry


INPUT_NONE = 255
INPUT_CARRY = 254
RESULT = 1
SEND_YIELDED = 2
SEND_COMPLETED = 4
RESUME_INPUT = 8
PRESERVE = 16


def image_words(code):
    return list(struct.unpack(f"<{len(code.co_code) // 8}Q", code.co_code))


def mode_rows(code):
    contracts = _opcode.get_ir_contract()
    return [(i, contracts[word & 65535]) for i, word in enumerate(image_words(code))]


def adaptive_mode_rows(code):
    contracts = _opcode.get_ir_contract()
    data = code._co_code_adaptive
    return [contracts[word & 65535]
            for word in struct.unpack(f"<{len(data) // 8}Q", data)]


def assert_placement_unchanged(test, code):
    expected = [(row.input_role, row.output_edges) for _, row in mode_rows(code)]
    actual = [(row.input_role, row.output_edges) for row in adaptive_mode_rows(code)]
    test.assertEqual(actual, expected)


def change_field(word, field, home):
    shift = 16 + 12 * field
    return (word & ~(4095 << shift)) | (home << shift)


def replace_image(code, words, *, extra_slots=0):
    return code.replace(
        co_code=struct.pack(f"<{len(words)}Q", *words),
        co_stacksize=code.co_stacksize + extra_slots,
        co_linetable=b"", co_exceptiontable=semantic_table(b""))


def call_fixture():
    def invoke(function, value):
        return function(value)
    return invoke


@unittest.skipIf(support.Py_GIL_DISABLED, "carried placement requires the GIL")
class AccumulatorCompilerTests(unittest.TestCase):
    def assert_output(self, function, edge):
        self.assertTrue(any(row.output_edges & edge
                            for _, row in mode_rows(function.__code__)))

    def test_arithmetic_and_python_call_owners(self):
        def arithmetic(a, b, c):
            return (a + b) - c

        invoke = call_fixture()

        def identity(value):
            return value

        class Token:
            pass

        token = Token()
        for _ in range(100):
            self.assertEqual(arithmetic(100, 30, 7), 123)
            self.assertEqual(arithmetic(1 << 90, 31, 9), (1 << 90) + 22)
            self.assertIs(invoke(identity, token), token)
        self.assert_output(arithmetic, RESULT)
        self.assert_output(invoke, RESULT)
        ref = weakref.ref(token)
        del token
        gc.collect()
        self.assertIsNone(ref())

    def test_keyword_call_preserves_hole_across_carried_await(self):
        token = object()

        def identity(*, value):
            return value

        async def bar():
            return token

        async def foo():
            return identity(value=await bar())

        coroutine = foo()
        try:
            with self.assertRaises(StopIteration) as stopped:
                coroutine.send(None)
            self.assertIs(stopped.exception.value, token)
        finally:
            coroutine.close()
        self.assert_output(foo, SEND_YIELDED)

    def test_complete_generator_edges_and_resume_carriers(self):
        first, sent = object(), object()

        def leaf():
            value = yield first
            return value

        def delegate(iterator):
            return (yield from iterator)

        for _ in range(40):
            generator = delegate(leaf())
            self.assertIs(next(generator), first)
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
        self.assert_output(leaf, RESUME_INPUT)
        self.assert_output(delegate, SEND_YIELDED)
        self.assert_output(delegate, SEND_COMPLETED)
        self.assert_output(delegate, RESUME_INPUT)
        carriers = [row for _, row in mode_rows(delegate.__code__)
                    if row.input_role == INPUT_CARRY]
        self.assertTrue(carriers)
        self.assertTrue(all(row.output_edges == PRESERVE for row in carriers))
        instructions = {item.offset: item for item in dis.get_instructions(delegate)}
        for site, row in mode_rows(delegate.__code__):
            if row.input_role == INPUT_CARRY:
                self.assertIn(_opcode.IR_ROLE_CARRY_HOME, row.roles)
                self.assertEqual(instructions[site].srcs, ())
                self.assertIsNone(instructions[site].dst)

    def test_local_and_discard_completion_retire_once(self):
        retired = []

        class Token:
            def __del__(self):
                retired.append("closed")

        def create():
            return Token()

        def local(function):
            value = function()
            return value

        def discard(function):
            function()

        for _ in range(30):
            value = local(create)
            self.assertIsInstance(value, Token)
            del value
            discard(create)
        gc.collect()
        self.assertEqual(retired, ["closed"] * 60)
        for function, is_discard in ((local, False), (discard, True)):
            site, row = next((i, row) for i, row in mode_rows(function.__code__)
                             if row.primary_edge == RESULT)
            field = row.roles.index(_opcode.IR_ROLE_DST)
            destination = (image_words(function.__code__)[site] >> (16 + 12 * field)) & 4095
            with self.subTest(function=function.__name__):
                if is_discard:
                    self.assertEqual(destination, 4095)
                else:
                    self.assertLess(destination, function.__code__.co_nlocals)

    def test_public_orphan_input_and_output_are_rejected(self):
        code = call_fixture().__code__
        rows = mode_rows(code)
        producer, produced = next((i, row) for i, row in rows
                                  if row.output_edges & RESULT)
        consumer, consumed = next((i, row) for i, row in rows
                                  if row.input_role < 4)
        contracts = _opcode.get_ir_contract()
        ordinary_output = next(i for i, row in enumerate(contracts)
            if row is not None and row.ordinary_handler == produced.ordinary_handler
            and row.input_role == produced.input_role and row.output_edges == 0)
        self.assertIn(consumed.ordinary_handler,
                      (opcode.opmap["RETURN_VALUE"],
                       opcode._ir_opmap["RETURN_VALUE_EMPTY"]))
        # EMPTY and its HOME body are learned-only. This malformed public
        # edge must reach the placement check with a public ordinary return.
        for site, handler in ((producer, ordinary_output),
                              (consumer, opcode.opmap["RETURN_VALUE"])):
            words = image_words(code)
            words[site] = (words[site] & ~65535) | handler
            with self.subTest(site=site), self.assertRaisesRegex(ValueError, "accumulator edge"):
                replace_image(code, words)

    def test_public_same_block_call_result_reaches_return(self):
        invoke = call_fixture()
        code = invoke.__code__
        rows = mode_rows(code)
        producer, produced = next((i, row) for i, row in rows
                                  if row.output_edges & RESULT)
        consumer, consumed = rows[producer + 1]
        self.assertLess(consumed.input_role, 4)
        self.assertIn(consumed.ordinary_handler,
                      (opcode.opmap["RETURN_VALUE"],
                       opcode._ir_opmap["RETURN_VALUE_EMPTY"]))
        self.assertEqual(consumer, producer + 1)
        invoke.__code__ = replace_image(code, image_words(code))
        token = object()
        self.assertIs(invoke(lambda value: value, token), token)

    def test_public_wrong_reserved_home_is_rejected(self):
        code = call_fixture().__code__
        consumer, row = next((i, row) for i, row in mode_rows(code)
                             if row.input_role < 4)
        field = row.roles.index(_opcode.IR_ROLE_IN0 + row.input_role)
        words = image_words(code)
        home = code.co_nlocals + len(code.co_cellvars) + len(code.co_freevars) + code.co_stacksize
        words[consumer] = change_field(words[consumer], field, home)
        with self.assertRaisesRegex(ValueError, "accumulator edge"):
            replace_image(code, words, extra_slots=1)

    def test_public_completion_reuses_only_its_retired_window(self):
        from test.test_ir_transfer_admission import encoded, make_code

        words = [("LOAD_CONST", 0), ("LOAD_CONST", 2), ("LOAD_CONST", 4),
                 ("SEND_ACC_E4", 0, 0, 0, 1), ("RETURN_VALUE", 2),
                 ("RETURN_VALUE_ACC_IN0", 0)]
        code = make_code(words, slots=5)
        self.assertEqual(code.replace(), code)
        # Completed SEND retires receiver 0; it never retires owner 4.
        # Move the consumer too, keeping the malformed edge geometrically
        # matched so its unrelated occupied recipient is the failing proof.
        words[3] = ("SEND_ACC_E4", 4, 0, 0, 1)
        words[5] = ("RETURN_VALUE_ACC_IN0", 4)
        with self.assertRaisesRegex(ValueError, "occupied accumulator home"):
            code.replace(co_code=encoded(words))

    def test_public_entry_and_exception_ingress_are_homed(self):
        code = call_fixture().__code__
        words = image_words(code)
        rows = mode_rows(code)
        contracts = _opcode.get_ir_contract()
        first = rows[0][1]
        carrier = next(i for i, row in enumerate(contracts)
            if row is not None and row.ordinary_handler == first.ordinary_handler
            and row.input_role == INPUT_CARRY and row.output_edges == PRESERVE)
        words[0] = (words[0] & ~65535) | carrier
        words[0] = change_field(words[0], contracts[carrier].roles.index(
            _opcode.IR_ROLE_CARRY_HOME), code.co_nlocals)
        with self.assertRaisesRegex(ValueError, "accumulator edge"):
            replace_image(code, words)
        producer = next(i for i, row in rows if row.output_edges & RESULT)
        consumer = next(i for i, row in rows if row.input_role < 4)
        with self.assertRaisesRegex(ValueError, "accumulator edge"):
            code.replace(co_linetable=b"", co_exceptiontable=exception_entry(
                producer, 1, consumer, code.co_nlocals << 1))

    def test_public_partial_loop_ingress_is_rejected(self):
        def delegate(iterator):
            return (yield from iterator)

        code = delegate.__code__
        producer, row = next((i, row) for i, row in mode_rows(code)
                             if row.output_edges == RESULT and row.input_role == INPUT_NONE)
        words = image_words(code)
        words[producer] = (words[producer] & ~65535) | row.ordinary_handler
        with self.assertRaisesRegex(ValueError, "accumulator edge"):
            replace_image(code, words)

    def test_public_nonnull_reserved_recipient_is_rejected(self):
        code = call_fixture().__code__
        producer, produced = next((i, row) for i, row in mode_rows(code)
                                  if row.output_edges & RESULT)
        consumer, consumed = next((i, row) for i, row in mode_rows(code)
                                  if row.input_role < 4)
        words = image_words(code)
        home = code.co_nlocals + len(code.co_cellvars) + len(code.co_freevars) + code.co_stacksize
        words[producer] = change_field(words[producer], produced.roles.index(_opcode.IR_ROLE_DST), home)
        words[consumer] = change_field(words[consumer],
            consumed.roles.index(_opcode.IR_ROLE_IN0 + consumed.input_role), home)
        # The incoming callable window is intact. This independent mortal
        # owner occupies only the otherwise fresh result recipient.
        words.insert(producer, opcode.opmap["LOAD_FAST"] | (home << 16) | (1 << 28))
        with self.assertRaisesRegex(ValueError, "occupied accumulator home"):
            replace_image(code, words, extra_slots=1)

    def test_public_deopt_requires_available_generic_placement(self):
        def add(left, right):
            return left + right

        code = add.__code__
        contracts = _opcode.get_ir_contract()
        specialized = next(i for i, row in enumerate(contracts)
            if row is not None
            and row.ordinary_handler == opcode._specialized_opmap["BINARY_OP_ADD_INT"]
            and row.input_role == INPUT_NONE and row.output_edges == RESULT)
        site, row = next((i, row) for i, row in mode_rows(code)
                         if row.output_edges & RESULT)
        words = image_words(code)
        unit = (words[site] >> (16 + 12 * (row.fb - _opcode.IR_LOC_A))) & 4095
        self.assertNotEqual(unit, 0)
        table = list(struct.unpack(f"<{len(code.co_fbinit) // 4}I", code.co_fbinit))
        entry = next(i for i, word in enumerate(table) if (word >> 16) & 4095 == unit)
        multiply = next(i for i, (name, _) in enumerate(opcode._nb_ops)
                        if name == "NB_MULTIPLY")
        generic = opcode._ir_opmap["BINARY_OP_MULTIPLY"]
        self.assertFalse(any(row is not None and row.ordinary_handler == generic
            and row.input_role == INPUT_NONE and row.output_edges == RESULT
            for row in contracts))
        table[entry] = (table[entry] & ~65535) | multiply
        words[site] = (words[site] & ~65535) | specialized
        # The changed operation is in the admitted feedback domain. The
        # missing carried miss target must be rejected before execution.
        with self.assertRaisesRegex(ValueError, "accumulator edge"):
            code.replace(co_code=struct.pack(f"<{len(words)}Q", *words),
                         co_fbinit=struct.pack(f"<{len(table)}I", *table),
                         co_linetable=b"", co_exceptiontable=semantic_table(b""))


@unittest.skipIf(support.Py_GIL_DISABLED, "carried placement requires the GIL")
class AccumulatorImageWriterTests(unittest.TestCase):
    def test_specialization_and_fallback_preserve_placement(self):
        def add(left, right):
            return left + right

        for _ in range(100):
            self.assertEqual(add(11, 31), 42)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(add.__code__)))
        self.assertTrue(any(actual.ordinary_handler != expected.ordinary_handler
            for (_, expected), actual in zip(mode_rows(add.__code__),
                                             adaptive_mode_rows(add.__code__))))
        assert_placement_unchanged(self, add.__code__)

        class Provider:
            def __add__(self, other):
                return other

        token = Provider()
        for _ in range(100):
            self.assertIs(add(token, token), token)
            self.assertEqual(add(0.25, 0.5), 0.75)
            self.assertEqual(add(1 << 100, 7), (1 << 100) + 7)
        assert_placement_unchanged(self, add.__code__)

    def test_line_instruction_and_return_monitoring_preserve_placement(self):
        def add(left, right):
            return left + right

        for _ in range(100):
            self.assertEqual(add(11, 31), 42)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(add.__code__)))
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        monitoring.use_tool_id(tool, "carried image writers")
        observed = []

        def callback(code, *args):
            if code is add.__code__:
                observed.append(args)
                assert_placement_unchanged(self, code)

        events = monitoring.events
        try:
            for event in (events.LINE, events.INSTRUCTION, events.PY_RETURN):
                monitoring.register_callback(tool, event, callback)
            for mask in (events.LINE, events.INSTRUCTION,
                         events.LINE | events.INSTRUCTION | events.PY_RETURN):
                with self.subTest(mask=mask):
                    observed.clear()
                    monitoring.set_local_events(tool, add.__code__, mask)
                    self.assertEqual(add(11, 31), 42)
                    self.assertTrue(observed)
                    assert_placement_unchanged(self, add.__code__)
                    monitoring.set_local_events(tool, add.__code__, 0)
                    self.assertEqual(add(11, 31), 42)
                    assert_placement_unchanged(self, add.__code__)
        finally:
            monitoring.set_local_events(tool, add.__code__, 0)
            for event in (events.LINE, events.INSTRUCTION, events.PY_RETURN):
                monitoring.register_callback(tool, event, None)
            monitoring.free_tool_id(tool)

    def test_monitoring_error_materializes_carried_input(self):
        def invoke(function, value):
            return function(value)

        def identity(value):
            return value

        token = object()
        for _ in range(100):
            self.assertIs(invoke(identity, token), token)
        consumer = next(i for i, row in mode_rows(invoke.__code__)
                        if row.input_role < 4)
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        monitoring.use_tool_id(tool, "carried observer error")

        def callback(code, offset):
            if code is invoke.__code__ and offset == consumer:
                raise RuntimeError("carried observer")

        try:
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION, callback)
            monitoring.set_local_events(tool, invoke.__code__, monitoring.events.INSTRUCTION)
            with self.assertRaisesRegex(RuntimeError, "carried observer"):
                invoke(identity, token)
        finally:
            monitoring.set_local_events(tool, invoke.__code__, 0)
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION, None)
            monitoring.free_tool_id(tool)
        self.assertIs(invoke(identity, token), token)
        assert_placement_unchanged(self, invoke.__code__)

    def test_monitoring_rewrites_parent_with_armed_continuation(self):
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        pending_events = None

        def child(value):
            if pending_events is not None:
                monitoring.set_local_events(tool, invoke.__code__, pending_events)
                assert_placement_unchanged(self, invoke.__code__)
            return value

        def invoke(value):
            return child(value)

        token = object()
        for _ in range(100):
            self.assertIs(invoke(token), token)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(invoke.__code__)))
        observed = []

        def callback(code, *args):
            if code is invoke.__code__:
                observed.append(args)
                assert_placement_unchanged(self, code)

        events = monitoring.events
        monitoring.use_tool_id(tool, "armed carried continuation")
        try:
            for event in (events.INSTRUCTION, events.PY_RETURN):
                monitoring.register_callback(tool, event, callback)
            pending_events = events.INSTRUCTION | events.PY_RETURN
            self.assertIs(invoke(token), token)
            self.assertTrue(observed)
            assert_placement_unchanged(self, invoke.__code__)
            pending_events = 0
            self.assertIs(invoke(token), token)
            assert_placement_unchanged(self, invoke.__code__)
        finally:
            monitoring.set_local_events(tool, invoke.__code__, 0)
            for event in (events.INSTRUCTION, events.PY_RETURN):
                monitoring.register_callback(tool, event, None)
            monitoring.free_tool_id(tool)

    def test_monitoring_rewrites_suspended_resume_continuation(self):
        first, sent = object(), object()

        def leaf():
            value = yield first
            return value

        for _ in range(40):
            generator = leaf()
            self.assertIs(next(generator), first)
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
        self.assertTrue(any(row.output_edges & RESUME_INPUT
                            for _, row in mode_rows(leaf.__code__)))
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        observed = []

        def callback(code, *args):
            if code is leaf.__code__:
                observed.append(args)
                assert_placement_unchanged(self, code)

        monitoring.use_tool_id(tool, "suspended carried continuation")
        generator = leaf()
        try:
            for event in (monitoring.events.LINE, monitoring.events.INSTRUCTION):
                monitoring.register_callback(tool, event, callback)
            self.assertIs(next(generator), first)
            monitoring.set_local_events(tool, leaf.__code__,
                                        monitoring.events.LINE | monitoring.events.INSTRUCTION)
            assert_placement_unchanged(self, leaf.__code__)
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
            self.assertTrue(observed)
            generator = leaf()
            self.assertIs(next(generator), first)
            monitoring.set_local_events(tool, leaf.__code__, 0)
            assert_placement_unchanged(self, leaf.__code__)
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
        finally:
            monitoring.set_local_events(tool, leaf.__code__, 0)
            for event in (monitoring.events.LINE, monitoring.events.INSTRUCTION):
                monitoring.register_callback(tool, event, None)
            monitoring.free_tool_id(tool)
            generator.close()


@unittest.skipIf(support.Py_GIL_DISABLED, "carried placement requires the GIL")
class AccumulatorActivationTests(unittest.TestCase):
    def test_mortal_callee_and_local_cleanup_preserve_result_during_gc(self):
        retired = []
        result_ref = None

        class Token:
            def __init__(self, kind):
                self.kind = kind

            def __del__(self):
                gc.collect()
                if self.kind != "result":
                    self_alive = result_ref() is not None
                    retired.append((self.kind, self_alive))
                else:
                    retired.append((self.kind, True))

        def make_callee(general):
            marker = Token("callee")
            if general:
                def callee(*args):
                    local = Token("local")
                    if marker is None:
                        raise AssertionError
                    return args[0]
            else:
                def callee(value):
                    local = Token("local")
                    if marker is None:
                        raise AssertionError
                    return value
            return callee

        invoke = call_fixture()
        token = Token("result")
        result_ref = weakref.ref(token)
        for general in (False, True):
            for _ in range(20):
                self.assertIs(invoke(make_callee(general), token), token)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(invoke.__code__)))
        gc.collect()
        self.assertEqual(retired.count(("callee", True)), 40)
        self.assertEqual(retired.count(("local", True)), 40)
        self.assertEqual(len(retired), 80)
        del token
        gc.collect()
        self.assertIsNone(result_ref())
        self.assertEqual(retired.count(("result", True)), 1)

        fresh_ref = None
        survived = []

        class CyclicResult:
            def __init__(self):
                self.cycle = self

        class Cleanup:
            def __del__(self):
                gc.collect()
                survived.append(fresh_ref() is not None)

        def return_fresh(unused):
            nonlocal fresh_ref
            cleanup = Cleanup()
            result = CyclicResult()
            fresh_ref = weakref.ref(result)
            return result

        # Until invoke returns, only the runtime's result owner protects this
        # cycle. The observing test and cleanup callback retain weakrefs.
        result = invoke(return_fresh, None)
        self.assertIs(fresh_ref(), result)
        self.assertTrue(survived)
        self.assertTrue(all(survived))
        del result
        gc.collect()
        self.assertIsNone(fresh_ref())

    def test_native_result_survives_receiver_retirement_gc(self):
        result_ref = None
        survived = []

        class Token:
            def __init__(self):
                self.cycle = self

        class Receiver(dict):
            def __del__(self):
                gc.collect()
                survived.append(result_ref() is not None)

        def make_receiver():
            nonlocal result_ref
            result = Token()
            result_ref = weakref.ref(result)
            return Receiver(value=result)

        def invoke():
            return make_receiver().pop("value")

        # pop removes the dict's result owner before the temporary native
        # receiver retires. The test retains only a weakref during its GC.
        for _ in range(30):
            result = invoke()
            self.assertIs(result_ref(), result)
            self.assertTrue(survived[-1])
            del result
            gc.collect()
            self.assertIsNone(result_ref())
        self.assertEqual(survived, [True] * 30)
        _, completion = max((site, row) for site, row in mode_rows(invoke.__code__)
                            if row.primary_edge == RESULT)
        self.assertTrue(completion.output_edges & RESULT)
        assert_placement_unchanged(self, invoke.__code__)

    def test_native_provider_errors_do_not_publish_a_result(self):
        invoke = call_fixture()

        def identity(value):
            return value

        token = object()
        for _ in range(100):
            self.assertIs(invoke(identity, token), token)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(invoke.__code__)))

        class BadIndex:
            def __index__(self):
                gc.collect()
                raise RuntimeError("index provider")

        with self.assertRaises(TypeError):
            invoke(len, 7)
        with self.assertRaisesRegex(RuntimeError, "index provider"):
            invoke(operator.index, BadIndex())
        self.assertEqual(invoke(abs, -7), 7)
        self.assertIs(invoke(identity, token), token)
        assert_placement_unchanged(self, invoke.__code__)

    def test_send_throw_and_close_preserve_delegated_owners(self):
        first, recovered, sent = object(), object(), object()
        closed = []

        def leaf():
            try:
                try:
                    value = yield first
                except ValueError:
                    value = yield recovered
                return value
            finally:
                closed.append("leaf")

        def delegate(iterator):
            return (yield from iterator)

        for _ in range(40):
            generator = delegate(leaf())
            self.assertIs(next(generator), first)
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
        self.assertTrue(any(row.output_edges & SEND_YIELDED
                            for _, row in mode_rows(delegate.__code__)))
        self.assertTrue(any(row.output_edges & SEND_COMPLETED
                            for _, row in mode_rows(delegate.__code__)))
        self.assertTrue(any(row.output_edges & RESUME_INPUT
                            for _, row in mode_rows(leaf.__code__)))
        generator = delegate(leaf())
        try:
            with self.assertRaises(TypeError):
                generator.send(sent)
            self.assertIs(next(generator), first)
            self.assertIs(generator.throw(ValueError), recovered)
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
        finally:
            generator.close()
        generator = delegate(leaf())
        try:
            self.assertIs(next(generator), first)
        finally:
            generator.close()
        self.assertEqual(closed, ["leaf"] * 42)

    def test_custom_evaluator_consumes_the_same_call_result(self):
        from test.support import import_helper
        internal = import_helper.import_module("_testinternalcapi")
        invoke = call_fixture()

        def identity(value):
            return value

        token = object()
        for _ in range(100):
            self.assertIs(invoke(identity, token), token)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(invoke.__code__)))
        records = []
        internal.set_eval_frame_record(records)
        try:
            result = invoke(identity, token)
        finally:
            internal.set_eval_frame_default()
        self.assertIs(result, token)
        self.assertIn("identity", records)
        self.assertIs(invoke(identity, token), token)
        assert_placement_unchanged(self, invoke.__code__)

    def test_recursion_error_leaves_the_carried_call_reusable(self):
        invoke = call_fixture()
        token = object()

        def recursive(count):
            if count:
                return invoke(recursive, count - 1)
            return token

        for _ in range(100):
            self.assertIs(recursive(3), token)
        self.assertTrue(any(row.output_edges & RESULT
                            for _, row in mode_rows(invoke.__code__)))
        with support.infinite_recursion(80):
            with self.assertRaises(RecursionError):
                recursive(200)
        self.assertIs(recursive(3), token)
        assert_placement_unchanged(self, invoke.__code__)

    def test_suspended_frame_exposure_precedes_future_resume_owner(self):
        first, sent = object(), object()

        def leaf():
            value = yield first
            return value

        for _ in range(40):
            generator = leaf()
            next(generator)
            with self.assertRaises(StopIteration):
                generator.send(sent)
        self.assertTrue(any(row.output_edges & RESUME_INPUT
                            for _, row in mode_rows(leaf.__code__)))
        generator = leaf()
        try:
            self.assertIs(next(generator), first)
            frame = generator.gi_frame
            self.assertIs(frame.f_code, leaf.__code__)
            self.assertNotIn("value", frame.f_locals)
            gc.collect()
            with self.assertRaises(StopIteration) as stopped:
                generator.send(sent)
            self.assertIs(stopped.exception.value, sent)
            self.assertIs(frame.f_locals["value"], sent)
        finally:
            generator.close()


if __name__ == "__main__":
    unittest.main()
