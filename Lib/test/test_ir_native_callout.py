"""Native result-use nomination and its ordinary semantic fallbacks."""

import gc
import marshal
import opcode
import struct
import sys
import types
import unittest
import weakref

import _opcode
import _testinternalcapi
from test import support
from test.test_ir_admission import construct
from test.test_ir_transfer_admission import encoded


def routes(code):
    return (code, construct(code), code.replace(), marshal.loads(marshal.dumps(code)))


def append_code(no_self=False, *, change=None, stacksize=5):
    def template(provider, mapping, key):
        return provider(mapping, key)

    code = template.__code__
    call = next(row for row in _testinternalcapi.get_ir(code) if row[0] == "CALL_NO_SELF")
    words = [("LOAD_FAST", 4, 0), ("LOAD_FAST", 6 if no_self else 5, 1),
             ("LOAD_FAST", 7 if no_self else 6, 2), ("BUILD_LIST", 3, 3, 0),
             ("CALL_NO_SELF" if no_self else "CALL", 4, 4, 2 if no_self else 1, call[4]),
             ("LIST_APPEND", 3, 4, 1), ("RETURN_VALUE", 3)]
    if change is not None:
        words = change(words)
    # Observation and traceback walks skip frames before their first RESUME.
    # Mutations use the body indexes above; absolute jump targets include it.
    words.insert(0, ("RESUME", 0))
    return code.replace(co_code=encoded(words), co_stacksize=stacksize,
                        co_linetable=b"", co_exceptiontable=b"")


