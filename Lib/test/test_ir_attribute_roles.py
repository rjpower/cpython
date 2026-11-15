"""Fixed attribute roles preserve owner transfer and reentrant publication."""

import gc
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test import support, test_ir_admission
from test.test_ir_call_roles import routes


ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD * 4
METHODS = {"LOAD_ATTR_METHOD_NO_DICT_LOCAL_PAIR",
           "LOAD_ATTR_METHOD_WITH_VALUES_LOCAL_PAIR"}
CLASS = "LOAD_ATTR_CLASS_CONSUMED"
STORE = "STORE_ATTR_SHAPE_LOCAL_CONSUMED"


def handlers(function, adaptive=True):
    return [row[0] for row in _testinternalcapi.get_ir(function.__code__, adaptive)]


def templates():
    namespace = {}
    exec("""
def method(receiver):
    return receiver.identity()
def read(factory):
    return factory().payload
def store(receiver, factory):
    receiver.value = factory()
""", namespace)
    return namespace


@unittest.skipUnless(support.Py_SHAPES and not support.Py_GIL_DISABLED,
                     "requires shape specialization")
class AttributeRoleTests(unittest.TestCase):
    def test_both_method_receivers_preserve_pair_owners(self):
        class NoDict:
            __slots__ = ()
            def identity(self):
                return self
        class WithValues:
            def __init__(self):
                self.extra = object()
            def identity(self):
                return self
        for kind, expected in ((NoDict, "LOAD_ATTR_METHOD_NO_DICT_LOCAL_PAIR"),
                               (WithValues, "LOAD_ATTR_METHOD_WITH_VALUES_LOCAL_PAIR")):
            # INLINE_VALUES is the selected type layout flag (object.h).
            self.assertEqual(bool(kind.__flags__ & (1 << 2)), kind is WithValues)
            template = templates()["method"]
            for code in routes(template.__code__):
                function = types.FunctionType(code, template.__globals__)
                receiver = kind()
                for _ in range(ROUNDS):
                    self.assertIs(function(receiver), receiver)
                self.assertIn(expected, handlers(function))
                self.assertNotIn(expected, handlers(function, False))
                self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_class_consumed_alias_preserves_result_lifetime(self):
        class Payload:
            pass
        class Owner:
            pass
        Owner.payload = [Payload()]
        template = templates()["read"]
        for code in routes(template.__code__):
            function = types.FunctionType(code, template.__globals__)
            for _ in range(ROUNDS):
                self.assertIs(function(lambda: Owner), Owner.payload)
            self.assertIn(CLASS, handlers(function))
            result = function(lambda: Owner)
            reference = weakref.ref(result[0])
            del Owner.payload
            gc.collect()
            self.assertIs(reference(), result[0])
            del result
            gc.collect()
            self.assertIsNone(reference())
            Owner.payload = [Payload()]

    def test_shape_store_publishes_before_displaced_finalizer(self):
        class Owner:
            pass
        template = templates()["store"]
        receiver = Owner()
        receiver.value = None
        for code in routes(template.__code__):
            function = types.FunctionType(code, template.__globals__)
            for _ in range(ROUNDS):
                function(receiver, lambda: None)
            self.assertIn(STORE, handlers(function))
            events = []
            new = object()
            class Previous:
                def __del__(self):
                    frame = sys._getframe(1)
                    events.append((receiver.value is new, frame.f_locals["receiver"] is receiver))
                    frame.f_locals["receiver"] = 42
                    gc.collect()
                    events.append(_testinternalcapi.gc_verify())
            receiver.value = Previous()
            function(receiver, lambda: new)
            self.assertIs(receiver.value, new)
            self.assertEqual(events, [(True, True), []])
            function(receiver, lambda: receiver)
            self.assertIs(receiver.value, receiver)
            receiver.value = None

    def test_class_last_external_receiver_releases_after_collection(self):
        class Payload:
            pass
        class Stable:
            payload = object()
        template = templates()["read"]
        for code in routes(template.__code__):
            function = types.FunctionType(code, template.__globals__)
            events = []
            owner = type("Owner", (), {"payload": [Payload()]})
            holder = [owner]
            owner_reference = weakref.ref(owner)
            reference = weakref.ref(owner.payload[0])
            result = None
            def released():
                events.append((result is not None and reference() is result[0],
                               function(lambda: Stable) is Stable.payload))
            finalizer = weakref.finalize(owner, released)
            try:
                for _ in range(ROUNDS):
                    self.assertIs(function(lambda: holder[0]), owner.payload)
                self.assertIn(CLASS, handlers(function))
                del owner
                result = function(holder.pop)
                self.assertEqual(holder, [])
                # Classes may retain cycles. Observe eventual release,
                # rather than require it during receiver retirement.
                gc.collect()
                self.assertIsNone(owner_reference())
                self.assertEqual(events, [(True, True)])
                self.assertEqual(_testinternalcapi.gc_verify(), [])
                self.assertIs(reference(), result[0])
            finally:
                finalizer.detach()
            del result
            gc.collect()
            self.assertIsNone(reference())

    def test_guard_miss_and_provider_errors_preserve_ordinary_behavior(self):
        class Owner:
            def identity(self):
                return self
        receiver = Owner()
        method = templates()["method"]
        for _ in range(ROUNDS):
            self.assertIs(method(receiver), receiver)
        Owner.identity = property(lambda self: (_ for _ in ()).throw(RuntimeError("lookup")))
        with self.assertRaisesRegex(RuntimeError, "lookup"):
            method(receiver)
        store = templates()["store"]
        receiver.value = object()
        previous = receiver.value
        def fail():
            raise RuntimeError("input")
        with self.assertRaisesRegex(RuntimeError, "input"):
            store(receiver, fail)
        self.assertIs(receiver.value, previous)

    def test_private_ids_are_rejected_at_valid_ordinary_sites(self):
        for template, ordinary, private in (
            (templates()["method"], "LOAD_ATTR", (386, 389, 390)),
            (templates()["read"], "LOAD_ATTR", (387, 391)),
            (templates()["store"], "STORE_ATTR", (388, 392)),
        ):
            code = template.__code__.replace(co_linetable=b"", co_exceptiontable=b"")
            words = _testinternalcapi.get_ir(code)
            index = next(i for i, row in enumerate(words) if row[0] == ordinary)
            for handler in private:
                replacement = test_ir_admission.replace_word(
                    code, index, (handler, *words[index][1:]))
                test_ir_admission.AdmissionTests.assert_rejected(
                    self, code, replacement, "execution-only")

    def test_instruction_monitoring_restores_ordinary_execution(self):
        class Owner:
            def identity(self):
                return self
        receiver = Owner()
        function = templates()["method"]
        for _ in range(ROUNDS):
            self.assertIs(function(receiver), receiver)
        self.assertTrue(METHODS.intersection(handlers(function)))
        tool = 5
        seen = []
        sys.monitoring.use_tool_id(tool, "attribute roles")
        try:
            sys.monitoring.register_callback(tool, sys.monitoring.events.INSTRUCTION,
                lambda code, offset: seen.append(offset) if code is function.__code__ else None)
            sys.monitoring.set_local_events(tool, function.__code__, sys.monitoring.events.INSTRUCTION)
            self.assertIs(function(receiver), receiver)
            self.assertTrue(seen)
            self.assertFalse(METHODS.intersection(handlers(function)))
            sys.monitoring.set_local_events(tool, function.__code__, 0)
            self.assertIs(function(receiver), receiver)
        finally:
            sys.monitoring.set_events(tool, 0)
            sys.monitoring.register_callback(tool, sys.monitoring.events.INSTRUCTION, None)
            sys.monitoring.free_tool_id(tool)


if __name__ == "__main__":
    unittest.main()
