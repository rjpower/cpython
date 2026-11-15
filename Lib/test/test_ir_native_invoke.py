"""A descriptor Invoke result stays rooted while its inputs retire."""

import gc
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test.test_ir_call_roles import routes


ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD + 10
_dict_get = dict.get


class NativeInvokeTests(unittest.TestCase):
    def functions(self):
        def method(mapping, factory, payload):
            result = mapping.get(factory(), payload)
            return result

        def unbound(mapping, factory, payload):
            result = _dict_get(mapping, factory(), payload)
            return result

        def scratch(mapping, factory, payload):
            return mapping.get(factory(), payload)

        def discarded(mapping, factory, payload):
            mapping.get(factory(), payload)
            return payload

        return ((method, "CALL_METHOD_DESCRIPTOR_FAST"),
                (unbound, "CALL_NO_SELF_METHOD_DESCRIPTOR_FAST"),
                (scratch, "CALL_METHOD_DESCRIPTOR_FAST"),
                (discarded, "CALL_METHOD_DESCRIPTOR_FAST"))

    def warm(self, function, expected):
        payload = object()
        for _ in range(ROUNDS):
            self.assertIs(function({}, lambda: None, payload), payload)
        self.assertIn(expected, {row[0] for row in
                                _testinternalcapi.get_ir(function.__code__, True)})

    def test_input_alias_result_and_provider_failure(self):
        for original, expected in self.functions():
            for admitted in routes(original.__code__):
                function = types.FunctionType(admitted, globals())
                self.warm(function, expected)
                payload = object()
                self.assertIs(function({}, lambda: None, payload), payload)
                retired = []

                class FailingKey:
                    def __hash__(self):
                        raise LookupError("native invoke failure")

                    def __del__(self):
                        retired.append("key")

                with self.assertRaisesRegex(LookupError, "native invoke failure"):
                    function({}, FailingKey, payload)
                gc.collect()
                self.assertEqual(retired, ["key"])
                self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_result_is_rooted_before_input_retirement_and_local_commit_is_late(self):
        def invoke(mapping, factory, previous):
            mutable = 0
            result = previous
            result = mapping.get(factory())
            return result, mutable

        for _ in range(ROUNDS):
            self.assertEqual(invoke({None: 37}, lambda: None, None), (37, 0))
        self.assertIn("CALL_METHOD_DESCRIPTOR_FAST", {row[0] for row in
                      _testinternalcapi.get_ir(invoke.__code__, True)})

        class Payload:
            pass

        mapping = {"needle": Payload()}
        reference = weakref.ref(mapping["needle"])
        previous = object()
        events = []

        class Key:
            def __hash__(self):
                return hash("needle")

            def __eq__(self, other):
                return other == "needle"

            def __del__(self):
                frame = sys._getframe(1)
                while frame is not None and frame.f_code is not invoke.__code__:
                    frame = frame.f_back
                if frame is None:
                    events.append("missing caller")
                    return
                before_commit = frame.f_locals["result"] is previous
                frame.f_locals["mutable"] = 42
                mapping.clear()
                gc.collect()
                events.append((before_commit, reference() is not None,
                               _testinternalcapi.gc_verify()))

        result, mutable = invoke(mapping, Key, previous)
        self.assertIs(result, reference())
        self.assertEqual(mutable, 42)
        self.assertEqual(events, [(True, True, [])])
        del result
        gc.collect()
        self.assertIsNone(reference())

    def test_monitoring_enabled_during_the_native_provider(self):
        function, expected = self.functions()[0]
        self.warm(function, expected)
        monitoring, tool = sys.monitoring, 4
        monitoring.use_tool_id(tool, "native invoke continuation")
        self.addCleanup(monitoring.free_tool_id, tool)
        self.addCleanup(monitoring.register_callback, tool,
                        monitoring.events.INSTRUCTION, None)
        self.addCleanup(monitoring.set_local_events, tool, function.__code__, 0)
        observed = []

        def instruction(code, offset):
            self.assertIs(code, function.__code__)
            observed.append(offset)

        class Key:
            def __hash__(self):
                monitoring.set_local_events(tool, function.__code__,
                                            monitoring.events.INSTRUCTION)
                return 0

        monitoring.register_callback(tool, monitoring.events.INSTRUCTION, instruction)
        payload = object()
        self.assertIs(function({}, Key, payload), payload)
        self.assertTrue(observed)
        self.assertEqual(_testinternalcapi.gc_verify(), [])


if __name__ == "__main__":
    unittest.main()
