"""Checked common constants through real register recipients and image routes."""

import gc
import marshal
import opcode
import sys
import types
import unittest

import _opcode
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
        co_argcount=2, co_fbinit=b"")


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
                        self.assertEqual(code.co_fbinit, b"")
                        self.assertEqual(_testinternalcapi.get_ir(code)[1][0],
                                         "LOAD_COMMON_CONSTANT")
                        executing = _testinternalcapi.get_ir(code, True)[1][0]
                        self.assertEqual(executing,
                            "LOAD_COMMON_CONSTANT_TEMP" if destination == 2
                            else "LOAD_COMMON_CONSTANT")
                        returned = len(_testinternalcapi.get_ir(code)) - 1
                        self.assertEqual(_testinternalcapi.check_ir_retirement(
                            code, returned, 1), 1)  # NORMAL_RETURN, EXACT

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

    def test_private_temp_handler_cannot_be_forged_in_an_image(self):
        private = opcode._ir_opmap["LOAD_COMMON_CONSTANT_TEMP"]
        contract = _opcode.get_ir_contract()
        self.assertTrue(contract[private].effects & _opcode.IR_EXECUTION_ONLY)
        self.assertEqual(contract[private].base, opcode.opmap["LOAD_COMMON_CONSTANT"])
        self.assertEqual(contract[private].shadow, opcode.opmap["LOAD_COMMON_CONSTANT"])
        code = constant_code(0, 2)
        for destination in (0, 2, 4095):
            invalid = replace_word(code, 1,
                (private, destination, 0))
            for factory in (construct, lambda co, **changes: co.replace(**changes)):
                with self.subTest(destination=destination, factory=factory):
                    with self.assertRaisesRegex(ValueError, "execution-only"):
                        factory(code, co_code=invalid)
            payload = marshal.dumps(code)
            self.assertEqual(payload.count(code.co_code), 1)
            with self.assertRaisesRegex(ValueError, "execution-only"):
                marshal.loads(payload.replace(code.co_code, invalid, 1))

    def test_temp_selection_keeps_scratch_vacancy_admission(self):
        with self.assertRaisesRegex(ValueError, "overwrites scratch owner"):
            make_code([("LOAD_CONST", 0), ("LOAD_COMMON_CONSTANT", 0, 0),
                       ("RETURN_VALUE", 0)], slots=1)
        # Retain an admitted image of the same size for the public mutation
        # routes. The replaced jump supplies no owner in the valid image.
        code = make_code([("IR_JUMP", 0, 0, 1),
                          ("LOAD_COMMON_CONSTANT", 0, 0),
                          ("RETURN_VALUE", 0)], slots=1)
        invalid = replace_word(code, 0, ("LOAD_CONST", 0))
        for factory in (construct, lambda co, **changes: co.replace(**changes)):
            with self.subTest(factory=factory):
                with self.assertRaisesRegex(ValueError, "overwrites scratch owner"):
                    factory(code, co_code=invalid)
        payload = marshal.dumps(code)
        self.assertEqual(payload.count(code.co_code), 1)
        with self.assertRaisesRegex(ValueError, "overwrites scratch owner"):
            marshal.loads(payload.replace(code.co_code, invalid, 1))

    def test_monitoring_restores_the_ordinary_semantic_site(self):
        def constant():
            return -1

        code = constant.__code__.replace()
        function = types.FunctionType(code, {})
        rows = _testinternalcapi.get_ir(code)
        site = next(i for i, row in enumerate(rows)
                    if row[0] == "LOAD_COMMON_CONSTANT")
        self.assertEqual(function(), -1)
        self.assertEqual(_testinternalcapi.get_ir(code, True)[site][0],
                         "LOAD_COMMON_CONSTANT_TEMP")
        monitor = sys.monitoring
        tool = monitor.DEBUGGER_ID
        events = []

        def before(observed, offset):
            self.assertIs(observed, code)
            if offset == site:
                events.append("instruction")
                self.assertEqual(_testinternalcapi.get_ir(observed)[offset][0],
                                 "LOAD_COMMON_CONSTANT")

        def line(observed, lineno):
            self.assertIs(observed, code)
            events.append("line")

        monitor.use_tool_id(tool, "common constant TEMP")
        try:
            monitor.register_callback(tool, monitor.events.INSTRUCTION, before)
            monitor.register_callback(tool, monitor.events.LINE, line)
            monitor.set_local_events(tool, code,
                                     monitor.events.INSTRUCTION | monitor.events.LINE)
            self.assertEqual(function(), -1)
            self.assertIn("instruction", events)
            self.assertIn("line", events)
            monitor.set_local_events(tool, code, 0)
            self.assertEqual(function(), -1)
            self.assertEqual(_testinternalcapi.get_ir(code)[site][0],
                             "LOAD_COMMON_CONSTANT")
            self.assertIn(_testinternalcapi.get_ir(code, True)[site][0],
                          ("LOAD_COMMON_CONSTANT", "LOAD_COMMON_CONSTANT_TEMP"))
        finally:
            monitor.set_local_events(tool, code, 0)
            monitor.register_callback(tool, monitor.events.INSTRUCTION, None)
            monitor.register_callback(tool, monitor.events.LINE, None)
            monitor.free_tool_id(tool)


if __name__ == "__main__":
    unittest.main()
