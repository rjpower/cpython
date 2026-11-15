"""Saved continuation actions agree with actual generator recipients."""

import types
import unittest

import _testinternalcapi
from test.support import import_helper
from test.test_ir_call_roles import routes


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

        def recipient(generator):
            address = id(generator) + layout["generator_frame"] + layout["return_recipient"]
            return ctypes.c_uint16.from_address(address).value

        cases = ((local, layout["recipient_local"]),
                 (scratch, layout["recipient_scratch"]),
                 (discard, layout["recipient_discard"]))
        mask = layout["no_dst"]
        for original, action in cases:
            for admitted in routes(original.__code__):
                with self.subTest(function=original.__name__, route=admitted):
                    function = types.FunctionType(admitted, globals())
                    generator = function()
                    try:
                        self.assertEqual(recipient(generator), layout["recipient_discard"])
                        self.assertEqual(next(generator), "outgoing")
                        word = next(row for row in _testinternalcapi.get_ir(admitted)
                                    if row[0] == "YIELD_VALUE")
                        encoded = recipient(generator)
                        self.assertEqual(encoded & ~mask, action & ~mask)
                        self.assertEqual(encoded & mask, word[1])
                        incoming = object()
                        with self.assertRaises(StopIteration) as stopped:
                            generator.send(incoming)
                        expected = None if action == layout["recipient_discard"] else incoming
                        self.assertIs(stopped.exception.value, expected)
                    finally:
                        generator.close()


if __name__ == "__main__":
    unittest.main()
