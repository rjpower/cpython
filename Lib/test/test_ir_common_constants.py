"""Checked common constants through real register recipients and image routes."""

import gc
import marshal
import opcode
import sys
import types
import unittest

from test.support import import_helper
from test.test_ir_admission import construct, replace_word
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import make_code

_testinternalcapi = import_helper.import_module("_testinternalcapi")


def constant_code(index, destination):
    words = [("RESUME", 0), ("LOAD_COMMON_CONSTANT", destination, index)]
    if destination == 4095:
        words.append(("LOAD_CONST", 2))
        destination = 2
    words.append(("RETURN_VALUE", destination))
    return make_code(words, slots=1, locals=("target", "mutable")).replace(
        co_argcount=2)


class CommonConstantTests(unittest.TestCase):
    def test_every_constant_in_scratch_local_and_discard_recipients(self):
        for index, expected in enumerate(opcode._common_constants):
            for destination in (0, 2, 4095):
                for route, code in enumerate(routes(constant_code(index, destination))):
                    with self.subTest(index=index, destination=destination, route=route):
                        result = types.FunctionType(code, {})(None, 17)
                        if destination == 4095:
                            self.assertIsNone(result)
                        elif type(expected) is int:
                            self.assertIs(type(result), int)
                            self.assertEqual(result, expected)
                        else:
                            self.assertIs(result, expected)

    def test_displaced_owner_observes_published_constant_and_can_reenter(self):
        for index, expected in enumerate(opcode._common_constants):
            for route, code in enumerate(routes(constant_code(index, 0))):
                with self.subTest(index=index, route=route):
                    observations = []

                    class Previous:
                        def __del__(self):
                            frame = sys._getframe(1)
                            while frame is not None and frame.f_code is not code:
                                frame = frame.f_back
                            if frame is None:
                                observations.append(("missing frame",))
                                return
                            frame.f_locals["mutable"] = 42
                            gc.collect()
                            value = frame.f_locals["target"]
                            observations.append((type(value), value,
                                frame.f_locals["mutable"],
                                tuple(_testinternalcapi.gc_verify())))

                    result = types.FunctionType(code, {})(Previous(), 17)
                    self.assertEqual(len(observations), 1)
                    kind, observed, mutable, holes = observations[0]
                    self.assertIs(kind, type(expected))
                    if type(expected) is int:
                        self.assertEqual(observed, expected)
                        self.assertEqual(result, expected)
                    else:
                        self.assertIs(observed, expected)
                        self.assertIs(result, expected)
                    self.assertEqual(mutable, 42)
                    self.assertEqual(holes, ())

    def test_invalid_constant_index_is_rejected_before_execution(self):
        code = constant_code(0, 2)
        invalid = replace_word(code, 1,
            ("LOAD_COMMON_CONSTANT", 2, len(opcode._common_constants)))
        for factory in (construct, lambda co, **changes: co.replace(**changes)):
            with self.subTest(factory=factory):
                with self.assertRaisesRegex(ValueError, "constant index"):
                    factory(code, co_code=invalid)
        payload = marshal.dumps(code)
        self.assertEqual(payload.count(code.co_code), 1)
        with self.assertRaisesRegex(ValueError, "constant index"):
            marshal.loads(payload.replace(code.co_code, invalid, 1))


if __name__ == "__main__":
    unittest.main()
