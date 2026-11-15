"""Managed-values method selection hands one owner to the shared exact CALL."""

import gc
import marshal
import struct
import sys
import types
import unittest
import weakref

from test import support, test_ir_admission
from test.support import import_helper
from test.test_ir_transfer_admission import encoded

_testinternalcapi = import_helper.import_module("_testinternalcapi")
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD * 4
ACTIVE = "LOAD_ATTR_METHOD_CALL_PY_EXACT_ARGS"
PRIVATE = ("LOAD_ATTR_CALL_PENDING", "LOAD_ATTR_METHOD_CALL_PENDING", ACTIVE)


def image_routes(code):
    return (code, test_ir_admission.construct(code), code.replace(),
            marshal.loads(marshal.dumps(code)))


def words(function, adaptive=False):
    return _testinternalcapi.get_ir(function.__code__, adaptive)


def shared_code(prefix=(), *, body=None, slots=2, consts=(None,)):
    if body is None:
        body = [("RESUME", 0), *prefix, ("LOAD_ATTR", 1, 0, 0, 1),
                ("CALL", 1, 1, 0, 0), ("RETURN_VALUE", 1)]
    return (lambda receiver: receiver).__code__.replace(
        co_code=encoded(body),
        co_stacksize=slots, co_names=("method",), co_consts=consts,
        co_linetable=b"", co_exceptiontable=b"", co_fbinit=struct.pack("<I", 2))