class NativeCalloutTests(unittest.TestCase):
    def warm(self, function):
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 10):
            self.assertEqual(function(dict.get, {7: 19}, 7), [19])

    def test_complete_contract_and_both_public_image_self_forms(self):
        handlers = {**opcode.opmap, **opcode._specialized_opmap, **opcode._ir_opmap}
        contract = _opcode.get_ir_contract()
        self.assertEqual(contract[handlers["CALL_METHOD_DESCRIPTOR_FAST"]].native_callout, 1)
        self.assertEqual(contract[handlers["LIST_APPEND"]].native_callout, 2)
        for no_self in (False, True):
            for code in routes(append_code(no_self)):
                with self.subTest(no_self=no_self):
                    self.assertEqual(_testinternalcapi.get_ir_native_edges(code), [(5, 3)])
                    function = types.FunctionType(code, globals())
                    self.warm(function)
                    if not support.Py_GIL_DISABLED:
                        name = ("CALL_NO_SELF_METHOD_DESCRIPTOR_FAST" if no_self
                                else "CALL_METHOD_DESCRIPTOR_FAST")
                        self.assertIn(name, {row[0] for row in _testinternalcapi.get_ir(code, True)})

    def test_wrong_result_identity_and_independent_entry_omit_nomination(self):
        def different_result(words):
            # The loaded language value is valid but is not CALL's result.
            words[5] = ("LIST_APPEND", 3, 0, 1)
            return words

        def independent_entry(words):
            # A real branch can reach the consumer without running CALL.
            return [*words[:4], ("IR_JUMP", 0, 0, 7), *words[4:]]

        for change in (different_result, independent_entry):
            for code in routes(append_code(change=change)):
                self.assertEqual(_testinternalcapi.get_ir_native_edges(code), [])

    def test_pinned_fast_shared_header_feedback_keeps_ordinary_execution(self):
        header_only = struct.pack("<I", 2)
        for no_self in (False, True):
            name = ("CALL_NO_SELF_METHOD_DESCRIPTOR_FAST" if no_self
                    else "CALL_METHOD_DESCRIPTOR_FAST")

            def pin_shared_fast(words):
                _, destination, base, count, _ = words[4]
                words[4] = (name, destination, base, count, 0)
                return words

            pinned = append_code(no_self, change=pin_shared_fast).replace(
                co_fbinit=header_only)
            for code in routes(pinned):
                with self.subTest(no_self=no_self):
                    self.assertEqual(code.co_fbinit, header_only)
                    self.assertEqual(_testinternalcapi.get_ir(code)[5],
                                     (name, 4, 4, 2 if no_self else 1, 0))
                    function = types.FunctionType(code, globals())
                    self.warm(function)
                    # Passing through a rewritten generic CALL would conceal
                    # the entry0 read under test.
                    self.assertEqual(_testinternalcapi.get_ir(code, True)[5],
                                     (name, 4, 4, 2 if no_self else 1, 0))

    def test_local_and_discard_call_recipients_omit_nomination(self):
        for destination in (0, 4095):
            def change(words):
                name, _, base, count, feedback = words[4]
                words[4] = (name, destination, base, count, feedback)
                # Do not execute these images; the consumer has another input.
                words[5] = ("LIST_APPEND", 3, 0, 1)
                return words
            for code in routes(append_code(change=change)):
                self.assertEqual(_testinternalcapi.get_ir_native_edges(code), [])

    def test_unproved_join_and_retired_child_words_do_not_supply_an_owner(self):
        def joined(words):
            # GET_ITER has no positive canonical-owner result receipt.
            # Retire its cursor before the later callable load reuses home4.
            return [words[3], ("LOAD_CONST", 7),
                    ("POP_JUMP_IF_NONE", 7, 0, 7), ("GET_ITER", 3, 3, 0, 0),
                    ("POP_TOP", 4), ("IR_JUMP", 0, 0, 7),
                    *words[:3], *words[4:]]

        def retired(words):
            # Home5 is transferred as an argument. Child/header words left
            # there cannot authorize a later list read, regardless of bits.
            return [("LOAD_FAST", 3, 0), ("LOAD_FAST", 4, 1),
                    ("BUILD_LIST", 5, 5, 0), ("CALL", 3, 3, 1, 0), ("POP_TOP", 3),
                    ("LOAD_FAST", 6, 0), ("LOAD_FAST", 7, 1), ("LOAD_FAST", 8, 2),
                    ("CALL", 6, 6, 1, words[4][4]), ("LIST_APPEND", 5, 6, 1),
                    ("RETURN_VALUE", 0)]

        for change in (joined, retired):
            for code in routes(append_code(change=change, stacksize=6)):
                self.assertEqual(_testinternalcapi.get_ir_native_edges(code), [])

    def test_shared_feedback_never_installs_site_authority(self):
        def shared(words):
            # Both calls use exactly the same scratch geometry and D. Only
            # the first has the reached append consumer and a plan edge.
            return [*words[:6], *words[:3], words[4], ("POP_TOP", 4), words[6]]

        for code in routes(append_code(change=shared)):
            self.assertEqual(_testinternalcapi.get_ir_native_edges(code), [(5, 3)])
            function = types.FunctionType(code, globals())
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1024):
                self.assertEqual(function(dict.get, {7: 19}, 7), [19])
                for site in (5, 10):
                    flags = _testinternalcapi.get_ir_call_binding_flags(code, site)
                    self.assertEqual(flags & 256, 0)
            if not support.Py_GIL_DISABLED:
                ir = _testinternalcapi.get_ir(code, True)
                self.assertEqual(ir[5][0], "CALL_METHOD_DESCRIPTOR_FAST")
                self.assertEqual(ir[10][0], "CALL_METHOD_DESCRIPTOR_FAST")

    def test_hash_error_uses_call_pc_and_does_not_replay_provider(self):
        for no_self in (False, True):
            code = append_code(no_self)
            function = types.FunctionType(code, globals())
            self.warm(function)
            calls = []

            class Key:
                def __hash__(self):
                    calls.append("hash")
                    raise ValueError("provider failure")

            try:
                function(dict.get, {}, Key())
            except ValueError as error:
                trace = error.__traceback__
                while trace.tb_frame.f_code is not code:
                    trace = trace.tb_next
                self.assertEqual(trace.tb_lasti, 5)
            else:
                self.fail("provider failure was lost")
            self.assertEqual(calls, ["hash"])

    def test_result_alias_survives_gc_and_late_frame_observation(self):
        for no_self in (False, True):
            code = append_code(no_self)
            function = types.FunctionType(code, globals())
            self.warm(function)
            observed = []

            class Key:
                def __hash__(self):
                    parent = sys._getframe(1)
                    observed.append((parent.f_code, parent.f_lasti))
                    gc.collect()
                    return 7

                def __eq__(self, other):
                    return other == 7

            class Payload:
                pass

            payload = Payload()
            reference = weakref.ref(payload)
            key = Key()
            mapping = {7: payload}
            result = function(dict.get, mapping, key)
            self.assertIs(result[0], payload)
            self.assertEqual(observed, [(code, 5)])
            mapping.clear()
            del payload
            gc.collect()
            self.assertIs(reference(), result[0])
            del result
            gc.collect()
            self.assertIsNone(reference())


if __name__ == "__main__":
    unittest.main()
