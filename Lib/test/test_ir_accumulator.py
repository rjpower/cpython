"""Carried owners retain logical homes without making those cells readable."""

import _opcode
import dis
import gc
import opcode
import struct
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
        for site, handler in ((producer, ordinary_output),
                              (consumer, consumed.materialized_input)):
            words = image_words(code)
            words[site] = (words[site] & ~65535) | handler
            with self.subTest(site=site), self.assertRaisesRegex(ValueError, "accumulator edge"):
                replace_image(code, words)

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


if __name__ == "__main__":
    unittest.main()