@unittest.skipIf(support.Py_GIL_DISABLED, "method nomination is GIL-only")
class MethodCallTests(unittest.TestCase):
    def assert_active(self, function):
        current = words(function, True)
        sites = [i for i, row in enumerate(current) if row[0] == ACTIVE]
        self.assertTrue(sites, current)
        original = words(function)
        for site in sites:
            self.assertEqual(original[site][0], "LOAD_ATTR")
            self.assertEqual(current[site][1:], original[site][1:])
            self.assertEqual(current[site][1], current[site + 1][2])
            self.assertEqual(current[site + 1][0], "CALL_PY_EXACT_ARGS")
            self.assertEqual(current[site + 1][3], 0)
        return sites

    def test_zero_argument_method_all_image_routes_and_result_modes(self):
        class Receiver:
            def __init__(self, payload):
                self.payload = payload

            def method(self):
                return self.payload

        def scratch(receiver):
            return receiver.method()

        def local(receiver):
            result = receiver.method()
            return result

        def discard(receiver):
            receiver.method()

        marker = object()
        receiver = Receiver(marker)
        for template in (scratch, local, discard):
            for route, code in enumerate(image_routes(template.__code__)):
                with self.subTest(mode=template.__name__, route=route):
                    function = types.FunctionType(code, globals())
                    before = code.co_code
                    for _ in range(ROUNDS):
                        self.assertIs(function(receiver), None if template is discard else marker)
                    self.assert_active(function)
                    self.assertEqual(code.co_code, before)

    def test_pending_alias_and_private_images(self):
        class Receiver:
            def method(self):
                return self

        code = shared_code()
        receiver = Receiver()
        for route in image_routes(code):
            function = types.FunctionType(route, {})
            self.assertIs(function(receiver), receiver)
            self.assertEqual(words(function, True)[1][0], "LOAD_ATTR_CALL_PENDING")
        for name in PRIVATE:
            with self.subTest(private=name):
                test_ir_admission.AdmissionTests.assert_rejected(self, code,
                    test_ir_admission.replace_word(code, 1, (name, 1, 0, 0, 1)),
                    "execution-only")

    def test_call_retirement_retains_logical_vacancy_without_null_proof(self):
        class Receiver:
            def method(self):
                return self

        # The first CALL's consumed self cell has logical absence even when
        # its physical NULL fact is not retained by ordinary normal replay.
        code = shared_code(body=[
            ("RESUME", 0), ("LOAD_ATTR", 1, 0, 0, 1),
            ("CALL", 4095, 1, 0, 0), ("LOAD_ATTR", 1, 0, 0, 1),
            ("CALL", 1, 1, 0, 0), ("RETURN_VALUE", 1)])
        for route in image_routes(code):
            function = types.FunctionType(route, {})
            receiver = Receiver()
            self.assertIs(function(receiver), receiver)
            current = words(function, True)
            self.assertEqual(current[1][0], "LOAD_ATTR_CALL_PENDING")
            self.assertEqual(current[3][0], "LOAD_ATTR_CALL_PENDING")

    def test_live_and_unknown_outputs_are_not_nominated(self):
        code = shared_code((("LOAD_CONST", 1), ("POP_TOP", 1)))
        changed = test_ir_admission.replace_word(code, 2, ("IR_JUMP", 0, 0, 3))
        # Ordinary LOAD_ATTR has an incomplete normal summary and admits
        # this image on selected57 too. Never execute it: the new selector
        # must decline its known live result home on every public route.
        payload = marshal.dumps(code)
        self.assertEqual(payload.count(code.co_code), 1)
        for route in (test_ir_admission.construct(code, co_code=changed),
                      code.replace(co_code=changed),
                      marshal.loads(payload.replace(code.co_code, changed, 1))):
            _testinternalcapi.get_feedback(route, 4)
            self.assertEqual(_testinternalcapi.get_ir(route, True)[3][0], "LOAD_ATTR")
        # An opaque iterator result leaves the later method output without
        # positive vacancy; construction remains legal, selection declines.
        unknown = shared_code(body=[
            ("RESUME", 0), ("LOAD_CONST", 1), ("GET_ITER", 1, 1),
            ("LOAD_ATTR", 1, 0, 0, 1), ("CALL", 1, 1, 0, 0),
            ("RETURN_VALUE", 1)], slots=3, consts=((),))
        for route in image_routes(unknown):
            _testinternalcapi.get_feedback(route, 4)
            self.assertEqual(_testinternalcapi.get_ir(route, True)[3][0], "LOAD_ATTR")

    def test_function_guard_miss_materializes_once_before_reentry(self):
        class Receiver:
            def __init__(self, payload):
                self.payload = payload
                self.events = []

            def method(self):
                return self.payload

        def invoke(receiver):
            return receiver.method()

        receiver = Receiver(object())
        for _ in range(ROUNDS):
            self.assertIs(invoke(receiver), receiver.payload)
        self.assert_active(invoke)

        def changed(self):
            caller = sys._getframe(1)
            caller.f_locals["receiver"] = None
            gc.collect()
            self.events.append("called")
            self.assertions = _testinternalcapi.gc_verify()
            return self.payload

        Receiver.method.__code__ = changed.__code__
        self.assertIs(invoke(receiver), receiver.payload)
        self.assertEqual(receiver.events, ["called"])
        self.assertEqual(receiver.assertions, [])
        # A later ATTR miss sees ordinary instance shadowing exactly once.
        receiver.method = lambda: receiver.events.append("shadow")
        self.assertIsNone(invoke(receiver))
        self.assertEqual(receiver.events, ["called", "shadow"])

    def test_heap_caller_and_provider_error_keep_normal_protocol(self):
        class Receiver:
            def __init__(self):
                self.error = False

            def method(self):
                if self.error:
                    raise RuntimeError("method provider")
                return self

        def heap(receiver):
            yield receiver.method()

        receiver = Receiver()
        for _ in range(ROUNDS):
            iterator = heap(receiver)
            self.assertIs(next(iterator), receiver)
            iterator.close()
        self.assert_active(heap)
        receiver.error = True
        with self.assertRaisesRegex(RuntimeError, "method provider"):
            next(heap(receiver))

    def test_instruction_monitoring_revokes_both_sites_and_local_family_stays_off(self):
        class Receiver:
            def method(self):
                return self

        def invoke(receiver):
            return receiver.method()

        receiver = Receiver()
        for _ in range(ROUNDS):
            invoke(receiver)
        sites = self.assert_active(invoke)
        monitoring, tool = sys.monitoring, 4
        monitoring.use_tool_id(tool, "method CALL sites")
        self.addCleanup(monitoring.free_tool_id, tool)
        self.addCleanup(monitoring.register_callback, tool, monitoring.events.INSTRUCTION, None)
        self.addCleanup(monitoring.set_local_events, tool, invoke.__code__, 0)
        seen = []

        def observe(code, offset):
            if code is invoke.__code__:
                seen.append(offset)

        monitoring.register_callback(tool, monitoring.events.INSTRUCTION, observe)
        monitoring.set_local_events(tool, invoke.__code__, monitoring.events.INSTRUCTION)
        self.assertIs(invoke(receiver), receiver)
        for site in sites:
            self.assertIn(site, seen)
            self.assertIn(site + 1, seen)
        self.assertFalse(any(row[0] in PRIVATE for row in words(invoke, True)))
        monitoring.set_local_events(tool, invoke.__code__, 0)
        self.assertIs(invoke(receiver), receiver)

        def explicit(function, value):
            return function(value)

        def identity(value):
            return value

        for _ in range(ROUNDS):
            self.assertIs(explicit(identity, receiver), receiver)
        self.assertFalse(any(row[0].startswith("LOAD_FAST_CALL_")
                             for row in words(explicit, True)))

    def test_mortal_receiver_and_result_retire_after_call(self):
        class Payload:
            pass

        class Receiver:
            def __init__(self, value):
                self.value = value

            def method(self):
                return self.value

        def invoke(receiver):
            return receiver.method()

        warm = Receiver(None)
        for _ in range(ROUNDS):
            invoke(warm)
        self.assert_active(invoke)
        value = Payload()
        receiver = Receiver(value)
        value_ref, receiver_ref = weakref.ref(value), weakref.ref(receiver)
        self.assertIs(invoke(receiver), value)
        del receiver, value
        gc.collect()
        self.assertIsNone(value_ref())
        self.assertIsNone(receiver_ref())


if __name__ == "__main__":
    unittest.main()
