"""Delegated suspension carries an admitted explicit receiver role."""

import marshal
import sys
import types
import unittest

import _opcode
import _testinternalcapi
from test.test_ir_admission import construct
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import HANDLERS, encoded, make_code


class DelegatedYieldTests(unittest.TestCase):
    def assert_admitted(self, words, *, slots=6, bindings=()):
        # These images exercise admission and cold plan construction only.
        code = make_code(words, slots=slots, locals=bindings)
        for admitted in routes(code):
            self.assertEqual(_testinternalcapi.get_ir(admitted, True),
                             _testinternalcapi.get_ir(code))
        return code

    def assert_rejected(self, code, words, message):
        replacement = encoded(words)
        for route in (construct, lambda co, **kw: co.replace(**kw)):
            with self.assertRaisesRegex(ValueError, message):
                route(code, co_code=replacement, co_linetable=b"")
        payload = marshal.dumps(code)
        self.assertEqual(payload.count(code.co_code), 1)
        self.assertEqual(len(replacement), len(code.co_code))
        with self.assertRaisesRegex(ValueError, message):
            marshal.loads(payload.replace(code.co_code, replacement, 1))

    def basic_image(self):
        return [("LOAD_CONST", 0), ("LOAD_CONST", 2),
                ("SEND", 0, 0, 0, 4), ("YIELD_DELEGATED", 2, 2, 0, 0),
                ("POP_TOP", 2), ("POP_TOP", 0), ("IR_JUMP", 0, 0, 8),
                ("POP_TOP", 0), ("LOAD_CONST", 0), ("RETURN_VALUE", 0)]

    def test_send_body_output_is_independent_of_completion_recipient(self):
        words = self.basic_image()
        code = self.assert_admitted(words)
        changed = words.copy()
        changed[2] = ("SEND", 1, 0, 0, 4)
        changed[7] = ("POP_TOP", 1)
        self.assert_admitted(changed)
        for field, value in ((1, 3), (2, 1), (3, 1), (4, 1)):
            bad = words.copy()
            row = list(bad[3])
            row[field] = value
            bad[3] = tuple(row)
            if field in (1, 3):
                # A separate empty recipient is valid; C is unused.
                self.assert_admitted(bad)
            else:
                self.assert_rejected(code, bad, "delegated")

    def test_swap_transports_receiver_without_a_contiguous_yield_window(self):
        words = [("LOAD_CONST", 0), ("LOAD_CONST", 2),
                 ("SEND", 0, 0, 0, 7), ("LOAD_CONST", 4), ("SWAP", 0, 5),
                 ("YIELD_DELEGATED", 2, 2, 0, 4), ("POP_TOP", 2),
                 ("POP_TOP", 4), ("POP_TOP", 0), ("IR_JUMP", 0, 0, 11),
                 ("POP_TOP", 0), ("LOAD_CONST", 0), ("RETURN_VALUE", 0)]
        code = self.assert_admitted(words)
        bad = words.copy()
        bad[5] = ("YIELD_DELEGATED", 2, 2, 0, 0)
        self.assert_rejected(code, bad, "delegated SEND role proof")

    def test_named_resume_recipient_and_full_scratch_extent(self):
        self.assert_admitted([
            ("LOAD_CONST", 1), ("LOAD_CONST", 3), ("SEND", 0, 1, 0, 4),
            ("YIELD_DELEGATED", 0, 3, 0, 1), ("POP_TOP", 3),
            ("POP_TOP", 1), ("IR_JUMP", 0, 0, 8), ("IR_JUMP", 0, 0, 8),
            ("LOAD_CONST", 1), ("RETURN_VALUE", 1)], bindings=("recipient",))
        self.assert_admitted([
            ("LOAD_CONST", 4090), ("LOAD_CONST", 4092),
            ("SEND", 4090, 4090, 0, 4),
            ("YIELD_DELEGATED", 4094, 4092, 0, 4090),
            ("POP_TOP", 4094), ("POP_TOP", 4090), ("IR_JUMP", 0, 0, 8),
            ("POP_TOP", 4090), ("LOAD_CONST", 4090),
            ("RETURN_VALUE", 4090)], slots=4095)

    def test_a_missing_unknown_or_unreachable_send_cannot_certify(self):
        words = self.basic_image()
        code = self.assert_admitted(words)
        for replacement in (("IR_JUMP", 0, 0, 3), ("UNARY_NOT", 2, 2)):
            bad = words.copy()
            bad[2] = replacement
            self.assert_rejected(code, bad, "delegated")
        bad = words.copy()
        bad[2] = ("IR_JUMP", 0, 0, 8)
        self.assert_rejected(code, bad, "entry proof")

    def test_join_requires_matching_roles_on_every_predecessor(self):
        words = [("LOAD_CONST", 0), ("LOAD_CONST", 2), ("LOAD_CONST", 4),
                 ("POP_JUMP_IF_NONE", 4, 0, 6),
                 ("SEND", 0, 0, 0, 6), ("IR_JUMP", 0, 0, 8),
                 ("SEND", 0, 0, 0, 4), ("IR_JUMP", 0, 0, 8),
                 ("YIELD_DELEGATED", 2, 2, 0, 0), ("POP_TOP", 2),
                 ("POP_TOP", 0), ("POP_TOP", 0),
                 ("LOAD_CONST", 0), ("RETURN_VALUE", 0)]
        code = self.assert_admitted(words)
        # Either arrival order must lose the proof if one arm did not SEND.
        for site in (4, 6):
            bad = words.copy()
            bad[site] = ("IR_JUMP", 0, 0, 8)
            self.assert_rejected(code, bad, "delegated SEND role proof")

    def test_ordinary_yield_cannot_claim_an_implicit_receiver(self):
        words = self.basic_image()
        code = self.assert_admitted(words)
        for name in ("YIELD_VALUE", "INSTRUMENTED_YIELD_VALUE"):
            words[3] = (name, 2, 2, 1)
            self.assert_rejected(code, words, "explicit delegated yield")

    def test_real_generator_and_coroutine_forms_use_explicit_receiver(self):
        def outer(receiver):
            return (yield from receiver)

        async def awaiting(receiver):
            return await receiver

        class Awaitable:
            def __await__(self):
                yield 17
                return 23

        for source, factory in ((outer, lambda: iter((17, 23))),
                                (awaiting, Awaitable)):
            rows = _testinternalcapi.get_ir(source.__code__)
            contracts = _opcode.get_ir_contract()
            selected = [row for row in rows
                        if contracts[HANDLERS[row[0]]].ordinary_handler ==
                           HANDLERS["YIELD_DELEGATED"]]
            self.assertEqual(len(selected), 1)
            self.assertEqual(selected[0][3], 0)
            self.assertGreaterEqual(selected[0][4], source.__code__.co_nlocals)
            self.assertNotEqual(selected[0][4], selected[0][2])
            for admitted in routes(source.__code__):
                function = types.FunctionType(admitted, globals())
                generator = function(factory())
                iterator = generator.__await__() if source is awaiting else generator
                self.assertEqual(next(iterator), 17)
                if source is outer:
                    self.assertEqual(next(iterator), 23)
                with self.assertRaises(StopIteration) as ended:
                    next(iterator)
                self.assertEqual(ended.exception.value, 23 if source is awaiting else None)

    def test_monitoring_toggle_preserves_receiver_and_delegated_family(self):
        def outer(receiver):
            yield from receiver

        async def awaiting(receiver):
            await receiver

        class Awaitable:
            def __await__(self):
                yield from range(4)

        monitor = sys.monitoring
        tool = 2
        monitor.use_tool_id(tool, "delegated yield transport")
        event = monitor.events.PY_YIELD
        seen = []
        monitor.register_callback(tool, event,
                                  lambda code, offset, value: seen.append((code, value)))
        try:
            for source, receiver in ((outer, iter(range(4))), (awaiting, Awaitable())):
                code = source.__code__
                contracts = _opcode.get_ir_contract()
                sites = [(i, contracts[HANDLERS[row[0]]])
                         for i, row in enumerate(_testinternalcapi.get_ir(code))
                         if contracts[HANDLERS[row[0]]].ordinary_handler ==
                            HANDLERS["YIELD_DELEGATED"]]
                self.assertEqual(len(sites), 1)
                site, placement = sites[0]
                suspended = source(receiver)
                iterator = suspended.__await__() if source is awaiting else suspended
                iterator_receiver = None
                try:
                    for value, enabled in enumerate((False, True, False, True)):
                        monitor.set_local_events(tool, code, event if enabled else 0)
                        self.assertEqual(next(iterator), value)
                        actual = suspended.cr_await if source is awaiting else suspended.gi_yieldfrom
                        if source is awaiting and iterator_receiver is None:
                            iterator_receiver = actual
                            self.assertIsInstance(actual, types.GeneratorType)
                        self.assertIs(actual, receiver if source is outer else iterator_receiver)
                        rows = _testinternalcapi.get_ir(code, True)
                        active = contracts[HANDLERS[rows[site][0]]]
                        expected = ("INSTRUMENTED_YIELD_DELEGATED" if enabled
                                    else "YIELD_DELEGATED")
                        self.assertEqual(active.ordinary_handler, HANDLERS[expected])
                        self.assertEqual((active.input_role, active.output_edges),
                                         (placement.input_role, placement.output_edges))
                    with self.assertRaises(StopIteration):
                        next(iterator)
                finally:
                    monitor.set_local_events(tool, code, 0)
                    suspended.close()
            self.assertEqual([value for code, value in seen if code is outer.__code__], [1, 3])
            self.assertEqual([value for code, value in seen if code is awaiting.__code__], [1, 3])
        finally:
            monitor.register_callback(tool, event, None)
            monitor.free_tool_id(tool)



if __name__ == "__main__":
    unittest.main()
