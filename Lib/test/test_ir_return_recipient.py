"""Saved continuation actions agree with actual generator recipients."""

import types
import unittest

import _testinternalcapi
from test.support import import_helper
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import encoded


class ReturnRecipientTests(unittest.TestCase):
    def test_created_and_suspended_generator_recipient_actions(self):
        ctypes = import_helper.import_module("ctypes")
        layout = _testinternalcapi.remote_debug_layout()

        def local():
            incoming = yield "outgoing"
            return incoming

        def scratch():
            return (yield "outgoing")

        def discard():
            yield "outgoing"
            return None

        # Ordinary lowering keeps YIELD's recipient in scratch and emits a
        # later STORE_FAST. Construct the equivalent direct local recipient.
        local_code = local.__code__
        words = _testinternalcapi.get_ir(local_code)
        site, word = next((i, row) for i, row in enumerate(words)
                          if row[0] == "YIELD_VALUE")
        self.assertEqual(words[site + 1][0], "RESUME")
        store = site + 2
        self.assertEqual(words[store][0], "STORE_FAST")
        self.assertEqual(words[store][1], word[1])
        home = words[store][2]
        self.assertLess(home, local_code.co_nlocals)
        words[site] = (word[0], home, *word[2:])
        words[store] = ("IR_JUMP", 0, 0, store + 1)
        local_code = local_code.replace(
            co_code=encoded(words), co_linetable=b"",
            co_exceptiontable=local_code.co_exceptiontable)

        def recipient(generator):
            address = id(generator) + layout["generator_frame"] + layout["return_recipient"]
            return ctypes.c_uint16.from_address(address).value

        cases = ((local_code, layout["recipient_local"]),
                 (scratch.__code__, layout["recipient_scratch"]),
                 (discard.__code__, layout["recipient_discard"]))
        mask = layout["no_dst"]
        for original, action in cases:
            for admitted in routes(original):
                with self.subTest(function=original.co_name, route=admitted):
                    function = types.FunctionType(admitted, globals())
                    generator = function()
                    try:
                        self.assertEqual(recipient(generator), layout["recipient_discard"])
                        self.assertEqual(next(generator), "outgoing")
                        word = next(row for row in _testinternalcapi.get_ir(admitted)
                                    if row[0] == "YIELD_VALUE")
                        saved_recipient = recipient(generator)
                        self.assertEqual(saved_recipient & ~mask, action & ~mask)
                        self.assertEqual(saved_recipient & mask, word[1])
                        incoming = object()
                        with self.assertRaises(StopIteration) as stopped:
                            generator.send(incoming)
                        expected = None if action == layout["recipient_discard"] else incoming
                        self.assertIs(stopped.exception.value, expected)
                    finally:
                        generator.close()


if __name__ == "__main__":
    unittest.main()
