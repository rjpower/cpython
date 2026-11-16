"""Complete small Python calls retain ordinary values and callback control."""

import struct
import sys
import types
import unittest

from test import support
from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD + 12


def _function_factory():
    def function():
        pass
    return function


def versioned_function(code, namespace):
    # MAKE_FUNCTION assigns a version; FunctionType itself deliberately does not.
    factory = _function_factory.__code__
    constants = tuple(code if isinstance(value, types.CodeType) else value
                      for value in factory.co_consts)
    return types.FunctionType(factory.replace(co_consts=constants), namespace)()


def fresh(function, namespace=None):
    return versioned_function(function.__code__.replace(),
                              function.__globals__ if namespace is None else namespace)


def warm_reads(function, *cases):
    # Nomination is cold: establish each callee read before warming its caller.
    for _ in range(ROUNDS):
        for arguments in cases:
            function(*arguments)


def summary_handlers(function):
    return [row[0] for row in _testinternalcapi.get_ir(function.__code__, True)
            if "PY_SUMMARY" in row[0]]


@unittest.skipIf(support.Py_GIL_DISABLED, "summary admission requires the GIL")
class CallSummaryTests(unittest.TestCase):
    def test_public_scratch_and_virtual_hole_recipients(self):
        def identity(value): return value
        def call(function, value): return function(value)
        for recipient in ("fresh", "self_hole"):
            with self.subTest(recipient=recipient):
                code = call.__code__
                rows = _testinternalcapi.get_ir(code)
                call_site = next(i for i, row in enumerate(rows) if row[0] == "CALL_NO_SELF")
                return_site = next(i for i, row in enumerate(rows)
                                   if row[0] in ("RETURN_VALUE", "RETURN_VALUE_EMPTY"))
                self.assertEqual(rows[return_site][1], rows[call_site][1])
                destination = (code.co_nlocals + code.co_stacksize
                               if recipient == "fresh" else rows[call_site][2] + 1)
                self.assertNotEqual(destination, rows[call_site][2])
                words = list(struct.unpack(f"<{len(code.co_code) // 8}Q", code.co_code))
                for site in (call_site, return_site):
                    words[site] = (words[site] & ~(0xfff << 16)) | (destination << 16)
                changed = code.replace(
                    co_code=struct.pack(f"<{len(words)}Q", *words),
                    co_stacksize=code.co_stacksize + 1,
                    co_linetable=b"", co_exceptiontable=b"")
                invoke = versioned_function(changed, globals())
                target = fresh(identity)
                value = object()
                for _ in range(ROUNDS * 3):
                    self.assertIs(invoke(target, value), value)
                self.assertTrue(summary_handlers(invoke))
                self.assertIs(invoke(target, value), value)

    def test_scalar_arities_and_present_self(self):
        def zero(): return "summary constant"
        def one(a): return a
        def two(a, b): return b
        def three(a, b, c): return c
        def call0(f): return f()
        def call1(f): return f(11)
        def call2(f): return f(11, 12)
        def call3(f): return f(11, 12, 13)
        for arity, target, invoke, expected in (
            (0, zero, call0, "summary constant"), (1, one, call1, 11),
            (2, two, call2, 12), (3, three, call3, 13),
        ):
            with self.subTest(arity=arity):
                target, invoke = fresh(target), fresh(invoke)
                for _ in range(ROUNDS * 2):
                    self.assertEqual(invoke(target), expected)
                self.assertTrue(summary_handlers(invoke))
        class Methods:
            def zero(self): return self
            def one(self, a): return a
            def two(self, a, b): return b
        def method0(obj): return obj.zero()
        def method1(obj): return obj.one(11)
        def method2(obj): return obj.two(11, 12)
        obj = Methods()
        for arity, invoke, expected in ((0, method0, obj), (1, method1, 11), (2, method2, 12)):
            with self.subTest(self_arity=arity):
                invoke = fresh(invoke)
                for _ in range(ROUNDS * 2):
                    self.assertEqual(invoke(obj), expected)
                self.assertTrue(summary_handlers(invoke))

    def test_projection_and_both_select_arms_keep_actual_values(self):
        class Node:
            __slots__ = ("flag", "left", "right")
        node = Node()
        node.flag, node.left, node.right = True, object(), object()
        def projection(obj): return obj.left
        def choose(obj): return obj.left if obj.flag else obj.right
        def call(f, obj): return f(obj)
        for target in (projection, choose):
            target = fresh(target)
            for flag in (False, True):
                node.flag = flag
                warm_reads(target, (node,))
            invoke = fresh(call)
            for i in range(ROUNDS * 4):
                node.flag = bool(i & 1)
                expected = node.left if target.__name__ == "projection" or node.flag else node.right
                self.assertIs(invoke(target, node), expected)
            self.assertTrue(summary_handlers(invoke))
            for flag in (False, True):
                node.flag = flag
                expected = node.left if target.__name__ == "projection" or flag else node.right
                self.assertIs(invoke(target, node), expected)
            # A truth conversion is an ordinary-provider miss, never a
            # speculative callback followed by replay.
            events = []
            class Truth:
                def __bool__(self):
                    events.append("truth")
                    return True
            if target.__name__ == "choose":
                node.flag = Truth()
                self.assertIs(invoke(target, node), node.left)
                self.assertEqual(events, ["truth"])

    def test_primitive_comparison_and_custom_equality(self):
        class Node:
            __slots__ = ("left", "right")
        node = Node()
        node.left, node.right = 3, 5
        def less(obj): return obj.left < obj.right
        def equal(obj): return obj.left == obj.right
        def call(f, obj): return f(obj)
        for target in (less, equal):
            target = fresh(target)
            warm_reads(target, (node,))
            invoke = fresh(call)
            for _ in range(ROUNDS * 3):
                self.assertIs(invoke(target, node), target(node))
            self.assertTrue(summary_handlers(invoke))
            if target.__name__ == "less":
                node.left, node.right = 7, 5
                self.assertIs(invoke(target, node), False)
                node.left = 3
            else:
                events = []
                class Custom:
                    def __eq__(self, other):
                        events.append("equal")
                        return True
                node.left = node.right = Custom()
                self.assertIs(invoke(target, node), True)
                self.assertEqual(events, ["equal"])

    def test_short_circuit_keeps_the_actual_rhs(self):
        class Node:
            __slots__ = ("flag", "right")
        node = Node()
        node.right = object()
        def conjunction(obj): return obj.flag and obj.right
        def disjunction(obj): return obj.flag or obj.right
        def call(f, obj): return f(obj)
        for target in (conjunction, disjunction):
            target = fresh(target)
            for flag in (False, True):
                node.flag = flag
                warm_reads(target, (node,))
            invoke = fresh(call)
            for i in range(ROUNDS * 4):
                node.flag = bool(i & 1)
                self.assertIs(invoke(target, node), target(node))
            self.assertTrue(summary_handlers(invoke))
            for flag in (False, True):
                node.flag = flag
                self.assertIs(invoke(target, node), target(node))

    def test_adaptive_revisit_and_nonparticipant_bindings(self):
        class Node:
            __slots__ = ("value",)
        node = Node()
        node.value = object()
        def project(obj): return obj.value
        def other(obj): return 77
        def call(f, obj): return f(obj)
        project = fresh(project)
        warm_reads(project, (node,))
        invoke = fresh(call)
        for _ in range(ROUNDS * 3):
            self.assertIs(invoke(project, node), node.value)
        self.assertTrue(summary_handlers(invoke))
        self.assertEqual(invoke(other, node), 77)
        for _ in range(ROUNDS * 3):
            self.assertIs(invoke(project, node), node.value)
        self.assertTrue(summary_handlers(invoke))
        sentinel, replacement = object(), object()
        def defaults(obj, value=sentinel): return value
        self.assertIs(invoke(defaults, node), sentinel)
        defaults.__defaults__ = (replacement,)
        self.assertIs(invoke(defaults, node), replacement)
        def required(obj, *, keyword): return obj.value
        with self.assertRaises(TypeError):
            invoke(required, node)
        def closed(obj): return sentinel
        self.assertIs(invoke(closed, node), sentinel)
        class Bound:
            def project(self, obj): return obj.value
        self.assertIs(invoke(Bound().project, node), node.value)

    def test_entry_tools_and_low_recursion_keep_ordinary_behavior(self):
        class Node:
            __slots__ = ("value",)
        node = Node()
        node.value = object()
        def project(obj): return obj.value
        def call(f, obj): return f(obj)
        project = fresh(project)
        warm_reads(project, (node,))
        invoke = fresh(call)
        for _ in range(ROUNDS * 3):
            self.assertIs(invoke(project, node), node.value)
        self.assertTrue(summary_handlers(invoke))
        def descend():
            invoke(project, node)
            return descend()
        old_limit = sys.getrecursionlimit()
        try:
            sys.setrecursionlimit(200)
            with self.assertRaises(RecursionError):
                descend()
        finally:
            sys.setrecursionlimit(old_limit)
        self.assertIs(invoke(project, node), node.value)
        seen = []
        def profile(frame, event, arg):
            if event == "call" and frame.f_code is project.__code__:
                seen.append("call")
        old_profile = sys.getprofile()
        try:
            sys.setprofile(profile)
            self.assertIs(invoke(project, node), node.value)
        finally:
            sys.setprofile(old_profile)
        self.assertEqual(seen, ["call"])
        monitor = sys.monitoring
        tool = monitor.DEBUGGER_ID
        monitor.use_tool_id(tool, "summary-entry")
        try:
            monitor.register_callback(tool, monitor.events.PY_START,
                                      lambda code, offset: seen.append("start"))
            monitor.set_local_events(tool, project.__code__, monitor.events.PY_START)
            self.assertIs(invoke(project, node), node.value)
        finally:
            monitor.set_local_events(tool, project.__code__, 0)
            monitor.register_callback(tool, monitor.events.PY_START, None)
            monitor.free_tool_id(tool)
        self.assertEqual(seen, ["call", "start"])

    def test_missing_and_custom_attribute_execute_once(self):
        class Node:
            __slots__ = ("value",)
        node = Node()
        node.value = object()
        def project(obj): return obj.value
        def call(f, obj): return f(obj)
        project = fresh(project)
        warm_reads(project, (node,))
        invoke = fresh(call)
        for _ in range(ROUNDS * 3):
            self.assertIs(invoke(project, node), node.value)
        self.assertTrue(summary_handlers(invoke))
        events = []
        class Custom:
            @property
            def value(self):
                events.append("property")
                return 23
        self.assertEqual(invoke(project, Custom()), 23)
        self.assertEqual(events, ["property"])
        del node.value
        with self.assertRaises(AttributeError):
            invoke(project, node)
        node.value = 24
        self.assertEqual(invoke(project, node), 24)

    def test_current_function_globals_and_code_replacement(self):
        def load(): return TOKEN
        def call(f): return f()
        code = load.__code__.replace()
        first, second = object(), object()
        globals1, globals2 = {"TOKEN": first}, {"TOKEN": second}
        a = versioned_function(code, globals1)
        b = versioned_function(code, globals2)
        self.assertIs(a.__code__, b.__code__)
        warm_reads(a, ())
        invoke = fresh(call)
        for _ in range(ROUNDS * 3):
            self.assertIs(invoke(a), first)
        self.assertTrue(summary_handlers(invoke))
        self.assertIs(invoke(b), second)
        globals2["TOKEN"] = first
        self.assertIs(invoke(b), first)
        unversioned = types.FunctionType(code, globals2)
        self.assertIs(invoke(unversioned), first)
        def replacement(): return 79
        b.__code__ = replacement.__code__
        self.assertEqual(invoke(b), 79)
        self.assertIs(invoke(a), first)

    def test_unused_input_finalizer_installs_profile_after_body(self):
        events = []
        armed = False
        class Node:
            __slots__ = ("value",)
        node = Node()
        node.value = object()
        def profile(frame, event, arg):
            if event == "return" and frame.f_code is invoke.__code__:
                events.append(("return", arg))
        class Unused:
            def __del__(self):
                if armed:
                    events.append("retire")
                    sys.setprofile(profile)
        def make(): return Unused()
        def project(obj, unused): return obj.value
        def call(f, obj, factory): return f(obj, factory())
        project = fresh(project)
        warm_reads(project, (node, None))
        invoke = fresh(call)
        for _ in range(ROUNDS * 3):
            self.assertIs(invoke(project, node, make), node.value)
        self.assertTrue(summary_handlers(invoke))
        old = sys.getprofile()
        armed = True
        try:
            self.assertIs(invoke(project, node, make), node.value)
        finally:
            sys.setprofile(old)
        self.assertEqual(events, ["retire", ("return", node.value)])

    def test_retirement_callback_redirects_discarded_call(self):
        armed = False
        attempted = []
        observed_codes = []
        rejected = []
        redirected = []
        parent = None
        def trace(frame, event, arg):
            if armed and event == "line" and frame.f_code is Unused.__del__.__code__ and not attempted:
                attempted.append(True)
                observed_codes.append(parent.f_code)
                try:
                    parent.f_lineno = invoke.__code__.co_firstlineno + 4
                except ValueError as error:
                    rejected.append((type(error), str(error)))
                else:
                    redirected.append(True)
            return trace
        class Unused:
            def __del__(self):
                nonlocal parent
                if armed:
                    parent = sys._getframe(1)
                    parent.f_trace = trace
                    sys._getframe().f_trace = trace
                    sys.settrace(trace)
                    pass
        def make(): return Unused()
        def ignore(unused): return "ignored summary result"
        def call(f, factory, ordinary):
            f(factory())
            if ordinary:
                return "ordinary"
            return "redirected"
        ignore, invoke = fresh(ignore), fresh(call)
        for _ in range(ROUNDS * 3):
            self.assertEqual(invoke(ignore, make, True), "ordinary")
        self.assertTrue(summary_handlers(invoke))
        old = sys.gettrace()
        armed = True
        try:
            result = invoke(ignore, make, True)
        finally:
            sys.settrace(old)
            parent = None
        self.assertEqual(attempted, [True])
        self.assertEqual(len(observed_codes), 1)
        self.assertIs(observed_codes[0], invoke.__code__)
        # An external finalizer ancestor is an unsupported jump boundary in
        # the ordinary interpreter too. A selected head does not prove a hit.
        if rejected:
            self.assertEqual(rejected, [(ValueError,
                "jump requires an unsupported active call recipe")])
            self.assertEqual(redirected, [])
            self.assertEqual(result, "ordinary")
        else:
            self.assertEqual(redirected, [True])
            self.assertEqual(result, "redirected")


if __name__ == "__main__":
    unittest.main()
