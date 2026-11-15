"""Public code images retain their actual binding and constant semantics."""

import gc
import marshal
import struct
import types
import unittest
import weakref

from test.test_ir_admission import construct


def public_routes(code):
    return code, construct(code), code.replace(), marshal.loads(marshal.dumps(code))


class SummaryAdmissionTests(unittest.TestCase):
    def test_projection_predicate_and_select_public_images(self):
        class Item:
            __slots__ = "rank", "value"

            def __init__(self, rank, value):
                self.rank = rank
                self.value = value

        def project(item):
            return item.value

        def predicate(left, right):
            return left.rank < right.rank

        def select(left, right):
            if left.rank < right.rank:
                return left.value
            return right.value

        first, second = object(), object()
        low, high = Item(1, first), Item(2, second)
        for source in (project, predicate, select):
            for code in public_routes(source.__code__):
                function = types.FunctionType(code, globals())
                with self.subTest(source=source.__name__, code=code):
                    for _ in range(80):
                        if source is project:
                            self.assertIs(function(low), first)
                        elif source is predicate:
                            self.assertIs(function(low, high), True)
                            self.assertIs(function(high, low), False)
                        else:
                            self.assertIs(function(low, high), first)
                            self.assertIs(function(high, low), first)

    def test_replacement_constant_is_owned_by_each_actual_code(self):
        class Constant:
            pass

        template = (lambda: "summary tuple placeholder").__code__
        first, second = Constant(), Constant()
        first_ref = weakref.ref(first)
        constants = list(template.co_consts)
        index = constants.index("summary tuple placeholder")
        constants[index] = first
        code = template.replace(co_consts=tuple(constants))
        copied = construct(code)
        functions = [types.FunctionType(co, globals()) for co in (code, copied)]
        constants[index] = second
        replacement = code.replace(co_consts=tuple(constants))
        current = types.FunctionType(replacement, globals())
        for _ in range(80):
            for function in functions:
                self.assertIs(function(), first)
            self.assertIs(current(), second)
        del first
        gc.collect()
        self.assertIsNotNone(first_ref())
        del function, functions, code, copied
        gc.collect()
        self.assertIsNone(first_ref())

    def test_current_globals_and_class_values_remain_authoritative(self):
        def global_value():
            return SUMMARY_SOURCE.value

        first, second = object(), object()
        first_provider = type("First", (), {"value": first})
        second_provider = type("Second", (), {"value": second})
        for code in public_routes(global_value.__code__):
            namespace = {"SUMMARY_SOURCE": first_provider}
            function = types.FunctionType(code, namespace)
            for _ in range(80):
                self.assertIs(function(), first)
            namespace["SUMMARY_SOURCE"] = second_provider
            for _ in range(80):
                self.assertIs(function(), second)
            second_provider.value = first
            self.assertIs(function(), first)
            second_provider.value = second
            del namespace["SUMMARY_SOURCE"]
            with self.assertRaises(NameError):
                function()

    def test_read_before_branch_is_not_skipped_on_the_other_exit(self):
        def read_then_select(item, condition, other):
            value = item.value
            if condition:
                return value
            return other

        class Item:
            value = object()

        item, other = Item(), object()
        for code in public_routes(read_then_select.__code__):
            function = types.FunctionType(code, globals())
            for _ in range(80):
                self.assertIs(function(item, False, other), other)
                self.assertIs(function(item, True, other), item.value)
            with self.assertRaises(AttributeError):
                function(object(), False, other)

    def test_invalid_constant_slot_map_is_refused(self):
        # A real compiled image supplies the hidden slot identities. Replacing
        # constants must not turn an invalid slot index into a parameter read.
        def constant():
            return "a constant value"

        code = constant.__code__
        if not code.co_constslots:
            self.skipTest("compiled image has no constant slots")
        table = bytearray(code.co_constslots)
        struct.pack_into("<I", table, 4, len(code.co_consts))
        for route in (construct, lambda co, **kw: co.replace(**kw)):
            with self.subTest(route=route):
                with self.assertRaises(ValueError):
                    route(code, co_constslots=bytes(table))

    def test_required_keyword_binding_precedes_body(self):
        calls = []

        class Item:
            @property
            def value(self):
                calls.append("read")
                return self

        def required(item, *, keyword):
            return item.value

        item = Item()
        for code in public_routes(required.__code__):
            function = types.FunctionType(code, globals())
            for _ in range(30):
                with self.assertRaises(TypeError):
                    function(item)
            self.assertEqual(calls, [])
            self.assertIs(function(item, keyword=None), item)
            self.assertEqual(calls, ["read"])
            calls.clear()

    def test_default_keyword_and_closure_calls_keep_binding_semantics(self):
        sentinel, other = object(), object()
        original = sentinel

        def default(value=sentinel):
            return value

        def closed():
            return sentinel

        for _ in range(80):
            self.assertIs(default(), sentinel)
            self.assertIs(default(other), other)
            self.assertIs(default(value=other), other)
            self.assertIs(closed(), sentinel)
        sentinel = other
        self.assertIs(default(), original)
        self.assertIs(closed(), other)


if __name__ == "__main__":
    unittest.main()
