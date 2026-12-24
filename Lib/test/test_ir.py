"""Tests for the register IR (Include/internal/pycore_ir.h) that the
assembler (Python/assemble.c) emits."""

from test.support import ir_dis as dis
import dis as stack_dis
import gc
import io
import math
import sys
import types
import unittest
import warnings
import weakref
import _opcode
from test import support
from test.support import import_helper
from test.support.bytecode_helper import AssemblerTestCase
from test.support.ir_dis import IRCode

_testinternalcapi = import_helper.import_module("_testinternalcapi")
get_ir = _testinternalcapi.get_ir

# The enums that the register instruction families declare, by name
ENUMS = _testinternalcapi.declared_enums()
# The modes of a BranchTruth word: the jump on false or true, which drops the
# tested value, and the jump on false or true that keeps it
JUMP_IF_FALSE, JUMP_IF_TRUE, KEEP_IF_FALSE, KEEP_IF_TRUE = (
    ENUMS["BranchMode"].index(name) for name in (
        "BRANCH_IF_FALSE", "BRANCH_IF_TRUE",
        "BRANCH_KEEP_IF_FALSE", "BRANCH_KEEP_IF_TRUE"))


# The ids of an IntrinsicPair.Attr word
INTRINSIC_GETATTR = ENUMS["IntrinsicId"].index("INTRINSIC_GETATTR")
INTRINSIC_SETATTR = ENUMS["IntrinsicId"].index("INTRINSIC_SETATTR")


def origins(func):
    """The stack instruction that each word of func was lowered from"""
    return [dis.origin_opcode(func, word) for word in dis.get_instructions(func)]


def modes(func):
    """The mode of each BranchTruth word of func"""
    return [word.get("mode") for word in dis.get_instructions(func)
            if word.family == "BranchTruth"]


# The free-threaded build does not specialise the IR.
SPECIALIZES = not support.Py_GIL_DISABLED
# Include/internal/pycore_ir.h
IR_MAX_SLOTS = 4095
IR_FIELD_MAX = 4095
IR_MAX_FORWARD = 2047


def handlers(func):
    """The handlers of the executing copy of func's code, as declared"""
    return [dis.declared_arm(word[0]) for word in get_ir(func.__code__, True)]


def nlocalsplus(func):
    "The slots before the first temporary: locals, constants and the discard slot"
    return IRCode(func.__code__).nfixed


def make_function(source, name="f"):
    namespace = {}
    exec(source, namespace)
    return namespace[name]


def trace(func, *args, opcodes=False):
    """Run func under sys.settrace(): its result and its (event, f_lasti,
    f_lineno) for the events of func's own frame."""
    events = []

    def tracer(frame, event, arg):
        frame.f_trace_opcodes = opcodes
        if frame.f_code is func.__code__:
            events.append((event, frame.f_lasti, frame.f_lineno))
        return tracer

    sys.settrace(tracer)
    try:
        result = func(*args)
    finally:
        sys.settrace(None)
    return result, events


# The attributes are instance attributes, whose loads specialise.  A class
# attribute holding an inline int is classified INLINE_VALUE and its load
# stays generic (Python/specialize.c).
class C:
    def __init__(self):
        self.attr = 5


class AssemblerTest(unittest.TestCase):

    def check_offsets(self, func):
        # An instruction per head word, at the word's index, followed by
        # the instruction's operand words, and line ranges that cover the
        # words
        ir = IRCode(func.__code__)
        nwords = len(ir.co_code) // 8
        self.assertEqual(len(get_ir(func.__code__)), nwords)
        covered = [offset for instr in dis.get_instructions(func)
                   for offset in range(instr.offset, instr.offset + instr.length)]
        self.assertEqual(covered, list(range(nwords)))
        ranges = [(start, end) for start, end, _ in ir.co_lines()]
        self.assertEqual(ranges[0][0], 0)
        self.assertEqual(ranges[-1][1], nwords)

    def test_offsets(self):
        def f(a, b):
            for x in a:
                if x > b:
                    return x * 2
            return None
        self.check_offsets(f)

    def test_stack_slots(self):
        # The temporary at depth d lives in slot nlocalsplus + d
        def f(a, b):
            return a.x in b.y
        base = nlocalsplus(f)
        contains = [instr for instr in dis.get_instructions(f)
                    if instr.family == "Contains"][0]
        self.assertEqual(contains.dst, base)
        self.assertEqual(contains.srcs, (base, base + 1))
        o = types.SimpleNamespace(x=1, y=[1])
        self.assertTrue(f(o, o))

    def test_borrowed_load_folds(self):
        # The load of the owner has no word: LOAD_ATTR reads the local
        def f(o):
            return o.attr
        ir = get_ir(f.__code__)
        self.assertNotIn("LocalRead.Bound", [word[0] for word in ir])
        attr = [word for word in ir if word[0] == "GetAttr.Generic"][0]
        self.assertEqual(attr[1], nlocalsplus(f))
        self.assertEqual(attr[2], 0)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), 5)
        if SPECIALIZES:
            self.assertNotIn("GetAttr.Generic", handlers(f))
        # The words of the code object stay as the compiler emitted them
        self.assertEqual(get_ir(f.__code__), ir)

    @support.requires_refcounting
    def test_specialized_attribute_result_survives_receiver_retirement(self):
        events = []
        references = []
        observe = False

        class Payload:
            pass

        class Old:
            def __del__(self):
                if observe:
                    frame = sys._getframe(1)
                    events.append(("old", frame.f_locals["result"] is references[-1]()))

        def retire_receiver():
            if observe:
                frame = sys._getframe(2)
                old_is_visible = isinstance(frame.f_locals.get("result"), Old)
                gc.collect()
                events.append(("receiver", old_is_visible, references[-1]() is not None))

        class Slotted:
            __slots__ = ("value",)

            def __del__(self):
                retire_receiver()

        class Shaped:
            def __del__(self):
                retire_receiver()

        def factory(cls):
            owner = cls()
            owner.value = Payload()
            references.append(weakref.ref(owner.value))
            return owner

        for cls, expected_handler in ((Slotted, "GetAttr.ValueSlot"),
                                      (Shaped, "GetAttr.Shape")):
            for local in (False, True):
                with self.subTest(cls=cls.__name__, local=local):
                    if local:
                        read = make_function(
                            "def f(factory, cls, Old):\n"
                            "    result = Old()\n"
                            "    result = factory(cls).value\n"
                            "    return result\n")
                    else:
                        read = make_function(
                            "def f(factory, cls, Old):\n"
                            "    return factory(cls).value\n")
                    attr = next(word for word in get_ir(read.__code__)
                                if word[0] == "GetAttr.Generic")
                    if local:
                        self.assertLess(attr[1], nlocalsplus(read))
                    else:
                        self.assertGreaterEqual(attr[1], nlocalsplus(read))
                    for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
                        read(factory, cls, Old)
                    if SPECIALIZES:
                        self.assertIn(expected_handler, handlers(read))
                    events.clear()
                    observe = True
                    try:
                        result = read(factory, cls, Old)
                    finally:
                        observe = False
                    if SPECIALIZES:
                        self.assertIn(expected_handler, handlers(read))
                    self.assertIs(result, references[-1]())
                    # CPython 3.16 semantics: the temporary receiver retires
                    # before the loaded attribute overwrites the folded local,
                    # so the receiver's finalizer still sees Old in the local
                    # (while the result stays alive), and Old's finalizer sees
                    # the newly stored result.
                    self.assertEqual(events, [("receiver", local, True)] +
                                     ([("old", True)] if local else []))
                    del result
                    self.assertIsNone(references[-1]())
                    references.clear()

    def test_shape_result_value_categories(self):
        class IntSubclass(int):
            pass

        class FloatSubclass(float):
            pass

        class Shaped:
            pass

        values = (42, 1.25, 0.0, -0.0, float("nan"), 1 << 100, IntSubclass(42),
                  FloatSubclass(1.25), None, object())
        for value in values:
            for local in (False, True):
                with self.subTest(value=value, local=local):
                    source = ("def f(owner):\n"
                              + ("    result = owner.value\n    return result\n"
                                 if local else "    return owner.value\n"))
                    read = make_function(source)
                    owner = Shaped()
                    owner.value = value
                    for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
                        result = read(owner)
                        if type(value) is float and math.isnan(value):
                            self.assertTrue(math.isnan(result))
                        else:
                            self.assertEqual(result, value)
                        if type(value) is float and value == 0.0:
                            self.assertEqual(math.copysign(1.0, result),
                                             math.copysign(1.0, value))
                        self.assertIs(type(result), type(value))
                        if type(value) not in (int, float):
                            self.assertIs(result, value)
                    if SPECIALIZES:
                        expected = ("GetAttr.Shape" if local else
                                    "GetAttr.Shape")
                        self.assertIn(expected, handlers(read))
                    attr = next(word for word in get_ir(read.__code__)
                                if word[0] == "GetAttr.Generic")
                    self.assertEqual(attr[1] < nlocalsplus(read), local)

    @support.requires_refcounting
    def test_shape_receiver_replaces_folded_local(self):
        events = []
        references = []
        observe = False

        class Payload:
            pass

        class Old:
            def __del__(self):
                if observe:
                    events.append("old")

        class Sentinel:
            def __del__(self):
                if observe:
                    events.append("sentinel")

        class Shaped:
            def __del__(self):
                if observe:
                    frame = sys._getframe(1)
                    events.append(("receiver", type(frame.f_locals["result"]).__name__))
                    frame.f_locals["result"] = Sentinel()

        def factory():
            owner = Shaped()
            owner.value = Payload()
            references.append(weakref.ref(owner.value))
            return owner

        read = make_function("def f(factory, Old):\n"
                             "    result = Old()\n"
                             "    result = factory().value\n"
                             "    return result\n")
        attr = next(word for word in get_ir(read.__code__)
                    if word[0] == "GetAttr.Generic")
        self.assertLess(attr[1], nlocalsplus(read))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            read(factory, Old)
        if SPECIALIZES:
            self.assertIn("GetAttr.Shape", handlers(read))
        observe = True
        try:
            result = read(factory, Old)
        finally:
            observe = False
        # CPython 3.16 semantics: the temporary receiver retires before the
        # loaded attribute is stored into the local, so its finalizer observes
        # Old and installs Sentinel, which is then overwritten by Payload.
        self.assertIsInstance(result, Payload)
        self.assertIs(references[-1](), result)
        self.assertEqual(events, [("receiver", "Old"), "sentinel", "old"])

    def test_deopt_after_borrowing_a_local(self):
        # A deoptimising LOAD_ATTR must preserve the local's owner.
        def f(o):
            try:
                return o.attr
            except AttributeError:
                return None
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), 5)
        if SPECIALIZES:
            self.assertNotIn("GetAttr.Generic", handlers(f))
        for _ in range(3):
            self.assertIsNone(f(object()))

    def test_exception_from_a_pushed_frame(self):
        # The property arm pushes the frame of the getter.  When the getter
        # raises, the unwinding of f looks up the word of LOAD_ATTR in the
        # exception table.
        class P:
            @property
            def attr(self):
                raise AttributeError

        def f(o):
            try:
                return o.attr
            except AttributeError:
                return "caught"
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(f(P()), "caught")
        if SPECIALIZES:
            self.assertIn("GetAttr.Property", handlers(f))

    def test_line_events(self):
        def f(o):
            x = 1
            return o.attr
        self.assertEqual(f(C()), 5)
        result, events = trace(f, C())
        self.assertEqual(result, 5)
        line = f.__code__.co_firstlineno
        self.assertEqual([e[2] for e in events if e[0] == "line"],
                         [line + 1, line + 2])
        # The next RESUME removes the instrumentation
        self.assertEqual(f(C()), 5)
        self.assertNotIn("INSTRUMENTED_LINE", handlers(f))

    def test_opcode_events(self):
        # One event per instruction after the first RESUME, at its byte offset
        # in the stack bytecode; the folded load of the owner has none
        def f(o):
            return o.attr
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), 5)
        result, events = trace(f, C(), opcodes=True)
        self.assertEqual(result, 5)
        lasti = [i.offset for i in stack_dis.get_instructions(f)
                 if i.opname not in ("RESUME", "LOAD_FAST_BORROW")]
        self.assertEqual([e[1] for e in events if e[0] == "opcode"], lasti)
        self.assertEqual(f(C()), 5)

    @unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
    def test_bool_branch_source_boundary_observation(self):
        def f(flag, enable):
            enable()
            value = 4
            if flag:
                return 1
            try:
                value = 2
            except RuntimeError:
                value = 3
            return value

        def noop():
            pass

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 10):
            self.assertEqual(f(False, noop), 2)
        self.assertEqual(f(True, noop), 1)
        self.assertIn("BranchTruth.Bool_BRANCH_IF_FALSE", handlers(f))
        instructions = list(dis.get_instructions(f))
        self.assertNotIn("NOP", origins(f))
        source_line = f.__code__.co_firstlineno + 5  # try:
        self.assertEqual(f(False, noop), 2)

        events = []
        def tracer(frame, event, arg):
            if frame.f_code is f.__code__:
                frame.f_trace_opcodes = True
                events.append((event, frame.f_lasti, frame.f_lineno))
            return tracer

        def enable():
            frame = sys._getframe(1)
            frame.f_trace = tracer
            frame.f_trace_opcodes = True
            sys.settrace(tracer)

        try:
            self.assertEqual(f(False, enable), 2)
        finally:
            sys.settrace(None)

        def jump(frame, event, arg):
            if (frame.f_code is f.__code__ and event == "line" and
                    frame.f_lineno == source_line):
                frame.f_lineno = f.__code__.co_firstlineno + 9
            return jump

        sys.settrace(jump)
        try:
            self.assertEqual(f(False, noop), 4)
        finally:
            sys.settrace(None)

        mon = sys.monitoring
        tool = mon.DEBUGGER_ID
        seen = []
        mon.use_tool_id(tool, "test_ir_source")
        try:
            for event in (mon.events.BRANCH_LEFT, mon.events.BRANCH_RIGHT):
                mon.register_callback(tool, event,
                    lambda code, src, dst: seen.append((src, dst)))
            mon.set_local_events(tool, f.__code__,
                                 mon.events.BRANCH_LEFT | mon.events.BRANCH_RIGHT)
            self.assertEqual(f(False, noop), 2)
            self.assertEqual(f(True, noop), 1)
        finally:
            mon.set_local_events(tool, f.__code__, 0)
            mon.free_tool_id(tool)
        self.assertGreaterEqual(len({dst for _, dst in seen}), 2)
        self.assertIn(source_line,
                      [line for event, _, line in events if event == "line"])
        # Opcode events are at byte offsets of the stack bytecode
        self.assertTrue({offset for event, offset, _ in events if event == "opcode"}
                        <= {i.offset for i in stack_dis.get_instructions(f)})

        def raising(frame, event, arg):
            if (frame.f_code is f.__code__ and event == "line" and
                    frame.f_lineno == source_line):
                raise LookupError("source boundary observer")
            frame.f_trace_opcodes = True
            return raising

        sys.settrace(raising)
        try:
            with self.assertRaisesRegex(LookupError, "source boundary observer"):
                f(False, noop)
        finally:
            sys.settrace(None)

    def test_frames_when_instrumented(self):
        # Frames that are in the code when instrumentation rewrites its
        # executing copy go on in it: a suspended generator, and a frame in
        # a call that turns on opcode events for it and raises.
        def gen(o):
            yield o.attr
            yield o.attr

        def enable_and_raise():
            frame = sys._getframe(1)
            frame.f_trace = lambda *args: None
            frame.f_trace_opcodes = True
            raise ValueError

        def f(o):
            x = o.attr
            try:
                enable_and_raise()
            except ValueError:
                pass
            return x + o.attr

        g = gen(C())
        self.assertEqual(next(g), 5)
        sys.settrace(lambda *args: None)
        try:
            self.assertEqual(f(C()), 10)
            g.gi_frame.f_trace_opcodes = True
            g.gi_frame.f_trace = lambda *args: None
            self.assertEqual(next(g), 5)
        finally:
            sys.settrace(None)
        with self.assertRaises(StopIteration):
            next(g)

    @unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
    @unittest.skip("ForIter.Generator returns with the generator arms (SY)")
    def test_yield_to_each_kind_of_resumer(self):
        # A yield returns past the instruction that resumed the generator:
        # FOR_ITER_GEN, a send or the trampoline of a C-level next().  One
        # generator alternates between all three.
        def counter():
            n = 0
            while True:
                n += 1
                yield n

        def delegate(g):
            yield from g

        def f(g, d, rounds):
            seen = []
            for n in g:
                seen += [n, next(g), next(d)]
                if len(seen) >= 3 * rounds:
                    return seen

        rounds = 2 * _testinternalcapi.SPECIALIZATION_THRESHOLD
        g = counter()
        self.assertEqual(f(g, delegate(g), rounds),
                         list(range(1, 3 * rounds + 1)))
        self.assertIn("FOR_ITER_GEN", handlers(f))
        self.assertIn("Send.Generic", handlers(delegate))

    @unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
    def test_compare_and_branch(self):
        # A specialised compare and the jump that consumes its result are
        # one word.
        source = ("def f(xs, y):\n"
                  "    n = 0\n"
                  "    for x in xs:\n"
                  "        if x == y or y == x:\n"
                  "            n += 1\n"
                  "        if x != y:\n"
                  "            n += 10\n"
                  "    return n\n")
        cases = (([1, 2, 3], 2, "TestBranch.Int"),
                 ([1.5, 2.5], 2.5, "TestBranch.Float"),
                 (["a", "b"], "b", "TestBranch.Str"))
        for xs, y, handler in cases:
            with self.subTest(handler=handler):
                f = make_function(source)
                xs = xs * _testinternalcapi.SPECIALIZATION_THRESHOLD
                expected = xs.count(y) + 10 * (len(xs) - xs.count(y))
                self.assertEqual(f(xs, y), expected)
                ir = handlers(f)
                # An arm per test: two equalities and one inequality
                self.assertEqual(ir.count(f"{handler}_TEST_EQ"), 2)
                self.assertEqual(ir.count(f"{handler}_TEST_NE"), 1)
                self.assertFalse([h for h in ir if h.startswith("BranchTruth.Bool")])
                self.assertEqual(f(xs, y), expected)
                # Operands of another type deoptimise the compare
                self.assertEqual(f([None, y], y), 11)
                self.assertEqual(f(xs, y), expected)

    @unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
    def test_branch_events_of_a_specialised_compare(self):
        def f(xs):
            n = 0
            for x in xs:
                if x < 2:
                    n += 1
            return n

        xs = [1, 2, 3] * _testinternalcapi.SPECIALIZATION_THRESHOLD
        self.assertEqual(f(xs), len(xs) // 3)
        self.assertIn("TestBranch.Int_TEST_LT", handlers(f))
        jump = [instr for instr in dis.get_instructions(f)
                if instr.family == "TestBranch"][0]
        if_true = bool(jump.get("sense"))
        # The event is at the stack bytecode's jump, which the word has
        # with the compare
        source = [instr.offset for instr in stack_dis.get_instructions(f)
                  if instr.opname.startswith("POP_JUMP_IF")][0]
        xs = [1, 2, 3] * 100
        expected = ["right" if (x < 2) == if_true else "left" for x in xs]
        events = []
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID
        sys.monitoring.use_tool_id(tool, "test_ir")
        try:
            for event, name in ((E.BRANCH_LEFT, "left"),
                                (E.BRANCH_RIGHT, "right")):
                sys.monitoring.register_callback(
                    tool, event,
                    lambda code, src, dst, name=name:
                        events.append(name) if src == source else None)
            sys.monitoring.set_local_events(tool, f.__code__,
                                            E.BRANCH_LEFT | E.BRANCH_RIGHT)
            self.assertEqual(f(xs), len(xs) // 3)
            ir = handlers(f)
            observed = _testinternalcapi.code_is_observed(f.__code__)
        finally:
            sys.monitoring.set_local_events(tool, f.__code__, 0)
            sys.monitoring.free_tool_id(tool)
        self.assertEqual(events, expected)
        # The code runs in the observing evaluator, which runs TestBranch's
        # observer for the word; the word keeps its specialisation
        self.assertTrue(observed)
        self.assertTrue(any(h.startswith("TestBranch.Int") for h in ir), ir)
        self.assertEqual(f(xs), len(xs) // 3)

    def test_f_lasti(self):
        def f():
            return sys._getframe().f_lasti
        # f_lasti is a byte offset into the stack bytecode
        load_attr = [instr for instr in stack_dis.get_instructions(f)
                     if instr.argval == "f_lasti"]
        self.assertEqual(f(), load_attr[0].offset)

    def test_many_constants(self):
        # Constant indices beyond 255 fit in a field: no EXTENDED_ARG
        n = 300
        source = "def f():\n" + "".join(f"    a = {i}.5\n" for i in range(n))
        f = make_function(source)
        self.assertNotIn("EXTENDED_ARG", [word[0] for word in get_ir(f.__code__)])
        _, events = trace(f)
        self.assertEqual([e[2] for e in events if e[0] == "line"],
                         list(range(2, n + 2)))
        self.check_offsets(f)

    def test_wide_operands(self):
        # Constant indices beyond 4095 take the 24-bit field CD, and a name
        # index beyond 4095 of an instruction with an entry lives in the
        # entry.
        nconsts = 70_000
        nnames = 5_000
        source = ("def f(o):\n"
                  + "".join(f"    global g{i}\n" for i in range(nnames))
                  + "".join(f"    g{i} = 0\n" for i in range(nnames))
                  + "".join(f"    v = {i}.5\n" for i in range(nconsts))
                  + "    return v, o.attr\n")
        f = make_function(source)
        self.assertGreater(len(IRCode(f.__code__).co_code) // 8, 65535)
        self.assertGreater(f.__code__.co_names.index("attr"), IR_FIELD_MAX)
        ir = get_ir(f.__code__)
        # The last constant names its index through B and C
        index = [k for k, word in enumerate(ir) if word[0] == "Const.Pool"][-1]
        _, _, b, c, _ = ir[index]
        arg = f.__code__.co_consts.index(nconsts - 1 + 0.5)
        self.assertGreater(arg, IR_FIELD_MAX)
        self.assertEqual(c << 12 | b, arg)
        self.check_offsets(f)

        # The handlers that run the LOAD_ATTR: specialised, deoptimised and
        # instrumented
        class D:
            attr = 6
        last = nconsts - 1 + 0.5
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), (last, 5))
        if SPECIALIZES:
            self.assertNotIn("GetAttr.Generic", handlers(f))
        self.assertEqual(f(D()), (last, 6))
        lines = 0

        def tracer(frame, event, arg):
            nonlocal lines
            lines += event == "line"
            return tracer

        o = C()
        sys.settrace(tracer)
        try:
            result = f(o)
        finally:
            sys.settrace(None)
        self.assertEqual(result, (last, 5))
        self.assertEqual(lines, nnames + nconsts + 1)

    def test_slot_limit(self):
        # Locals, cells, free variables, the discard slot and the stack share
        # IR_MAX_SLOTS slots; code that needs more cannot be lowered, which
        # happens when it first runs.
        def make(nlocals):
            source = ("def f():\n"
                      + "".join(f"    v{i} = {i}\n" for i in range(nlocals))
                      + "    return [v0]\n")
            return make_function(source)
        # Slots other than the locals: the discard slot and the list's window
        fixed = IRCode(call_and_return(make(1))).nslots - 1
        f = make(IR_MAX_SLOTS - fixed)
        self.assertEqual(f(), [0])
        self.assertEqual(IRCode(f.__code__).nslots, IR_MAX_SLOTS)
        g = make(IR_MAX_SLOTS - fixed + 1)
        with self.assertRaisesRegex(RuntimeError, "needs .* slots"):
            g()

    def test_shared_feedback_entry(self):
        # The sites that get no entry (fb 0) share entry 0, a header: they
        # never specialise and keep running their generic handler, which
        # reads its operand from the word.  The entries go in source order,
        # in loops first, so the compare and contains sites at the end of
        # this function have none left.
        class O:
            def __init__(self):
                self.attr = 5
                self.other = 7
        nsites = 1000     # attribute entries are 48 bytes: 682 fit
        source = ("def f(o, n):\n"
                  + "".join(f"    x = o.attr\n" for i in range(nsites))
                  + "    return (o.attr - o.other, o.other // n,\n"
                  + "            o.attr < o.other, 5 in [o.attr])\n")
        f = make_function(source)
        expected = (-2, 3, True, True)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 4):
            self.assertEqual(f(O(), 2), expected)
        instrs = list(dis.get_instructions(f))
        compares = [i for i in instrs if i.family in ("Compare", "Contains")]
        self.assertEqual([i.fb for i in compares], [0, 0])
        load_attrs = [i for i in instrs if i.family in ("GetAttr", "GetMethod")]
        self.assertEqual(fb_position(f.__code__, load_attrs[0].fb), 2)
        self.assertEqual(fb_position(f.__code__, load_attrs[1].fb), 8)
        shared = [i for i in load_attrs if i.fb == 0]
        owned = [i for i in load_attrs if i.fb != 0]
        self.assertEqual(len(owned), 682)
        self.assertEqual(len(shared), nsites + 6 - len(owned))
        self.assertEqual({i.get("name") for i in shared}, {"attr", "other"})
        ir = handlers(f)
        self.assertEqual({ir[i.offset] for i in shared}, {"GetAttr.Generic"})
        if SPECIALIZES:
            self.assertNotEqual(ir[owned[0].offset], "GetAttr.Generic")
        # The binary operations, last in source order, have no entry left
        # and stay on the generic arm
        self.assertIn("Binary.Generic", ir)
        # Other operands take the generic paths, and many runs more change
        # nothing about the shared sites
        self.assertEqual(f(O(), 2.0), (-2, 3.0, True, True))
        with self.assertRaises(ZeroDivisionError):
            f(O(), 0)
        header = IRCode(f.__code__)._co_feedback[-16:-12]  # kind, state, counter
        self.assertEqual(header[:2], bytes([0, 4]))  # COUNTER, OFF
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 8):
            f(O(), 2)
        after = IRCode(f.__code__)._co_feedback[-16:-12]
        self.assertEqual(after[:2], header[:2])
        # The counter of entry 0 stays unreachable (backoff bits 7)
        self.assertEqual(after[2] & 7, 7)
        self.assertEqual({handlers(f)[i.offset] for i in shared}, {"GetAttr.Generic"})
        # The shared entry is the header and nothing else is written
        dis.dis(f, adaptive=True, show_caches=True, file=io.StringIO())
        fbinit = IRCode(f.__code__).co_fbinit
        self.assertLessEqual(int.from_bytes(fbinit[:4], sys.byteorder) & 0xFFFF,
                             4096)
        self.assertEqual(len(IRCode(f.__code__)._co_feedback),
                         (int.from_bytes(fbinit[:4], sys.byteorder) & 0xFFFF) * 8)

    def test_sizeof(self):
        # The first call makes the executing copy
        code = compile("x = [i for i in range(3)]", "<test>", "exec")
        before = sys.getsizeof(code)
        exec(code, {})
        self.assertGreater(sys.getsizeof(code), before)

    def test_loop_in_a_finally_copy_that_never_runs(self):
        # The stack code keeps the exceptional copy of a finally body whose
        # try body cannot raise; lowering needs consistent depths in it
        def f():
            try:
                pass
            finally:
                for value in range(3):
                    continue
            return value

        self.assertEqual(f(), 2)
        self.assertTrue(get_ir(f.__code__))

    def test_binary_op_handlers(self):
        # Every operation but addition and subscript is a Binary word, which
        # holds its operation in the operand word
        def f(a, b):
            a -= b
            return a - b, a * b
        ir = [word[0] for word in get_ir(f.__code__)]
        self.assertEqual(ir.count("Binary.Generic"), 3)
        self.assertEqual(f(7, 2), (3, 10))
        self.assertEqual(f(7.0, 2), (3.0, 10.0))
        self.assertEqual(origins(f).count("BINARY_OP"), 3)


def call_and_return(function):
    """The code of function, once it has run and so been lowered"""
    function()
    return function.__code__


def lower_all(code):
    """Lower code and the code objects it contains: the IR is built when code
    first runs or is asked for, not when it is compiled"""
    _testinternalcapi.get_ir(code)
    for const in code.co_consts:
        if isinstance(const, types.CodeType):
            lower_all(const)


def make_function_with_reach(source, reach, name="f"):
    """A function whose IR is lowered with jumps reaching `reach` words"""
    old = _testinternalcapi.set_ir_max_forward(reach)
    try:
        function = make_function(source, name)
        lower_all(function.__code__)
    finally:
        _testinternalcapi.set_ir_max_forward(old)
    return function


def relaxed_compile(source):
    """The namespace of source with every loop relaxed"""
    old = _testinternalcapi.set_ir_max_forward(0)
    try:
        namespace = {}
        exec(source, namespace)
        for value in namespace.values():
            if isinstance(value, types.FunctionType):
                lower_all(value.__code__)
    finally:
        _testinternalcapi.set_ir_max_forward(old)
    return namespace


class SlotLimitTest(unittest.TestCase):
    """Running out of slots is a SyntaxError naming the limit, when the code
    is lowered."""

    def test_too_many_temporaries(self):
        source = "def f(a, b, c, d):\n    return a + (b + (c + (d + a)))\n"
        old = _testinternalcapi.set_ir_max_slots(2)
        try:
            f = make_function(source)
            with self.assertRaisesRegex(SyntaxError,
                                        r"too many temporaries.*limit 2"):
                f(1, 2, 3, 4)
        finally:
            _testinternalcapi.set_ir_max_slots(old)
        self.assertEqual(f(1, 2, 3, 4), 11)

    def test_knob_range(self):
        for value in (-1, 4096):
            with self.assertRaises(ValueError):
                _testinternalcapi.set_ir_max_slots(value)


def fb_entries(code):
    """The (kind, unit, arg, units) of each entry of code's feedback table,
    entry 0 first, then the others in order of address"""
    fbinit = IRCode(code).co_fbinit
    return [(kind, unit, arg, units) for kind, arg, units, unit in
            ((*dis._feedback_entry(fbinit, u), u) for u in
             [dis._fb_unit((int.from_bytes(fbinit[i:i + 4],
                                           sys.byteorder) >> 16)
                            & IR_FIELD_MAX)
              for i in range(0, len(fbinit), 4)])]


def fb_position(code, fb):
    """The unit of the entry at unit fb counted from the start of the vector,
    as the assembler places the entries: the first follows entry 0's 2 units
    in the order of placement"""
    total = int.from_bytes(IRCode(code).co_fbinit[:4], sys.byteorder) & 0xFFFF
    return fb + total


COMPARE_OPS = ("<", "<=", "==", "!=", ">", ">=", "in", "not in")


class FeedbackLayoutTest(unittest.TestCase):
    """The feedback vector: 8-byte units, per-kind sizes, entry 0 a header,
    compare sites first, and the limits (Python/assemble.c)"""

    def test_layout(self):
        def f(o, n):
            pre = o.pre
            for i in range(n):
                if o.a < i and o.b in (1, 2):
                    o.c = o.a - i
            return o.a
        code = f.__code__
        entries = fb_entries(code)
        kinds = dis._FEEDBACK_KINDS
        self.assertEqual(entries[0][:2], (0, 0))
        self.assertEqual(entries[0][3], 2)
        # Entries are in order of address, without gaps, and end where entry
        # 0 begins; entry 0 gives the total
        total = int.from_bytes(IRCode(code).co_fbinit[:4], sys.byteorder) & 0xFFFF
        position = 2
        sizes = {"UNARY": (24,), "BINARY": (48,), "ATTR": (48,),
                 "GLOBAL": (32,), "CALL": (56,), "BRANCH": (16, 24),
                 "COMPARE": (24,), "CONTAINS": (24,)}
        for kind, unit, arg, units in entries[1:]:
            self.assertEqual(unit + total, position)
            self.assertIn(units * 8, sizes[kinds[kind]])
            position += units
        self.assertEqual(position, total)
        # The sites in the loop come first, in source order, then the others
        by_name = {}
        for instr in dis.get_instructions(f):
            by_name.setdefault(instr.family, []).append(instr.fb)
        c1, c2 = by_name["TestBranch"]
        pre, a1, b, a2 = by_name["GetAttr"][:4]
        after = by_name["GetAttr"][4]
        store = by_name["AttrWrite"][0]
        self.assertEqual(sorted([a1, c1, b, c2, a2, store]),
                         [a1, c1, b, c2, a2, store])
        self.assertLess(store, pre)
        self.assertLess(pre, after)
        o = types.SimpleNamespace(a=1, b=2, c=0, pre=0)
        self.assertEqual(f(o, 4), 1)
        self.assertEqual(len(IRCode(f.__code__)._co_feedback), total * 8)

    def test_loop_sites_before_others(self):
        # In a function, the sites inside a loop get entries before the sites
        # outside; in a module body no site is ranked as in a loop
        source = ("def f(o, n):\n"
                  "    x = o.a\n"
                  "    for i in range(n):\n"
                  "        y = o.b\n"
                  "    return o.c\n")
        f = make_function(source)
        attrs = [i for i in dis.get_instructions(f)
                 if i.family in ("GetAttr", "GetMethod")]
        self.assertEqual([i.get("name") for i in attrs], ["a", "b", "c"])
        self.assertLess(attrs[1].fb, attrs[0].fb)
        self.assertLess(attrs[0].fb, attrs[2].fb)
        module = compile("x = a.p\nfor i in range(3):\n    y = a.q\nz = a.r\n",
                         "<test>", "exec")
        attrs = [i for i in dis.get_instructions(module)
                 if i.family in ("GetAttr", "GetMethod")]
        self.assertEqual(sorted(i.fb for i in attrs), [i.fb for i in attrs])

    def test_loops_are_in_the_flow_graph(self):
        # The handler of a try in a loop is laid out after the function and
        # jumps back to the loop; the code after the loop is not in it
        def f(o, n):
            o.pre0
            for i in range(n):
                try:
                    o.inside
                except KeyError:
                    pass
            o.after
        fbs = {i.get("name"): i.fb for i in dis.get_instructions(f)
               if i.family in ("GetAttr", "GetMethod")}
        self.assertLess(fbs["inside"], fbs["pre0"])
        self.assertLess(fbs["pre0"], fbs["after"])

    def compare_source(self, ncopies, extra=""):
        lines = ["def f(a, b, c=None, d=None):", "    r = []", "    n = 0"]
        for i in range(ncopies):
            for op in COMPARE_OPS:
                lines.append(f"    r.append(a {op} b)")
                lines.append(f"    if a {op} b:")
                lines.append("        n += 1")
        lines.append(extra)
        lines.append("    return r, n")
        return "\n".join(lines) + "\n"

    def test_compare_sites_past_the_entry_limit(self):
        # The sites past the entries that fit share entry 0 and run the
        # generic arm, with the same result, whatever the operation and the
        # use of the result
        ncopies = 70
        f = make_function(self.compare_source(ncopies))
        nsites = ncopies * len(COMPARE_OPS) * 2
        instrs = list(dis.get_instructions(f))
        # The tests alone and the tests that a jump consumes
        tests = [i for i in instrs
                 if i.family in ("Compare", "Contains", "TestBranch")]
        self.assertEqual(len(tests), nsites)
        self.assertFalse([i for i in instrs if i.family == "IntrinsicPair"])
        owned = [i for i in tests if i.fb]
        self.assertTrue(0 < len(owned) < nsites)
        # Entries go in source order; the sites after them share entry 0
        self.assertEqual(owned, tests[:len(owned)])
        total = int.from_bytes(IRCode(f.__code__).co_fbinit[:4], sys.byteorder) & 0xFFFF
        self.assertLessEqual(total, 4096)

        import operator
        ops = {"<": operator.lt, "<=": operator.le, "==": operator.eq,
               "!=": operator.ne, ">": operator.gt, ">=": operator.ge,
               "in": lambda a, b: a in b, "not in": lambda a, b: a not in b}
        def expect(a, b):
            r, n = [], 0
            for _ in range(ncopies):
                for op in COMPARE_OPS:
                    v = ops[op](a, b)
                    r.append(v)
                    n += bool(v)
            return r, n
        for a, b in ((1, 2), (3, 3), (2.5, 1), ("a", "ab"), (1, [1, 2]),
                     (4, [1, 2]), (2, {2: 3})):
            try:
                want = expect(a, b)
            except TypeError:
                with self.assertRaises(TypeError):
                    f(a, b)
                continue
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
                self.assertEqual(f(a, b), want)

    def test_compare_error_at_an_intrinsic_site(self):
        same = [1, 2]
        for extra, good, bad, message in (
                ("c < d", (1, 5), (1, "x"), "not supported between"),
                ("c in d", (1, [1, 5]), (1, 5.5), "not a container|not iterable")):
            lines = self.compare_source(75).splitlines()
            lines[-2:-1] = [f"    r.append({extra})"]
            f = make_function("\n".join(lines) + "\n")
            self.assertTrue(f(same, same, *good)[0][-1])
            with self.assertRaisesRegex(TypeError, message):
                f(same, same, *bad)

    def test_big_vector(self):
        # More than 4,096 units of entries: the later sites share entry 0
        class O:
            def __init__(self):
                self.attr = 5
        lines = ["def f(o):", "    t = 0"]
        for i in range(2000):
            lines.append("    t += o.attr")
        lines.append("    return t")
        f = make_function("\n".join(lines) + "\n")
        total = int.from_bytes(IRCode(f.__code__).co_fbinit[:4], sys.byteorder) & 0xFFFF
        self.assertLessEqual(total, 4096)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 3):
            self.assertEqual(f(O()), 10000)
        self.assertEqual(len(IRCode(f.__code__)._co_feedback), total * 8)
        # Round trips through marshal and the constructor
        import marshal
        g = types.FunctionType(marshal.loads(marshal.dumps(f.__code__)), {})
        self.assertEqual(g(O()), 10000)

class AllOps:
    """Supports every operation of COMPARE_OPS, with the operand on either side"""
    def __lt__(self, other): return True
    __gt__ = __le__ = __ge__ = __lt__
    def __contains__(self, item): return item == 1


class IntrinsicSiteTest(unittest.TestCase):
    """Sites past the limits: the intrinsic calls, entry 0, and the tools"""

    def mixed(self, nattrs=6000, ncopies=70):
        # More attribute loads than 2,048 names allow, and more compares
        # than the vector holds, in one function
        lines = ["def f(o, a, b):", "    t = 0", "    r = []"]
        for i in range(nattrs):
            lines.append(f"    t += o.n{i}")
        for _ in range(ncopies):
            for op in COMPARE_OPS:
                lines.append(f"    r.append(a {op} b)")
        lines.append("    return t, r")
        return make_function("\n".join(lines) + "\n")

    def expected(self, a, b, ncopies=70):
        import operator
        ops = {"<": operator.lt, "<=": operator.le, "==": operator.eq,
               "!=": operator.ne, ">": operator.gt, ">=": operator.ge,
               "in": lambda a, b: a in b, "not in": lambda a, b: a not in b}
        return [ops[op](a, b) for _ in range(ncopies) for op in COMPARE_OPS]

    def test_mixed_function_marshal_and_tools(self):
        import marshal
        n = 6000
        o = types.SimpleNamespace(**{f"n{i}": 1 for i in range(n)})
        f = self.mixed(n)
        a, b = 1, AllOps()
        want = (n, self.expected(a, b))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
            self.assertEqual(f(o, a, b), want)
        g = types.FunctionType(marshal.loads(marshal.dumps(f.__code__)),
                               f.__globals__)
        self.assertEqual(g.__code__, f.__code__)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
            self.assertEqual(g(o, a, b), want)

        # Monitoring and tracing see the same results at the sites that
        # share entry 0 or call an intrinsic
        events = []
        mon = sys.monitoring
        mon.use_tool_id(3, "test_ir")
        try:
            mon.set_events(3, mon.events.INSTRUCTION | mon.events.LINE)
            mon.register_callback(3, mon.events.INSTRUCTION,
                                  lambda code, off: events.append(off))
            mon.register_callback(3, mon.events.LINE,
                                  lambda code, line: mon.DISABLE)
            self.assertEqual(f(o, a, b), want)
        finally:
            mon.set_events(3, 0)
            mon.free_tool_id(3)
        self.assertGreater(len(events), n)
        lines = []
        def tracer(frame, event, arg):
            if frame.f_code is f.__code__:
                frame.f_trace_opcodes = True
                lines.append(event)
            return tracer
        sys.settrace(tracer)
        try:
            self.assertEqual(f(o, a, b), want)
        finally:
            sys.settrace(None)
        self.assertGreater(len(lines), n)

    def test_compares_match_plain_python(self):
        class Rich:
            def __init__(self, v):
                self.v = v
            def __lt__(self, other):
                return [self.v]
            def __eq__(self, other):
                return NotImplemented
            def __contains__(self, item):
                return item == self.v
            __hash__ = None
        class BadBool:
            def __bool__(self):
                raise ZeroDivisionError
        class Rich2(AllOps):
            def __lt__(self, other):
                return BadBool()
            __gt__ = __lt__
            def __contains__(self, item):
                raise KeyError(item)
        f = make_function(FeedbackLayoutTest.compare_source(
            FeedbackLayoutTest, 70))
        nan = float("nan")
        cases = [(1, 2), (nan, nan), (nan, 1.0), (2.5, 2.5), ("a", "abc"),
                 (1, AllOps()), (Rich(1), Rich(1)), (Rich(2), [1])]
        for a, b in cases:
            for _ in range(2):
                try:
                    want = self.expected(a, b, 70)
                except TypeError:
                    with self.assertRaises(TypeError):
                        f(a, b)
                    continue
                r, count = f(a, b)
                self.assertEqual([x is True for x in r],
                                 [x is True for x in want])
        # Errors raised by the operands propagate from intrinsic sites
        for a, b, exc in ((Rich2(), Rich2(), ZeroDivisionError),
                          (1, Rich2(), ZeroDivisionError)):
            with self.assertRaises(exc):
                f(a, b)

    @support.cpython_only
    def test_no_leak(self):
        f = make_function(FeedbackLayoutTest.compare_source(
            FeedbackLayoutTest, 70))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
            f(1, AllOps())
        if not hasattr(sys, "gettotalrefcount"):
            return
        before = sys.gettotalrefcount()
        for _ in range(200):
            f(1, AllOps())
            with self.assertRaises(TypeError):
                f(1, 2)
        self.assertLess(sys.gettotalrefcount() - before, 100)

    def test_delete_attr_at_a_lowered_site(self):
        n = 5000
        class O:
            def __delattr__(self, name):
                raise RuntimeError(name)
        lines = ["def f(o):"] + [f"    o.n{i}" for i in range(n)]
        lines.append(f"    del o.n{n - 1}")
        lines.append("    return 1")
        f = make_function("\n".join(lines) + "\n")
        o = types.SimpleNamespace(**{f"n{i}": i for i in range(n)})
        self.assertEqual(f(o), 1)
        self.assertFalse(hasattr(o, f"n{n - 1}"))
        class P(O):
            def __getattr__(self, name):
                return 0
        with self.assertRaisesRegex(RuntimeError, f"n{n - 1}"):
            f(P())
        # A method call by a name past 1,024 in a function that declines
        # the super optimisation
        lines = ["class B:"] + [f"    def m{i}(self): return {i}" for i in range(1100)]
        lines += ["class C(B):", "    def m1099(self):",
                  "        return super().m1099() + super().m0()"]
        ns = {}
        exec("\n".join(lines) + "\n", ns)
        self.assertEqual(ns["C"]().m1099(), 1099)


class NameLimitTest(unittest.TestCase):
    """A name index that does not fit the field of the word is lowered by
    the compiler to an intrinsic call (Python/codegen.c)"""

    NAMES = 5000

    def make(self, body_lines, extra_args=""):
        lines = [f"def f(o{extra_args}):", "    t = 0"] + body_lines + ["    return t"]
        return make_function("\n".join(lines) + "\n")

    def test_load_attr(self):
        n = self.NAMES
        ns = types.SimpleNamespace(**{f"n{i}": i for i in range(n)})
        f = self.make([f"    t += o.n{i}" for i in range(n)])
        self.assertEqual(len(f.__code__.co_names), n)
        instrs = list(dis.get_instructions(f))
        loads = [i for i in instrs if i.family == "GetAttr"]
        gets = [i for i in instrs if i.arm == "IntrinsicPair.Attr"
                and i.get("id") == INTRINSIC_GETATTR]
        # oparg = index << 1 must fit 12 bits: 2,048 names
        self.assertEqual(len(loads), 2048)
        self.assertEqual(len(gets), n - 2048)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
            self.assertEqual(f(ns), sum(range(n)))
        with self.assertRaises(AttributeError):
            f(types.SimpleNamespace())
        ns.n4000 = None
        with self.assertRaises(TypeError):
            f(ns)

    def test_method_call_store_delete_augassign(self):
        n = 2200
        lines = []
        for i in range(n):
            lines.append(f"    t += o.m{i}()")
        for i in range(n):
            lines.append(f"    o.s{i} = {i}")
            lines.append(f"    t += o.s{i}")
            lines.append(f"    o.s{i} += 1")
            lines.append(f"    del o.s{i}")
        f = self.make(lines)
        ns = types.SimpleNamespace(**{f"m{i}": (lambda i=i: i) for i in range(n)})
        want = sum(range(n)) + sum(range(n))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
            self.assertEqual(f(ns), want)
            self.assertEqual(vars(ns).keys(), {f"m{i}" for i in range(n)})
        instrs = list(dis.get_instructions(f))
        self.assertIn(INTRINSIC_SETATTR,
                      {i.get("id") for i in instrs
                       if i.arm == "IntrinsicPair.Attr"})
        # A store to an object that refuses it raises from the lowered site
        class Frozen:
            def __getattr__(self, name):
                return lambda: 0
            def __setattr__(self, name, value):
                raise AttributeError(name)
        with self.assertRaises(AttributeError):
            f(Frozen())

    def test_super_attr(self):
        n = 1500
        ns = {}
        lines = ["class Base:"]
        lines += [f"    def m{i}(self): return {i}" for i in range(n)]
        lines += ["class D(Base):", "    def f(self):", "        t = 0"]
        lines += [f"        t += super().m{i}()" for i in range(n)]
        lines += ["        return t"]
        exec("\n".join(lines) + "\n", ns)
        d = ns["D"]()
        code = ns["D"].f.__code__
        names = [i.family for i in dis.get_instructions(code)
                 if i.family in ("SuperAttr", "SuperMethod")]
        self.assertTrue(names)
        self.assertGreater(len(names), 1000)
        self.assertLess(len(names), n)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
            self.assertEqual(d.f(), sum(range(n)))

    def test_wide_names_survive_marshal(self):
        import marshal
        n = self.NAMES
        ns = types.SimpleNamespace(**{f"n{i}": i for i in range(n)})
        f = self.make([f"    t += o.n{i}" for i in range(n)])
        g = types.FunctionType(marshal.loads(marshal.dumps(f.__code__)), {})
        self.assertEqual(g(ns), sum(range(n)))


class RelaxationTest(unittest.TestCase):
    """FOR_ITER and SEND reach IR_MAX_FORWARD words; a loop whose exit is
    further away exits through IR_JUMP words after its own."""

    def relaxed(self, func, opname):
        # The index of the first opname word of func and the handlers of
        # the IR_JUMP words after it
        ir = get_ir(func.__code__)
        index = [k for k, word in enumerate(ir) if word[0] == opname][0]
        jumps = []
        for word in ir[index + 1:]:
            if word[0] != "Jump.Trailing":
                break
            jumps.append(word[0])
        return index, jumps

    def test_far_for_iter(self):
        nlines = IR_MAX_FORWARD
        source = ("def f(it):\n"
                  "    n = 0\n"
                  "    for x in it:\n"
                  "        if x < 0:\n"
                  "            continue\n"
                  "        if x > 100:\n"
                  "            break\n"
                  + "        n = n + x\n" * nlines
                  + "    return n\n")
        f = make_function(source)

        def gen(n):
            yield from range(n)

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(range(10)), 45 * nlines)
            self.assertEqual(f([1, -1, 2, 200, 3]), 3 * nlines)
            self.assertEqual(f(gen(4)), 6 * nlines)
            self.assertEqual(f(()), 0)
        index, jumps = self.relaxed(f, "ForIter.Generic")
        self.assertEqual(jumps, ["Jump.Trailing"] * 2)
        # The loop exits by distance 1, to the second jump
        self.assertTrue(handlers(f)[index].startswith("ForIter."))
        AssemblerTest.check_offsets(self, f)

        # A generator returns to the second jump
        f = make_function(source)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(gen(4)), 6 * nlines)
        # ForIter.Generator returns at step 3 (waits for the runtime switch)

    def test_relaxed_send(self):
        source = """if 1:
            def inner():
                x = yield 1
                yield x
                return "done"

            def outer():
                r = yield from inner()
                yield r

            class Awaitable:
                def __await__(self):
                    yield "a"
                    return "b"

            async def co():
                return await Awaitable()

            def run():
                g = outer()
                values = [next(g), g.send(5), next(g)]
                try:
                    next(g)
                except StopIteration:
                    values.append("stop")
                c = co()
                values.append(c.send(None))
                try:
                    c.send(None)
                except StopIteration as e:
                    values.append(e.value)
                return values
        """
        namespace = relaxed_compile(source)
        for name in ("outer", "co"):
            _, jumps = self.relaxed(namespace[name], "Send.Generic")
            self.assertEqual(jumps, ["Jump.Trailing"] * 2)
        expected = [1, 5, "done", "stop", "a", "b"]
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(namespace["run"](), expected)
        if SPECIALIZES:
            self.assertTrue({"Send.Generic", "Send.Gen"} & set(handlers(namespace["outer"])))

    def test_events_of_a_relaxed_loop(self):
        # Relaxation preserves the semantic branch pairs. Its actual jump
        # words have INSTRUCTION events, checked separately below.
        source = """if 1:
            def f(xs):
                n = 0
                for x in xs:
                    if x:
                        n += 1
                return n
        """
        relaxed = relaxed_compile(source)["f"]
        plain = make_function(source)
        self.assertEqual(self.relaxed(relaxed, "ForIter.Generic")[1], ["Jump.Trailing"] * 2)
        self.assertEqual(self.relaxed(plain, "ForIter.Generic")[1], [])

        def branches(func):
            events = []
            E = sys.monitoring.events
            tool = sys.monitoring.DEBUGGER_ID
            sys.monitoring.use_tool_id(tool, "test_ir")
            try:
                for event in (E.BRANCH_LEFT, E.BRANCH_RIGHT, E.JUMP):
                    sys.monitoring.register_callback(
                        tool, event,
                        lambda code, src, dst, event=event:
                            events.append((event, src, dst)))
                sys.monitoring.set_local_events(
                    tool, func.__code__,
                    E.BRANCH_LEFT | E.BRANCH_RIGHT | E.JUMP)
                self.assertEqual(func([0, 1, 1]), 2)
            finally:
                sys.monitoring.set_local_events(tool, func.__code__, 0)
                sys.monitoring.free_tool_id(tool)
            return events

        # Offsets are those of the stack bytecode, which relaxation does not
        # change, so the branch events are the same. The helper words after
        # FOR_ITER have INSTRUCTION events at FOR_ITER's offset.
        self.assertEqual(branches(relaxed), branches(plain))
        relaxed_result, relaxed_events = trace(relaxed, [0, 1, 1], opcodes=True)
        plain_result, plain_events = trace(plain, [0, 1, 1], opcodes=True)
        self.assertEqual(relaxed_result, plain_result)
        site = [instr.offset for instr in stack_dis.get_instructions(plain)
                if instr.opname == "FOR_ITER"][0]
        extra = [event for event in relaxed_events
                 if event[0] == "opcode" and event[1] == site]
        self.assertEqual(len(extra), 2 * len([
            event for event in plain_events
            if event[0] == "opcode" and event[1] == site]))
        without_helpers = []
        for event in relaxed_events:
            if event[0] == "opcode" and without_helpers[-1:] == [event]:
                continue
            without_helpers.append(event)
        self.assertEqual(without_helpers, plain_events)



def words(func):
    """The handler and slot fields of each word of func, the Start word and
    RESUME excluded: (handler, dst or None, srcs)"""
    return [(instr.handler, instr.dst, instr.srcs)
            for instr in dis.get_instructions(func)
            if instr.family not in ("Start", "Resume")]


class FoldTest(unittest.TestCase):
    """Loads folded into the next word (Python/regcfg_passes.c)"""

    def test_attribute_sum(self):
        def g(o):
            return o.x + o.y
        t = nlocalsplus(g)
        self.assertEqual(words(g), [
            ("GetAttr.Generic", t, (0,)),
            ("GetAttr.Generic", t + 1, (0,)),
            ("Add.Generic", t, (t, t + 1)),
            ("Return.Empty", None, (t,)),
        ])
        o = types.SimpleNamespace(x=2, y=3)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(g(o), 5)

    @support.requires_refcounting
    def test_return_local(self):
        # Return.Empty takes a new reference to the local before the frame
        # releases its locals
        def f(x):
            return x
        def g():
            y = [1, 2]
            return y
        self.assertEqual(words(f), [("Return.Empty", None, (0,))])
        self.assertEqual(words(g)[-1], ("Return.Empty", None, (0,)))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            o = object()
            before = sys.getrefcount(o)
            self.assertIs(f(o), o)
            self.assertEqual(sys.getrefcount(o), before)
            self.assertEqual(g(), [1, 2])

    def test_load_below_a_constant_folds(self):
        # Nothing between the load of x and the add writes x
        def f(x):
            return x + 1
        self.assertNotIn("LocalRead.Bound", [w[0] for w in words(f)])
        self.assertEqual(f(1), 2)

    def test_store_to_the_loaded_local(self):
        def inc(x):
            x = x + 1
            return x
        def swap(a, b):
            a, b = b, a
            return a, b
        def walrus(x):
            def f(p, q):
                return (p, q)
            def g():
                return 7
            x = f(x, x := g())
            return x
        def loop(n):
            x = 0
            out = []
            for i in range(n):
                y = x
                x = i
                out.append((y, x))
            return out
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(inc(1), 2)
            self.assertEqual(swap(1, 2), (2, 1))
            self.assertEqual(walrus(3), (3, 7))
            self.assertEqual(loop(3), [(0, 0), (0, 1), (1, 2)])

    def test_augmented_assignment(self):
        def attr(o):
            o.a += 1
            return o.a
        def item(s, i):
            s[i] += 1
            return s[i]
        o = types.SimpleNamespace(a=1)
        s = [1, 2]
        for k in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(attr(o), k + 2)
            self.assertEqual(item(s, 1), k + 3)

    def test_raise_in_the_first_word_of_a_try(self):
        # The subscript is the first word of the try block: the loads of d
        # and key before it have none.  A Python __getitem__ runs in a frame
        # of its own once BINARY_OP specialises.
        class M:
            def __getitem__(self, k):
                raise KeyError(k)
        def pop(d, key):
            try:
                return d[key]
            except KeyError:
                return None
        m = M()
        for i in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertIsNone(pop(m, i))

    def test_trace_sees_no_folded_value(self):
        # A line event before the word that a load folds into: the frame's
        # stack does not hold the value yet.
        def f(o):
            return o.x
        lines = []
        def trace(frame, event, arg):
            if frame.f_code is f.__code__ and event == "line":
                lines.append(frame.f_lineno)
            return trace
        o = types.SimpleNamespace(x=1)
        sys.settrace(trace)
        try:
            self.assertEqual(f(o), 1)
        finally:
            sys.settrace(None)
        self.assertEqual(lines, [f.__code__.co_firstlineno + 1])


class DictFirstProbeTest(unittest.TestCase):
    def test_dict_lookup_hits_and_declines(self):
        def lookup(d, key):
            return d[key]

        values = (None, 42, 3.25, 2**80, float("nan"), "immortal", object())
        for value in values:
            for key in (0, 1, -1, -2, 123):
                d = {key: value}
                for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
                    self.assertIs(lookup(d, key), value)
        if SPECIALIZES:
            self.assertIn("GetItem.Dict", handlers(lookup))

        d = {0: "zero", 8: "collision", -1: "negative"}
        del d[0]
        d.update({i: i for i in range(40)})
        self.assertEqual(lookup(d, 8), 8)
        self.assertEqual(lookup(d, -1), "negative")
        self.assertEqual(lookup({True: "bool"}, 1), "bool")
        self.assertEqual(lookup({1: "int"}, True), "int")
        self.assertEqual(lookup(frozendict({1: "frozen"}), 1), "frozen")
        self.assertEqual(lookup({2**80: "wide"}, 2**80), "wide")
        with self.assertRaises(KeyError):
            lookup(d, 999)
        class Missing(dict):
            def __missing__(self, key):
                return key + 1
        self.assertEqual(lookup(Missing(), 3), 4)

    def test_collision_callback_and_owned_result(self):
        calls = []
        class Collision:
            def __hash__(self):
                return 7
            def __eq__(self, other):
                calls.append(other)
                return False
        class Value:
            pass
        def lookup(d, key):
            return d[key]
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            lookup({7: 1}, 7)
        d = {Collision(): "other", 7: "answer"}
        calls.clear()
        self.assertEqual(lookup(d, 7), "answer")
        self.assertEqual(calls, [7])

        armed = False
        class MutatingCollision:
            def __hash__(self):
                return 7
            def __eq__(self, other):
                if armed:
                    calls.append(other)
                    d["callback"] = True
                return False
        d = {MutatingCollision(): "other", 7: "answer"}
        armed = True
        calls.clear()
        self.assertEqual(lookup(d, 7), "answer")
        self.assertEqual(calls, [7])
        self.assertTrue(d["callback"])

        class BadHash:
            def __hash__(self):
                raise ValueError("hash")
        with self.assertRaisesRegex(ValueError, "hash"):
            lookup(d, BadHash())
        value = Value()
        self.assertIs(lookup({7: value}, 7), value)
        d = {}
        d[7] = d
        self.assertIs(lookup(d, 7), d)

    @support.requires_refcounting
    def test_temporary_dictionary_retirement_after_local_store(self):
        events = []
        observing = False

        class Old:
            def __del__(self):
                if observing:
                    events.append("old")

        class Sentinel:
            def __del__(self):
                if observing:
                    events.append("sentinel")

        class Retired:
            def __del__(self):
                if observing:
                    frame = sys._getframe(1)
                    events.append(("dict", type(frame.f_locals["result"]).__name__))
                    frame.f_locals["result"] = Sentinel()

        class Payload:
            pass

        def factory():
            return {7: Payload(), 8: Retired()}

        read = make_function("def f(factory, Old):\n"
                             "    result = Old()\n"
                             "    result = factory()[7]\n"
                             "    return result\n")
        subscript = next(word for word in get_ir(read.__code__)
                         if word[0] == "GetItem.Generic")
        self.assertLess(subscript[1], nlocalsplus(read))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            read(factory, Old)
        if SPECIALIZES:
            self.assertIn("GetItem.Dict", handlers(read))
        observing = True
        try:
            result = read(factory, Old)
        finally:
            observing = False
        # CPython 3.16 semantics: the temporary dictionary retires before the
        # subscripted value is stored into the local, so its finalizer observes
        # Old and installs Sentinel, which is then overwritten by Payload.
        self.assertIsInstance(result, Payload)
        self.assertEqual(events, [("dict", "Old"), "sentinel", "old"])


class GuardedPythonCallTest(unittest.TestCase):
    def test_general_call_and_function_mutation(self):
        def target(a=3, *args, **kwargs):
            return a, args, kwargs
        def caller(func):
            return func(1, 2)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            self.assertEqual(caller(target), (1, (2,), {}))
        if SPECIALIZES:
            self.assertIn("Call.PyGeneral+NO_SELF", handlers(caller))
        def replacement(a=5, *args, **kwargs):
            return ("new", a, args, kwargs)
        target.__code__ = replacement.__code__
        self.assertEqual(caller(target), ("new", 1, (2,), {}))
        target.__defaults__ = (9,)
        self.assertEqual(target(), ("new", 9, (), {}))

        class C:
            def method(self, a=3, *args, **kwargs):
                return a, args, kwargs
        self.assertEqual(caller(C().method), (1, (2,), {}))
        def generator(a=3, *args, **kwargs):
            yield a, args, kwargs
        self.assertEqual(list(caller(generator)), [(1, (2,), {})])
        with self.assertRaises(TypeError):
            caller(lambda: None)

    def test_function_vectorcall_setter_invalidates_specialization(self):
        testcapi = import_helper.import_module("_testcapi")
        def target(a=3, *args, **kwargs):
            return a, args, kwargs
        def caller(func):
            return func(1, 2)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            self.assertEqual(caller(target), (1, (2,), {}))
        if SPECIALIZES:
            self.assertIn("Call.PyGeneral+NO_SELF", handlers(caller))
        testcapi.function_set_test_vectorcall(target)
        self.assertEqual(caller(target), "custom vectorcall")

    def test_pep523_hook_despecializes_in_place_calls(self):
        # Installing a hook rewrites every word that enters a frame in place
        # to its generic arm, which calls through the hook; with
        # allow_specialization the in-place arms stay out
        def target(a, b):
            return a + b
        def caller(func):
            return func(1, 2)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            self.assertEqual(caller(target), 3)
        if SPECIALIZES:
            self.assertIn("Call.Exact+NO_SELF", handlers(caller))
        for allow in (False, True):
            with self.subTest(allow=allow):
                calls = []
                try:
                    if allow:
                        _testinternalcapi.set_eval_frame_interp(calls)
                    else:
                        _testinternalcapi.set_eval_frame_record(calls)
                    self.assertNotIn("Call.Exact+NO_SELF", handlers(caller))
                    for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
                        self.assertEqual(caller(target), 3)
                    self.assertNotIn("Call.Exact+NO_SELF", handlers(caller))
                finally:
                    _testinternalcapi.set_eval_frame_default()
                self.assertEqual(calls.count("target"),
                                 _testinternalcapi.SPECIALIZATION_THRESHOLD + 3)

    def test_monitoring_after_specialization(self):
        def target(a=3, *args, **kwargs):
            return a, args, kwargs
        def caller(func):
            return func(1, 2)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            caller(target)
        if SPECIALIZES:
            self.assertIn("Call.PyGeneral+NO_SELF", handlers(caller))
        events = []
        mon = sys.monitoring
        tool = mon.DEBUGGER_ID
        mon.use_tool_id(tool, "test_ir")
        try:
            mon.register_callback(tool, mon.events.CALL,
                                  lambda *event: events.append(event))
            mon.set_local_events(tool, caller.__code__, mon.events.CALL)
            self.assertEqual(caller(target), (1, (2,), {}))
            self.assertEqual(len(events), 1)
            def fail(*event):
                raise ValueError("monitor")
            mon.register_callback(tool, mon.events.CALL, fail)
            with self.assertRaisesRegex(ValueError, "monitor"):
                caller(target)
        finally:
            mon.set_local_events(tool, caller.__code__, 0)
            mon.register_callback(tool, mon.events.CALL, None)
            mon.free_tool_id(tool)


class Truthy:
    pass


class Falsy:
    def __bool__(self):
        return False


class TruthTest(unittest.TestCase):
    """Conditional jumps test the truth of any value (Python/flowgraph.c)"""

    def test_no_to_bool_before_a_jump(self):
        def f(x):
            if x:
                return 1
            return 2
        def g(x):
            if not x:
                return 1
            return 2
        # The word is the BranchTruth family's; its mode is the sense of the
        # jump
        self.assertEqual(words(f)[0], ("BranchTruth.Generic", None, (0,)))
        self.assertEqual(words(g)[0], ("BranchTruth.Generic", None, (0,)))
        self.assertEqual(modes(f), [JUMP_IF_FALSE])
        self.assertEqual(modes(g), [JUMP_IF_TRUE])
        for func in f, g:
            names = origins(func)
            self.assertNotIn("TO_BOOL", names)
            self.assertNotIn("UNARY_NOT", names)

    def test_copy_of_a_local_is_a_load(self):
        # The second load folds into the jump, so no COPY is left
        def f(x, y):
            return x and y
        def g(o):
            o.a += 1
        for func in f, g:
            self.assertNotIn("COPY", origins(func))
        o = types.SimpleNamespace(a=1)
        for k in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(0, 5), 0)
            self.assertEqual(f([1], 5), 5)
            g(o)
        self.assertEqual(o.a, _testinternalcapi.SPECIALIZATION_THRESHOLD + 2)

    @unittest.skipUnless(SPECIALIZES, "requires specialisation")
    def test_specialisations(self):
        source = ("def f(x):\n"
                  "    if x:\n"
                  "        return 1\n"
                  "    return 2\n"
                  "def g(x):\n"
                  "    if not x:\n"
                  "        return 1\n"
                  "    return 2\n")
        cases = (("BOOL", True, False), ("INT", 3, 0),
                 ("INT", 2**40, 0), ("LIST", [0], []),
                 ("NONE", None, None), ("STR", "a", ""),
                 ("ALWAYS_TRUE", Truthy(), Truthy()))
        for kind, true, false in cases:
            with self.subTest(kind=kind, true=true):
                f = make_function(source)
                g = make_function(source, "g")
                for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
                    self.assertEqual(f(true), 1 if true else 2)
                    self.assertEqual(f(false), 1 if false else 2)
                    self.assertEqual(g(true), 2 if true else 1)
                    self.assertEqual(g(false), 2 if false else 1)
                arm = {"BOOL": "Bool", "INT": "Int", "LIST": "List", "NONE": "None",
                       "STR": "Str", "ALWAYS_TRUE": "Plain"}[kind]
                # Each sense is its own arm: `if x` jumps on false, `if not x`
                # on true
                self.assertIn(f"BranchTruth.{arm}_BRANCH_IF_FALSE", handlers(f))
                self.assertIn(f"BranchTruth.{arm}_BRANCH_IF_TRUE", handlers(g))
                self.assertNotIn(f"BranchTruth.{arm}_BRANCH_IF_TRUE", handlers(f))
                self.assertNotIn(f"BranchTruth.{arm}_BRANCH_IF_FALSE", handlers(g))
                # Another type deoptimises
                for value in (Falsy(), 0.0, (), 1.5, (1,)):
                    self.assertEqual(f(value), 1 if value else 2)
                    self.assertEqual(g(value), 2 if value else 1)

    def test_always_true_after_the_type_changes(self):
        class T:
            pass
        def f(x):
            return 1 if x else 2
        t = T()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(t), 1)
        T.__bool__ = lambda self: False
        self.assertEqual(f(t), 2)
        T.__len__ = lambda self: 1
        del T.__bool__
        self.assertEqual(f(t), 1)

    def test_errors_of_the_truth_test(self):
        class Raises:
            def __bool__(self):
                raise ZeroDivisionError
        class NotBool:
            def __bool__(self):
                return 1
        def f(x):
            if x:
                return 1
            return 2
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(1), 1)
        try:
            f(Raises())
        except ZeroDivisionError as exc:
            tb = exc.__traceback__.tb_next
        else:
            self.fail("no exception")
        self.assertIs(tb.tb_frame.f_code, f.__code__)
        self.assertEqual(tb.tb_lineno, f.__code__.co_firstlineno + 1)
        with self.assertRaises(TypeError):
            f(NotBool())

    def test_branch_events_of_any_value(self):
        # The instrumented jumps test truth too
        def f(xs):
            n = 0
            for x in xs:
                if x:
                    n += 1
            return n

        xs = [0, 1, None, "a", [], [0], Truthy(), Falsy()] * 10
        jump = [instr for instr in dis.get_instructions(f)
                if instr.family == "BranchTruth"][0]
        if_true = jump.get("mode") == JUMP_IF_TRUE
        # The event is at the stack bytecode's jump
        source = [instr.offset for instr in stack_dis.get_instructions(f)
                  if instr.opname.startswith("POP_JUMP_IF_")][0]
        expected = ["right" if bool(x) == if_true else "left" for x in xs]
        events = []
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID
        sys.monitoring.use_tool_id(tool, "test_ir")
        try:
            for event, name in ((E.BRANCH_LEFT, "left"),
                                (E.BRANCH_RIGHT, "right")):
                sys.monitoring.register_callback(
                    tool, event,
                    lambda code, src, dst, name=name:
                        events.append(name) if src == source else None)
            sys.monitoring.set_local_events(tool, f.__code__,
                                            E.BRANCH_LEFT | E.BRANCH_RIGHT)
            self.assertEqual(f(xs), 40)
        finally:
            sys.monitoring.set_local_events(tool, f.__code__, 0)
            sys.monitoring.free_tool_id(tool)
        self.assertEqual(events, expected)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(xs), 40)


class StoreFoldTest(unittest.TestCase):
    """Stores folded into the word before them (Python/regcfg_passes.c)"""

    def run_specialized(self, check):
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            check()

    def test_sum_to_local(self):
        def f(a, b):
            x = a + b
            return x
        t = nlocalsplus(f)
        self.assertEqual(words(f), [
            ("Add.Generic", 2, (0, 1)),
            ("Return.Empty", None, (2,)),
        ])
        # a, b, x and the discard slot
        self.assertEqual(t, 4)
        self.run_specialized(lambda: self.assertEqual(f(1, 2), 3))
        self.run_specialized(lambda: self.assertEqual(f("a", "b"), "ab"))

    def test_copy_before_the_store_to_its_source(self):
        # The copy to y is one store from x, with no read word; the later
        # store to x must not change y.
        def f(x):
            y = x
            x = x + 1
            return y
        self.assertEqual([w[0] for w in words(f)],
                         ["LocalWrite.Store", "Add.Generic", "Return.Empty"])
        self.run_specialized(lambda: self.assertEqual(f(1), 1))

    def test_loop_index(self):
        def f(a, b):
            total = 0.0
            for i in range(len(a)):
                total += a[i] * b[i]
            return total
        handlers = [w[0] for w in words(f)]
        self.assertNotIn("LocalWrite.Store", handlers)
        self.run_specialized(
            lambda: self.assertEqual(f([1.0, 2.0], [3.0, 4.0]), 11.0))

    def test_raise_keeps_the_old_value(self):
        def g(z):
            raise ValueError(z)
        def f(z):
            try:
                z = g(z)
            except ValueError:
                pass
            return z
        def h(z):
            try:
                z = z + "x"
            except TypeError:
                pass
            return z
        self.run_specialized(lambda: self.assertEqual(f(5), 5))
        self.run_specialized(lambda: self.assertEqual(h(5), 5))

    def test_old_value_released_once(self):
        class C:
            freed = 0
            def __del__(self):
                C.freed += 1
            def __add__(self, other):
                return C()
        def f(x):
            x = x + 1
            x = x + 1
            return None
        self.run_specialized(lambda: f(C()))
        n = _testinternalcapi.SPECIALIZATION_THRESHOLD + 2
        support.gc_collect()  # For other GCs.
        self.assertEqual(C.freed, 3 * n)

    @support.requires_refcounting
    def test_release_runs_with_the_frame_consistent(self):
        # __del__ of the old value runs as the store releases it, and sees
        # the new value in the local.
        seen = []
        class D:
            def __del__(self):
                seen.append(sys._getframe(1).f_locals.get("x"))
        def f():
            x = D()
            x = 2 + 3
            return x
        self.assertEqual(f(), 5)
        self.assertEqual(seen, [5])

    def test_generator(self):
        def gen(n):
            for i in range(n):
                j = i * 2
                yield j
                del j
                j = i
                yield j
        self.run_specialized(
            lambda: self.assertEqual(list(gen(2)), [0, 0, 2, 1]))

    def test_delete_and_store(self):
        def f(a):
            x = a + 1
            del x
            try:
                return x
            except UnboundLocalError:
                x = a + 2
            return x
        self.run_specialized(lambda: self.assertEqual(f(1), 3))

    def test_inplace_unicode_add(self):
        def f(n):
            s = ""
            for i in range(n):
                s += "ab"
            return s
        self.run_specialized(lambda: self.assertEqual(f(3), "ababab"))

    def test_set_lineno_after_folded_store(self):
        # Jumping back reuses the stored local without requiring the retired
        # arithmetic result as an incoming temporary owner.
        def f():
            x = 1 + len("a")
            y = x + 1
            return y
        lines = []
        def trace(frame, event, arg):
            if frame.f_code is f.__code__ and event == "line":
                lines.append(frame.f_lineno)
                if frame.f_lineno == f.__code__.co_firstlineno + 2 and len(lines) == 2:
                    frame.f_lineno = f.__code__.co_firstlineno + 1
            return trace
        sys.settrace(trace)
        try:
            self.assertEqual(f(), 3)
        finally:
            sys.settrace(None)

    def test_set_lineno_plain_call_null_home_after_specialization(self):
        def f():
            x = 1 + len("a")
            y = x + 1
            return y

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(f(), 3)
        jumped = False
        def tracer(frame, event, arg):
            nonlocal jumped
            if (frame.f_code is f.__code__ and event == "line" and
                    frame.f_lineno == f.__code__.co_firstlineno + 2 and not jumped):
                jumped = True
                frame.f_lineno = f.__code__.co_firstlineno + 1
            return tracer

        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            sys.settrace(tracer)
            try:
                self.assertEqual(f(), 3)
            finally:
                sys.settrace(None)
        self.assertTrue(jumped)

    def test_set_lineno_warning_refuses_outer_after_nested_redirect(self):
        def f():
            x = 1 + len("a")
            y = x + 1
            return y

        active = None
        warned = False
        outer_err = []
        def showwarning(*args, **kwargs):
            nonlocal warned
            warned = True
            active.f_locals["y"] = 40
            active.f_lineno = f.__code__.co_firstlineno + 3

        def tracer(frame, event, arg):
            nonlocal active
            if (frame.f_code is f.__code__ and event == "line" and
                    frame.f_lineno == f.__code__.co_firstlineno + 2 and active is None):
                active = frame
                try:
                    frame.f_lineno = f.__code__.co_firstlineno + 1
                except ValueError as exc:
                    outer_err.append(str(exc))
            return tracer

        with warnings.catch_warnings():
            warnings.simplefilter("always", RuntimeWarning)
            warnings.showwarning = showwarning
            sys.settrace(tracer)
            try:
                # DIV-JUMP-001: when showwarning redirects the same frame,
                # the outer assignment refuses atomically and the inner
                # redirect to line +3 stands.
                self.assertEqual(f(), 40)
            finally:
                sys.settrace(None)
        self.assertTrue(warned)
        self.assertEqual(len(outer_err), 1)
        self.assertTrue(outer_err[0].startswith("PyJIT DIV-JUMP-001:"))

    def test_set_lineno_warning_same_pc_commit_and_getter(self):
        for nested in (False, True):
            with self.subTest(nested=nested):
                calls = []
                def probe(value):
                    calls.append(value)
                    return len(value)

                def f():
                    x = 1 + probe("a")
                    y = x + 1
                    return y

                active = None
                lines = []
                warnings_seen = []
                def showwarning(*args, **kwargs):
                    warnings_seen.append(True)
                    line = active.f_lineno
                    if nested:
                        active.f_locals["y"] = 40
                        active.f_lineno = line

                def tracer(frame, event, arg):
                    nonlocal active
                    if frame.f_code is f.__code__ and event == "line":
                        offset = frame.f_lineno - f.__code__.co_firstlineno
                        lines.append(offset)
                        if offset == 2 and active is None:
                            active = frame
                            frame.f_lineno = f.__code__.co_firstlineno + 1
                    return tracer

                with warnings.catch_warnings():
                    warnings.simplefilter("always", RuntimeWarning)
                    warnings.showwarning = showwarning
                    sys.settrace(tracer)
                    try:
                        if nested:
                            with self.assertRaisesRegex(ValueError, r"^PyJIT DIV-JUMP-001:"):
                                f()
                        else:
                            self.assertEqual(f(), 3)
                    finally:
                        sys.settrace(None)
                self.assertEqual(len(warnings_seen), 1)
                if not nested:
                    self.assertEqual(calls, ["a", "a"])
                    self.assertEqual(lines, [1, 2, 2, 3])

    def test_set_lineno_does_not_invent_a_method_receiver(self):
        class C:
            def method(self, arg):
                return arg

        def f(obj):
            value = obj.method(
                1)
            return value

        rejected = False
        def tracer(frame, event, arg):
            nonlocal rejected
            if (frame.f_code is f.__code__ and event == "line" and
                    frame.f_lineno == f.__code__.co_firstlineno + 3):
                with self.assertRaisesRegex(ValueError, "incoming temporary"):
                    frame.f_lineno = f.__code__.co_firstlineno + 2
                rejected = True
            return tracer

        sys.settrace(tracer)
        try:
            self.assertEqual(f(C()), 1)
        finally:
            sys.settrace(None)
        self.assertTrue(rejected)



# Reads and stores that the translator erases: x = a and y = x + 1 have no
# read word, the store of y is the add's own, and the swap is two stores
# through one temporary.  The events, the jumps and the values must be the
# stack program's.
ERASED_LOCALS_PROGRAM = """
import sys, warnings
warnings.simplefilter("ignore", RuntimeWarning)

def f(a):
    x = a
    y = x + 1
    z = y
    a, z = z, a
    return x, y, z, a

first = f.__code__.co_firstlineno
for _ in range(60):
    f(1)

def traced(jumps):
    lines = []
    def trace(frame, event, arg):
        if frame.f_code is f.__code__ and event == "line":
            line = frame.f_lineno - first
            lines.append(line)
            if jumps.get(line):
                frame.f_lineno = first + jumps.pop(line)
        return trace
    sys.settrace(trace)
    try:
        return lines, f(1)
    finally:
        sys.settrace(None)

print(traced({}))
print(traced({3: 1}))
print(traced({2: 4}))

mon = sys.monitoring
mon.use_tool_id(3, "erased")
lines = []
mon.register_callback(3, mon.events.LINE, lambda code, line:
                      lines.append(line - first) if code is f.__code__ else None)
mon.set_events(3, mon.events.LINE)
result = f(1)
mon.set_events(3, 0)
mon.free_tool_id(3)
print(lines, result)
"""

ERASED_LOCALS_OUTPUT = """\
([1, 2, 3, 4, 5], (1, 2, 1, 2))
([1, 2, 3, 2, 3, 4, 5], (1, 2, 1, 2))
([1, 2, 5], (1, None, 1, None))
[1, 2, 3, 4, 5] (1, 2, 1, 2)
"""

# A call reads its argument from the caller's local, with no read word.  The
# callee, or a callback of the callee, rebinds that local through f_locals:
# the argument must stay alive until the call returns.
BORROWED_ARGUMENT_PROGRAM = """
import gc, sys

class D(list):
    def __del__(self):
        print("freed")

def g(a):
    sys._getframe(1).f_locals["x"] = None
    gc.collect()
    print("g sees", a[0])
    return a[0]

def key(v):
    sys._getframe(2).f_locals["x"] = None
    return v

def direct():
    x = D([1, 2, 3])
    return g(x)

def through_sorted():
    x = D([3, 2, 1])
    return sorted(x, key=key)

for _ in range(60):
    print(direct(), through_sorted())
"""


# A local that code run between its read and a later use of the value
# rebinds through f_locals: each use sees the value as it was read
REBOUND_READ_PROGRAM = """
import sys

def rebind(name, value):
    sys._getframe(2).f_locals[name] = value
    return 0

def ident(*a):
    return a

class Rebinds:
    @property
    def p(self):
        return rebind("x", [20])

def s1():
    x = "old"
    def f(): return rebind("x", "new")
    return ident(x, f())

def s2():
    x = [10]; a = x
    def f(): return rebind("x", [20])
    x[f()] += 1
    return a

def s3():
    x = "old"
    def f(): return rebind("x", "new")
    return (x, f())

def s4():
    x = 1
    def f(): return rebind("x", 100)
    return x + f()

# Copy propagation: a borrowed read that a call separates from its reader
def s5():
    x = [10]
    def f(): return rebind("x", [20])
    return x[f()]

# The copy that an attribute load separates from the read
def s6():
    x = [10]; a = x
    o = Rebinds()
    x[o.p] += 1
    return a

for _ in range(3):
    for s in (s1, s2, s3, s4, s5, s6):
        print(s.__name__, s())
"""

REBOUND_READ_OUTPUT = \
    "s1 ('old', 0)\ns2 [11]\ns3 ('old', 0)\ns4 1\ns5 10\ns6 [11]\n" * 3


class LocalArmTest(unittest.TestCase):
    """Locals and constants as register instructions (rir90 P1)"""

    def test_no_move_words(self):
        # Locals, saved bindings and swaps become stores and renames; the
        # resolver has no parallel set left to move (a retirement moves
        # nothing)
        def comp(xs):
            return [x * 2 for x in xs if x]
        def nested(xs, ys):
            return {x: [y for y in ys] for x in xs}
        def unpack(seq):
            a, b = seq
            c, *rest = b, a, 3
            return a + b + c + len(rest)
        def swap(a, b):
            a, b = b, a
            return a - b
        def consts(x):
            y = 5
            z = "s"
            w = 2**40
            return x, y, z, w
        for f, args in ((comp, ([1, 0, 2],)), (nested, ([1, 2], [3])),
                        (unpack, ((1, 2),)), (swap, (1, 2)), (consts, (1,))):
            with self.subTest(f=f.__name__):
                f(*args)
                names = handlers(f)
                self.assertEqual([n for n in names if n.startswith("Move.")
                                  and n != "Retire.Close"], [])
        self.assertIn("SaveLocal.Take", handlers(comp))
        self.assertIn("LocalWrite.Restore", handlers(comp))
        self.assertEqual(handlers(swap).count("LocalWrite.Store"), 2)
        self.assertIn("Const.Small", handlers(consts))
        self.assertIn("Const.Pool", handlers(consts))

    def check_jit_modes(self, program, expected):
        from test.support import script_helper
        for mode in ("0", "always"):
            with self.subTest(jit=mode):
                result = script_helper.assert_python_ok("-c", program, PYTHON_JIT=mode)
                self.assertEqual(result.out.decode(), expected)

    def test_erased_reads_and_stores_observed(self):
        self.check_jit_modes(ERASED_LOCALS_PROGRAM, ERASED_LOCALS_OUTPUT)

    @support.requires_refcounting
    def test_borrowed_argument_survives_rebinding(self):
        line = "g sees 1\nfreed\nfreed\n1 [1, 2, 3]\n"
        self.check_jit_modes(BORROWED_ARGUMENT_PROGRAM, line * 60)

    def test_read_survives_rebinding_before_later_use(self):
        self.check_jit_modes(REBOUND_READ_PROGRAM, REBOUND_READ_OUTPUT)

    def test_copy_across_running_code_survives(self):
        # The compiler does not turn a COPY of a local's load into a second
        # load: code between the read and the copy may rebind the local
        def call(x, f):
            x[f()] += 1
        def attr(x, o):
            x[o.p] += 1
        class O:
            p = 0
        call([1], lambda: 0)
        attr([1], O())
        for f in (call, attr):
            with self.subTest(f=f.__name__):
                self.assertEqual(handlers(f).count("Move.Copy"), 2)


COPY_ALIAS_PROGRAM = """
import sys

released = []

class D:
    def __init__(self, name, value=0):
        self.name = name
        self.value = value
    def __del__(self):
        released.append(self.name)
    def __lt__(self, other):
        return self.value < other.value
    def __getitem__(self, i):
        return self.value
    def __setitem__(self, i, v):
        self.value = v
    def __enter__(self):
        return self
    def __exit__(self, *exc):
        return False

def rebind(name, value):
    sys._getframe(2).f_locals[name] = value
    return 0

class Rebinding:
    # Every operation rebinds the caller's local "x"
    def __init__(self, value):
        self.value = value
    def __lt__(self, other):
        rebind("x", Rebinding(-100))
        return self.value < other.value
    def __getitem__(self, i):
        rebind("x", Rebinding(-100))
        return self.value
    def __setitem__(self, i, v):
        self.value = v
    @property
    def a(self):
        rebind("x", Rebinding(-100))
        return self.value
    @a.setter
    def a(self, v):
        self.value = v

def chain(a, x, c):
    return a < x < c

def augsub(x, i, v):
    orig = x
    x[i] += v
    return orig.value, x.value

def augattr(x, v):
    orig = x
    x.a += v
    return orig.value, x.value

def multi(a):
    x = y = a
    return x is y

def consts():
    x = y = None
    return x is y

def walrus(xs):
    return [y for x in xs if (y := x)]

def with_(cm):
    with cm as y:
        return y is cm

async def awith(cm):
    async with cm as y:
        return y

class ACM:
    async def __aenter__(self):
        return "entered"
    async def __aexit__(self, *exc):
        return False

def match(s):
    match s:
        case 1: return "one"
        case [a, b]: return "pair"
        case {"k": v}: return "map"
        case D(name=n): return "D " + n
        case _: return "other"

class Boom(Exception):
    def __del__(self):
        released.append("boom")

def except_(n):
    try:
        try:
            raise Boom()
        except Boom as e:
            if n:
                raise
            return "caught"
    except Boom:
        return "reraised"

def except_star():
    try:
        raise ExceptionGroup("g", [ValueError(1), TypeError(2)])
    except* ValueError as e:
        r = [type(x).__name__ for x in e.exceptions]
    except* TypeError as e:
        r.append(type(e.exceptions[0]).__name__)
    return r

def run():
    out = []
    out.append(chain(D("a", 1), D("b", 2), D("c", 3)))
    out.append(chain(D("a", 3), D("b", 2), D("c", 3)))
    out.append(augsub(D("s", 1), 0, 5)[0])
    out.append(augsub(Rebinding(1), 0, 5))
    out.append(multi(D("m")))
    out.append(consts())
    out.append(walrus([0, 1, 2]))
    out.append(with_(D("w")))
    try:
        awith(ACM()).send(None)
    except StopIteration as e:
        out.append(e.value)
    out.append([match(s) for s in (1, [1, 2], {"k": 1}, D("d"), 7)])
    out.append([except_(0), except_(1)])
    out.append(except_star())
    # The second use sees the value the local held at the first read
    out.append(chain(Rebinding(1), Rebinding(2), Rebinding(0)))
    out.append(augattr(Rebinding(1), 5))
    return out

for _ in range(3):
    released.clear()
    r = run()
    print(r, sorted(released))
"""

COPY_ALIAS_OUTPUT = (
    "[True, False, 6, (6, -100), True, True, [1, 2], True, 'entered', "
    "['one', 'pair', 'map', 'D d', 'other'], ['caught', 'reraised'], "
    "['ValueError', 'TypeError'], False, (6, -100)] "
    "['a', 'a', 'b', 'b', 'boom', 'boom', 'c', 'c', 'd', 'm', 's', 'w']\n" * 3)


class CopyAliasTest(unittest.TestCase):
    """COPY without a second owner where one owner covers both uses (rir90 CA)"""

    def check_jit_modes(self, program, expected):
        from test.support import script_helper
        for mode in ("0", "always"):
            with self.subTest(jit=mode):
                result = script_helper.assert_python_ok("-c", program, PYTHON_JIT=mode)
                self.assertEqual(result.out.decode(), expected)

    def test_no_second_owner(self):
        # A stable local read is read again, and the reader borrows the
        # local; a constant is loaded again; the copy that an except
        # body's cleanup spends is the original, which RERAISE leaves
        def chain(a, b, c):
            return a < b < c
        def augsub(x, i, v):
            x[i] += v
        def augattr(o, v):
            o.a += v
        def multi(a):
            x = y = a
            return x, y
        def consts():
            x = y = None
            return x, y
        def walrus(xs):
            return [y for x in xs if (y := x)]
        def cleanup():
            try:
                one()
            except ValueError as e:
                one(e)
        class O:
            a = 1
        for f, args in ((chain, (1, 2, 3)), (augsub, ([1], 0, 1)),
                        (augattr, (O(), 1)), (multi, (1,)), (consts, ()),
                        (walrus, ([0, 1],)), (cleanup, ())):
            with self.subTest(f=f.__name__):
                f(*args)
                self.assertNotIn("Move.Copy", handlers(f))

    def test_two_spends_keep_a_second_owner(self):
        # Both LOAD_SPECIALs of a computed manager spend it
        def with_call(f):
            with f():
                pass
        class CM:
            def __enter__(self):
                return self
            def __exit__(self, *exc):
                return False
        with_call(CM)
        self.assertEqual(handlers(with_call).count("Move.Copy"), 1)

    @support.requires_refcounting
    def test_shapes_releases_and_rebinding(self):
        # Results, the values finalized, and second uses that must see the
        # value a local held at its first read when code in between
        # rebinds the local through f_locals
        self.check_jit_modes(COPY_ALIAS_PROGRAM, COPY_ALIAS_OUTPUT)


K = 3


def one():
    return 1


@unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
class GeneratorRecipientTest(unittest.TestCase):
    @unittest.skip("ForIter.Generator returns with the generator arms (SY)")
    def test_local_recipient_is_published_before_displacement_callback(self):
        events = []
        replacement = object()
        active = False

        class Displaced:
            def __del__(self):
                if active:
                    frame = sys._getframe(1)
                    events.append((frame.f_code, frame.f_locals["item"]))
                    frame.f_locals["item"] = replacement
                    gc.collect()

        def values():
            yield 11
            yield 22

        def collect(iterator):
            seen = []
            item = Displaced()
            for item in iterator:
                seen.append(item)
            return seen

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(collect(values()), [11, 22])
        self.assertIn("FOR_ITER_GEN", handlers(collect))
        word = next(row for row in get_ir(collect.__code__) if row[0] == "FOR_ITER")
        self.assertLess(word[1], nlocalsplus(collect))
        active = True
        self.assertEqual(collect(values()), [replacement, 22])
        self.assertEqual(events, [(collect.__code__, 11)])
        active = False
        # The same cache site still falls back for a different iterator type.
        self.assertEqual(collect(iter([31, 32])), [31, 32])
        self.assertEqual(collect(values()), [11, 22])
        observed = []

        def trace(frame, event, value):
            if frame.f_code is values.__code__ and event == "return" and value is not None:
                parent = frame.f_back
                observed.append(parent.f_locals["item"])
                parent.f_locals["item"] = replacement
                gc.collect()
            return trace

        sys.settrace(trace)
        try:
            self.assertEqual(collect(values()), [11, 22])
        finally:
            sys.settrace(None)
        self.assertEqual(len(observed), 2)

    @unittest.skip("ForIter.Generator returns with the generator arms (SY)")
    def test_scratch_and_discarded_generator_recipients(self):
        def pairs():
            yield (1, 2)
            yield (3, 4)

        def unpack(iterator):
            result = []
            for left, right in iterator:
                result.append(left + right)
            return result

        def discard(iterator):
            for item in iterator:
                pass

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(unpack(pairs()), [3, 7])
            self.assertIsNone(discard(pairs()))
        self.assertIn("FOR_ITER_GEN", handlers(unpack))
        self.assertIn("FOR_ITER_GEN", handlers(discard))
        word = next(row for row in get_ir(unpack.__code__) if row[0] == "FOR_ITER")
        self.assertGreaterEqual(word[1], nlocalsplus(unpack))
        self.assertEqual(unpack(iter([(5, 6)])), [11])
        self.assertIsNone(discard(iter([(5, 6)])))


class RegCfgTest(unittest.TestCase):
    """The passes over the register CFG (Python/regcfg_passes.c) and its
    compaction (Python/regcfg.c)"""

    def run_specialized(self, check):
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            check()

    def names(self, func):
        return [w[0] for w in words(func)]

    def ops(self, func):
        """The stack instructions that the words came from"""
        return origins(func)

    # a. Copy propagation

    def test_load_does_not_fold_under_a_global_or_a_call(self):
        # A generic LOAD_GLOBAL and a call may run Python code, which may
        # rebind x through frame.f_locals, so the load of x keeps its word
        # and the reader takes its value from a temporary
        # (CopyPropagationAcrossCodeTests in test_peepholer).
        def mul(x):
            return x * K
        def add(x):
            return x + one()
        for f in mul, add:
            self.assertIn("LocalRead.Bound", self.names(f))
            op = [w for w in words(f) if w[0].startswith(("Binary.", "Add."))][0]
            self.assertNotEqual(op[2][0], 0)
        self.run_specialized(lambda: self.assertEqual(mul(2), 6))
        self.run_specialized(lambda: self.assertEqual(add(2), 3))

    def test_redefinition_kills_the_copy(self):
        def copy(x):
            y = x
            x = x + 1
            return y
        def walrus(x):
            return x + (x := x + 1)
        # The first x of walrus is read before the store: it stays a load
        self.assertIn("LocalRead.Bound", self.names(walrus))
        self.run_specialized(lambda: self.assertEqual(copy(1), 1))
        self.run_specialized(lambda: self.assertEqual(walrus(1), 3))

    # b. Store elimination

    def test_store_elimination(self):
        def f(a, b):
            x = a + b
            return x
        self.assertEqual(words(f), [
            ("Add.Generic", 2, (0, 1)),
            ("Return.Empty", None, (2,)),
        ])
        self.run_specialized(lambda: self.assertEqual(f(1, 2), 3))

    def test_raising_producer_keeps_the_old_value(self):
        def fails(z):
            raise ValueError
        def call(z):
            try:
                z = fails(z)
            except ValueError:
                pass
            return z
        def add(z):
            try:
                z = z + 1
            except TypeError:
                pass
            return z
        self.run_specialized(lambda: self.assertEqual(call(5), 5))
        self.run_specialized(lambda: self.assertEqual(add("a"), "a"))

    def test_call_result_to_a_local(self):
        # The call's dst names the local: a Python callee's return, or the
        # C call itself, releases the local's old value
        class Counted:
            freed = 0
            def __del__(self):
                Counted.freed += 1
        def py(v):
            return v
        def f(py=py, fn=len, cls=Counted):
            x = cls()
            x = py(1)
            y = cls()
            y = fn("ab")
            return x, y
        def fails(z):
            raise ValueError
        def keeps(z, fn=fails):
            try:
                z = fn(z)
            except ValueError:
                pass
            return z
        self.assertNotIn("LocalWrite.Store", self.names(f))
        call = [w for w in words(f) if w[0].startswith("Call.")][1]
        self.assertEqual(call[1], 3)
        n = _testinternalcapi.SPECIALIZATION_THRESHOLD + 2
        for _ in range(n):
            self.assertEqual(f(), (1, 2))
            self.assertEqual(keeps(5), 5)
        support.gc_collect()  # For other GCs.
        self.assertEqual(Counted.freed, 2 * n)

    def test_pushed_frame_result_to_a_local(self):
        # The property arm and BINARY_OP_SUBSCR_GETITEM push the frame of
        # the getter, which returns to the local
        class C:
            @property
            def p(self):
                return 7
            def __getitem__(self, i):
                return i + 1
        def f(o):
            x = o.p
            y = o[1]
            return x, y
        self.run_specialized(lambda: self.assertEqual(f(C()), (7, 2)))

    def test_generator_keeps_the_loop_variable(self):
        # A generator's frame hands the slot of the loop variable each value
        # it yields, and at the end its return value; the loop variable
        # keeps the last value yielded
        def gen():
            yield 1
            yield 2
            return 3
        def f():
            for x in gen():
                pass
            return x
        self.run_specialized(lambda: self.assertEqual(f(), 2))

    # c. COPY, SWAP and POP_TOP

    def test_swap_renaming(self):
        def f(a, b):
            a, b = b, a
            return a - b
        self.assertNotIn("SWAP", self.names(f))
        self.run_specialized(lambda: self.assertEqual(f(1, 3), 2))

    def test_pop_top_of_a_pure_value(self):
        def f(x):
            x
            1
            return x
        self.assertNotIn("Retire.Close", self.names(f))
        # Each line keeps its event
        first = f.__code__.co_firstlineno
        _, events = trace(f, 0)
        self.assertEqual([e[2] - first for e in events if e[0] == "line"],
                         [1, 2, 3])

    def test_pop_top_retires_each_value_once(self):
        # A popped value is closed by its producer or a Retire.Close, never
        # by a POP_TOP word: here the intermediate objects of a dotted
        # import, each closed by the ImportFrom.FromLast that reads it last
        # and finalized exactly once
        deaths = []

        class Part:
            def __init__(self, depth):
                self.depth = depth
            def __getattr__(self, name):
                return Part(self.depth + 1)
            def __del__(self):
                deaths.append(self.depth)

        ns = {"__builtins__": {"__import__": lambda *args: Part(0)}}
        exec("def f():\n import m.m.m.m as x\n return x.depth", ns)
        f = ns["f"]
        self.assertIn("ImportFrom.FromLast", self.names(f))
        self.assertNotIn("POP_TOP", self.names(f))
        for _ in range(3):
            deaths.clear()
            self.assertEqual(f(), 3)
            gc.collect()
            self.assertEqual(sorted(deaths), [0, 1, 2, 3])

    def test_adjacent_retirements_share_a_word(self):
        # The three values below a with statement's handler retire on one
        # line: one Retire.Close closes them all, in pop order
        class Suppress:
            def __enter__(self):
                return self
            def __exit__(self, *exc):
                return True
        def f(cm):
            with cm:
                raise ValueError
            return 1
        retires = [w for w in get_ir(f.__code__) if w[0] == "Retire.Close"]
        self.assertIn(3, [w[1] for w in retires])
        for _ in range(3):
            self.assertEqual(f(Suppress()), 1)

    def test_a_cycle_of_moves_is_a_rotation(self):
        # An edge that renames its stack values in a cycle gets a Rotate.Cycle
        # word, which turns the owners in place
        class Point:
            __match_args__ = ("x", "y")
            def __init__(self, x, y):
                self.x, self.y = x, y
        def f(w):
            match w:
                case (Point(x1, y1), Point(x2, y2) as p2):
                    return (x1, y1, x2, y2, p2)
            return None
        words = [w[0] for w in get_ir(f.__code__)]
        self.assertIn("Rotate.Cycle", words)
        a, b = Point(1, 2), Point(3, 4)
        self.assertEqual(f([a, b]), (1, 2, 3, 4, b))

    def test_slots_do_not_creep(self):
        # IMPORT_FROM; SWAP 2; POP_TOP leaves the survivor above the slot
        # it vacates; the next output reuses that slot
        for n in (2, 50, 500):
            with self.subTest(parts=n):
                ns = {}
                exec("def f():\n import " + ".".join(["m"] * n) + " as x\n"
                     " return x", ns)
                ir = IRCode(ns["f"].__code__)
                self.assertLessEqual(ir.nslots - ir.nfixed, 2)

    def test_pop_top_of_a_call_is_folded(self):
        # A discarded call may return a counted object with __del__, so its
        # result is retired immediately via Retire.Close rather than parked in
        # the frame's discard slot.
        def f(g):
            g()
        self.assertIn("Retire.Close", self.names(f))
        self.assertNotIn("PUSH_NULL", self.names(f))

    def test_call_discard_across_source_lines(self):
        # A discarded call result is retired immediately before the next line
        # executes so finalizers run on the call's statement.
        def f(g):
            g()
            return 1
        self.assertIn("Retire.Close", self.names(f))
        self.assertNotIn("PUSH_NULL", self.names(f))
        call = next(word for word in get_ir(f.__code__) if word[0] == "Call.Generic+NO_SELF")
        self.assertNotEqual(call[1], IR_FIELD_MAX)
        first = f.__code__.co_firstlineno
        result, events = trace(f, lambda: object())
        self.assertEqual(result, 1)
        self.assertEqual([e[2] - first for e in events if e[0] == "line"],
                         [1, 2])

    # d. Truth folding in value context

    def test_truth_folding(self):
        def conj(o, b):
            return o.x and b
        def disj(o, b):
            return o.x or b
        self.assertIn(KEEP_IF_FALSE, modes(conj))
        self.assertIn(KEEP_IF_TRUE, modes(disj))
        for f in conj, disj:
            self.assertNotIn("Move.Copy", self.names(f))
            self.assertNotIn("Retire.Close", self.names(f))
        empty, full = [], [1]
        for x, b in ((empty, "b"), (full, "b"), (0, None), (2.5, 0)):
            o = types.SimpleNamespace(x=x)
            self.assertIs(conj(o, b), x and b)
            self.assertIs(disj(o, b), x or b)

        class Raises:
            def __bool__(self):
                raise ZeroDivisionError
        o = types.SimpleNamespace(x=Raises())
        for f in conj, disj:
            with self.assertRaises(ZeroDivisionError):
                f(o, 1)

    def test_truth_folding_of_a_local(self):
        # The flowgraph turns the COPY of a local into a second load, which
        # folds into the jump
        def disj(a, b):
            return a or b
        def window(a, b):
            return list((a or b(), 1))
        self.assertIn(KEEP_IF_TRUE, modes(disj))
        self.assertNotIn("Retire.Close", self.names(disj))
        empty, full = [], [1]
        for a in empty, full, 0, 2.5:
            self.assertIs(disj(a, full), a or full)
            self.assertEqual(window(a, lambda: full), [a or full, 1])

    # f. Compaction

    def test_compaction(self):
        # The stack is three deep at c + d, but a and b fold into the first
        # add and c and d into the second, so two temporaries are live
        def f(a, b, c, d):
            return (a + b) * (c + d)
        t = nlocalsplus(f)
        ir = IRCode(f.__code__)
        self.assertEqual(ir.nslots - ir.nfixed, 2)
        got = words(f)
        # Binary's operation is in its operand word, which its sources list
        # carries after the two values
        got[2] = (got[2][0], got[2][1], got[2][2][:2])
        self.assertEqual(got, [
            ("Add.Generic", t, (0, 1)),
            ("Add.Generic", t + 1, (2, 3)),
            ("Binary.Generic", t, (t, t + 1)),
            ("Return.Empty", None, (t,)),
        ])
        self.run_specialized(lambda: self.assertEqual(f(1, 2, 3, 4), 21))

    def test_frame_holds_the_handler_depth(self):
        # The unwinder puts the exception above the loop's iterator, at the
        # handler's depth, where no word of the try body writes
        def f(xs):
            for x in xs:
                try:
                    return 1 / x
                except ZeroDivisionError as e:
                    err = e
            return err
        self.assertEqual(f([0, 2]), 0.5)
        self.assertIsInstance(f([0]), ZeroDivisionError)

class IdentityTranslationTest(unittest.TestCase):
    """SWAP permutes the translator's value identities instead of running a
    word; an exceptional edge whose handler then finds its parameters
    elsewhere carries an ingress recipe, which the unwinder applies
    (Python/regcfg.c, _PyEval_ProcessError)"""

    @staticmethod
    def comp(xs):
        x = "outer"
        try:
            {x for x in xs}
        except (MemoryError, ZeroDivisionError):
            return "caught", x
        return "done", x

    def test_no_swap_words(self):
        def comp(xs):
            return [x for x in xs]
        def unpack(p):
            a, b = p
            return b
        for func in comp, unpack:
            with self.subTest(func=func.__name__):
                self.assertNotIn("SWAP", [w[0] for w in words(func)])
        self.assertEqual(comp((1, 2)), [1, 2])
        self.assertEqual(unpack((1, 2)), 2)

    def test_the_container_edge_carries_a_recipe(self):
        # Until GET_ITER takes the iterable, the comprehension's handler
        # finds it below its depth, where the set goes later: the recipe
        # moves it there
        words(self.comp)
        recipes = [entry[5] for entry in
                   _opcode.get_exception_entries(self.comp.__code__)
                   if entry[5]]
        self.assertEqual(len(recipes), 1)
        ((source, home),) = recipes[0]
        self.assertGreaterEqual(home, nlocalsplus(self.comp))
        self.assertGreater(source, home)

    def check_unwinds(self, fail, values=("outer",)):
        xs = [1, 2]
        before = sys.getrefcount(xs)
        caught, x = fail(xs)
        self.assertEqual(caught, "caught")
        self.assertIn(x, values)
        self.assertEqual(sys.getrefcount(xs), before)

    def test_unwind_applies_the_recipe(self):
        # The set's is the first allocation of the comprehension, unless the
        # runtime allocates first (a compile), so fail each of the first few
        _testcapi = import_helper.import_module("_testcapi")
        xs = [1, 2]
        before = sys.getrefcount(xs)
        results = set()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            for start in range(4):
                # Drain the set freelist so Build.Set hits the heap allocator.
                gc.collect()
                _testcapi.set_nomemory(start, start + 1)
                try:
                    result = self.comp(xs)
                except MemoryError:
                    result = None
                finally:
                    _testcapi.remove_mem_hooks()
                results.add(result)
        self.assertIn(("caught", "outer"), results)
        self.assertLessEqual(results, {("caught", "outer"), ("done", "outer"), None})
        self.assertEqual(sys.getrefcount(xs), before)

    def test_every_edge_unwinds(self):
        # An INSTRUCTION event that raises fails the word that it reports
        mon = sys.monitoring
        tool = mon.DEBUGGER_ID
        code = self.comp.__code__
        offsets = []
        mon.use_tool_id(tool, "test_ir")
        try:
            mon.register_callback(tool, mon.events.INSTRUCTION,
                                  lambda code, offset: offsets.append(offset))
            mon.set_local_events(tool, code, mon.events.INSTRUCTION)
            self.comp([1, 2])
            mon.set_local_events(tool, code, 0)
            for target in sorted(set(offsets)):
                def event(code, offset):
                    if offset == target:
                        raise ZeroDivisionError
                mon.register_callback(tool, mon.events.INSTRUCTION, event)
                mon.set_local_events(tool, code, mon.events.INSTRUCTION)
                def fail(xs):
                    try:
                        return self.comp(xs)
                    except ZeroDivisionError:
                        # Outside the try statement
                        return "caught", "outer"
                # The comprehension's handler restores x; after its range,
                # x keeps the last element
                with self.subTest(offset=target):
                    self.check_unwinds(fail, ("outer", 2))
                mon.set_local_events(tool, code, 0)
        finally:
            mon.set_local_events(tool, code, 0)
            mon.register_callback(tool, mon.events.INSTRUCTION, None)
            mon.free_tool_id(tool)


class MoveResolutionTest(unittest.TestCase):
    """Where allocation cannot give a value its home, resolution emits one
    Move instruction per parallel set of moves, so that every value keeps
    one owner (Python/regcfg.c, resolve_moves)"""

    class Manager:
        def __enter__(self):
            return self

        def __exit__(self, *exc):
            return False

    @staticmethod
    def moves(a, b, m, out):
        # The with statement stages its manager for __enter__; the second
        # comprehension's edge binds its parameters by a parallel move
        with m:
            out.append({x for x in a} <= {y for y in b})
        return out

    @staticmethod
    def cycle(a, b, c):
        # The mapping pattern with a rest copies its subject into a dict
        match b.real:
            case {0: 1, **rest}:
                return len(rest)
        return int(a <= b.real < c)

    @staticmethod
    def move_sets(func):
        """The (destinations, sources) of each Move word of func"""
        ir = get_ir(func.__code__, True)
        sets = []
        for i, word in enumerate(ir):
            if not word[0].startswith("Move."):
                continue
            ndst, nsrc = word[1], word[2]
            elements = list(word[3:])
            for operands in ir[i + 1:]:
                if operands[0] != "IR_OPERANDS":
                    break
                elements += operands[1:]
            sets.append((elements[:ndst], elements[ndst:ndst + nsrc]))
        return sets

    def sentinels(self):
        s1, s2 = object(), object()
        return s1, s2, [s1], [s1, s2], self.Manager()

    def counts(self, *objs):
        return [sys.getrefcount(o) for o in objs]

    def test_moves_are_move_words(self):
        self.moves([], [], self.Manager(), [])
        found = handlers(self.moves)
        self.assertIn("Move.Transfer", found)
        self.assertNotIn("SWAP", found)

    @unittest.skip("the one-pair Move of this function was GET_ITER's staging, which IterOpen no longer needs (FI)")
    def test_one_pair_is_one_word(self):
        # A set of one pair carries both homes in its head word
        self.moves([], [], self.Manager(), [])
        ir = get_ir(self.moves.__code__, True)
        singles = [i for i, word in enumerate(ir)
                   if word[0] == "Move.Transfer" and word[1:3] == (1, 1)]
        self.assertTrue(singles)
        for i in singles:
            self.assertNotEqual(ir[i + 1][0], "IR_OPERANDS")

    def test_moves_leave_one_owner(self):
        s1, s2, a, b, m = self.sentinels()
        before = self.counts(s1, s2, a, b, m)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(self.moves(a, b, m, []), [True])
            self.assertEqual(self.moves(b, a, m, []), [False])
        self.assertEqual(self.counts(s1, s2, a, b, m), before)

    def test_mapping_pattern_leaves_one_owner(self):
        class Real:
            def __init__(self, real):
                self.real = real
        b = Real(object())
        self.cycle(0, Real({0: 1, 2: 3}), 2)
        before = self.counts(b, b.real)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(self.cycle(0, Real({0: 1, 2: 3}), 2), 1)
            self.assertEqual(self.cycle(0, Real(1), 2), 1)
            self.assertEqual(self.cycle(0, Real(5), 2), 0)
            with self.assertRaises(TypeError):
                self.cycle(0, b, 2)
        self.assertEqual(self.counts(b, b.real), before)

    def test_cycle_recipe(self):
        # The unwinder's ingress recipe runs the same parallel move as the
        # Move word: a cycle with a chain whose last source is released.
        # No lowering emits a cycle now (the stack shuffles that did are
        # gone), so the recipe is given directly
        def frame(a, b, c, d, e):
            yield

        values = [object() for _ in range(5)]
        # The first call of counts holds one more reference in its loop
        self.counts(*values)
        before = self.counts(*values)
        gen = frame(*values)
        # a -> b -> c -> a, d -> e: e's value is released and d is vacated
        _testinternalcapi.apply_recipe(gen, [(0, 1), (1, 2), (2, 0), (3, 4)])
        homes = gen.gi_frame.f_locals
        self.assertEqual([homes[name] for name in "abce"],
                         [values[2], values[0], values[1], values[3]])
        self.assertNotIn("d", homes)
        # The frame holds a, b, c and d's value, and released e's
        self.assertEqual(self.counts(*values),
                         [n + 1 for n in before[:4]] + before[4:])
        del gen, homes
        self.assertEqual(self.counts(*values), before)

    def raise_at_each_word(self, func, args):
        # An INSTRUCTION event that raises fails the word that it reports,
        # the Move words of resolution included
        mon = sys.monitoring
        tool = mon.DEBUGGER_ID
        code = func.__code__
        offsets = []
        mon.use_tool_id(tool, "test_ir")
        try:
            mon.register_callback(tool, mon.events.INSTRUCTION,
                                  lambda code, offset: offsets.append(offset))
            mon.set_local_events(tool, code, mon.events.INSTRUCTION)
            func(*args())
            mon.set_local_events(tool, code, 0)
            # The first call to counts() after the traced run holds one extra
            # reference to an argument; the counts that follow are the baseline
            self.counts(*args())
            before = self.counts(*args())
            for target in sorted(set(offsets)):
                def event(code, offset):
                    if offset == target:
                        raise ZeroDivisionError
                mon.register_callback(tool, mon.events.INSTRUCTION, event)
                mon.set_local_events(tool, code, mon.events.INSTRUCTION)
                with self.subTest(offset=target):
                    with self.assertRaises(ZeroDivisionError):
                        func(*args())
                mon.set_local_events(tool, code, 0)
            self.assertEqual(self.counts(*args()), before)
        finally:
            mon.set_local_events(tool, code, 0)
            mon.register_callback(tool, mon.events.INSTRUCTION, None)
            mon.free_tool_id(tool)

    def test_every_move_unwinds(self):
        s1, s2, a, b, m = self.sentinels()
        self.raise_at_each_word(self.moves, lambda: (a, b, m, []))

    def test_every_cycle_word_unwinds(self):
        class Real:
            real = {0: 1, 2: 3}
        b = Real()
        self.raise_at_each_word(self.cycle, lambda: (0, b, 2))


class UnpackToLocalsTest(unittest.TestCase):
    """Unpacks whose targets are locals publish into them themselves: the
    store of an output names it the local (Python/regcfg_passes.c,
    _PyRegPass_StoreElim).  The word names its destinations in target
    order, the first target first."""

    def run_specialized(self, check):
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            check()

    def unpack_homes(self, func):
        "The destination homes of func's one unpack word"
        func.__code__  # a function lowers at its first call
        ir = get_ir(func.__code__)
        found = [i for i, w in enumerate(ir)
                 if w[0] in ("Unpack.Generic", "UnpackStar.Iterable")]
        self.assertEqual(len(found), 1)
        [(is_source, homes)] = _testinternalcapi.ir_span_probe(
            func.__code__, found[0])[0]
        self.assertFalse(is_source)
        return homes

    def names(self, func):
        return [w[0] for w in words(func)]

    def locals_of(self, func, targets):
        varnames = func.__code__.co_varnames
        return [varnames.index(c) for c in targets]

    def test_locals_are_the_destinations(self):
        def two(p):
            a, b = p
            return a + b
        def many(p):
            a, b, c, d = p
            return a + b + c + d
        def star(p):
            a, *b, c = p
            return a, b, c
        for func, targets, source in (
                (two, "ab", (1, 2)),
                (many, "abcd", (1, 2, 3, 4)),
                (star, "abc", (1, 2, 3, 4))):
            with self.subTest(func=func.__name__):
                func(source)
                self.assertNotIn("LocalWrite.Store", self.names(func))
                self.assertEqual(self.unpack_homes(func),
                                 self.locals_of(func, targets))
        self.run_specialized(lambda: self.assertEqual(two((1, 2)), 3))
        self.run_specialized(lambda: self.assertEqual(two([3, 4]), 7))
        self.run_specialized(lambda: self.assertEqual(many(range(4)), 6))
        self.run_specialized(
            lambda: self.assertEqual(star((1, 2, 3, 4)), (1, [2, 3], 4)))

    def test_any_locals(self):
        # Neither ascending nor adjacent locals matter: a span names homes
        def f(p):
            b = 0
            a, b = p
            return a, b
        def g(p):
            a = x = 0
            a, b = p
            return a, b, x
        for func, targets, source in ((f, "ab", (1, 2)), (g, "ab", (1, 2))):
            with self.subTest(func=func.__name__):
                func(source)
                names = self.names(func)
                # Only the stores before the unpack remain
                self.assertNotIn("LocalWrite.Store",
                                 names[names.index("Unpack.Generic"):])
                self.assertEqual(self.unpack_homes(func),
                                 self.locals_of(func, targets))
        self.assertEqual(f((1, 2)), (1, 2))
        self.assertEqual(g((1, 2)), (1, 2, 0))

    def test_the_last_of_a_repeated_target_wins(self):
        def f(p):
            a, a = p
            return a
        self.assertEqual(f((1, 2)), 2)
        self.assertEqual(f([3, 4]), 4)

    def test_store_on_another_line_stays(self):
        # A store on a line of its own keeps its line event
        def f(p):
            (a,
             b) = p
            return a + b
        f((1, 2))
        self.assertIn("LocalWrite.Store", self.names(f))
        self.run_specialized(lambda: self.assertEqual(f((1, 2)), 3))

    def test_other_targets_stay(self):
        class Box:
            pass
        def attribute(p, box):
            a, box.x = p
            return a, box.x
        def subscript(p, box):
            a, box[0] = p
            return a, box[0]
        def cell(p):
            def inner():
                return a
            a, b = p
            return inner, b
        box = Box()
        attribute((1, 2), box)
        subscript((1, 2), [0])
        cell((1, 2))
        for func, store in ((attribute, "AttrWrite.Generic"),
                            (subscript, "SetItem.Generic"),
                            (cell, "CellStore.Set")):
            with self.subTest(func=func.__name__):
                self.assertIn(store, self.names(func))
        self.run_specialized(
            lambda: self.assertEqual(attribute((1, 2), box), (1, 2)))
        self.run_specialized(
            lambda: self.assertEqual(subscript((1, 2), [0]), (1, 2)))
        inner, b = cell((1, 2))
        self.assertEqual((inner(), b), (1, 2))

    def test_nested_unpack(self):
        def f(p):
            a, (b, c) = p
            return a, b, c
        self.assertEqual(f((1, (2, 3))), (1, 2, 3))
        outer, inner = [w for w in words(f) if w[0] == "Unpack.Generic"]
        self.run_specialized(
            lambda: self.assertEqual(f((1, (2, 3))), (1, 2, 3)))


class AppendSourcesTest(unittest.TestCase):
    """LIST_APPEND, SET_ADD and MAP_ADD read the loop variable of an inlined
    comprehension in place (Python/register_ops)"""

    def refcounts(self, objs):
        # The specialized call borrows its argument where the cold one holds
        # a reference, so measure after the call site has specialized
        for _ in range(10):
            counts = [sys.getrefcount(o) for o in objs]
        return counts

    def sources(self, func, handler):
        found = [w for w in words(func) if w[0] == handler]
        self.assertEqual(len(found), 1)
        return found[0][2]

    def test_sources_are_the_loop_variable(self):
        def lst(xs):
            return [x for x in xs]
        def st(xs):
            return {x for x in xs}
        def dct(xs):
            return {k: k for k in xs}
        for func, handler, count in ((lst, "AddElement.Append", 1),
                                     (st, "AddElement.Add", 1),
                                     (dct, "AddEntry.Put", 2)):
            with self.subTest(handler=handler):
                loop_var = func.__code__.co_varnames.index(
                    "x" if func is not dct else "k")
                srcs = self.sources(func, handler)
                # The container, then the sources, which are the local
                self.assertEqual(srcs[1:], (loop_var,) * count)
                self.assertGreaterEqual(srcs[0], nlocalsplus(func))

    def rebind_x(self):
        # Rebinds the loop variable of the comprehension that called us
        sys._getframe(1).f_locals["x"] = "new"
        return True

    def test_body_rebinds_the_loop_variable(self):
        # The append reads the local after the body ran
        def lst(xs, rebind):
            return [x for x in xs if rebind()]
        def st(xs, rebind):
            return {x for x in xs if rebind()}
        def dct(xs, rebind):
            return {x: x for x in xs if rebind()}
        for func, expected in ((lst, ["new"] * 3), (st, {"new"}),
                               (dct, {"new": "new"})):
            with self.subTest(func=func.__name__):
                self.assertEqual(func([1, 2, 3], self.rebind_x), expected)

    def test_key_and_value_from_one_local(self):
        class Key:
            pass
        keys = [Key() for _ in range(3)]
        before = self.refcounts(keys)
        d = {k: k for k in keys}
        # The dict holds a reference for the key and one for the value
        self.assertEqual(self.refcounts(keys), [n + 2 for n in before])
        self.assertEqual(list(d.items()), list(zip(keys, keys)))
        del d
        self.assertEqual(self.refcounts(keys), before)

    def test_sources_are_counted_once_per_append(self):
        class Item:
            pass
        items = [Item() for _ in range(3)]
        before = self.refcounts(items)
        lst = [i for i in items]
        st = {i for i in items}
        self.assertEqual(self.refcounts(items), [n + 2 for n in before])
        del lst, st
        self.assertEqual(self.refcounts(items), before)

    def test_duplicate_keys(self):
        # The first key object stays, the last value wins, as in the stack
        # form of the comprehension
        a, b = "".join("ab"), "".join("ab")
        self.assertIsNot(a, b)
        d = {k: i for i, k in enumerate([a, b, a])}
        self.assertEqual(d, {"ab": 2})
        self.assertIs(list(d)[0], a)
        d = {k: k for k in (a, b)}
        self.assertIs(list(d)[0], a)
        self.assertIs(d["ab"], b)
        s = {k for k in (a, b)}
        self.assertIs(list(s)[0], a)

    def test_hash_and_eq_raise(self):
        class BadHash:
            def __hash__(self):
                raise ZeroDivisionError("hash")
        class BadEq:
            def __hash__(self):
                return 1
            def __eq__(self, other):
                raise ZeroDivisionError("eq")
        for bad in BadHash(), BadEq():
            first = BadEq() if isinstance(bad, BadEq) else None
            items = [first, bad] if first is not None else [bad]
            before = self.refcounts(items)
            for build in (lambda: {k: 1 for k in items},
                          lambda: {k: k for k in items},
                          lambda: {k for k in items}):
                with self.subTest(type=type(bad).__name__):
                    with self.assertRaises(ZeroDivisionError):
                        build()
                    # The failing add leaves nothing behind
                    self.assertEqual(self.refcounts(items), before)


def fused_names(func):
    """The TestBranch arms of the executing copy of func's code: a test and
    the jump on its answer"""
    return [h for h in handlers(func) if h.startswith("TestBranch")]


class FusedJumpTest(AssemblerTestCase):
    """A compare, contains or is test and the forward jump that consumes its
    bool are one word (register-ir-v2 section 4.3, step B6)."""

    def test_pairs_fuse(self):
        sources = (
            ("TestBranch.Generic", "a < b"),
            ("TestBranch.Generic", "a in b"),
            ("TestBranch.Identity", "a is b"),
        )
        for name, test in sources:
            for negated in ("", "not "):
                with self.subTest(test=test, negated=negated):
                    f = make_function(
                        f"def f(a, b):\n    if {negated}({test}):\n"
                        f"        return 1\n    return 2\n")
                    ir = handlers(f)
                    self.assertEqual(ir.count(name), 1)
                    self.assertFalse([h for h in ir
                                      if h.startswith("POP_JUMP")])
                    # The word is the jump in the disassembly: no word is
                    # a test of its own
                    self.assertFalse(
                        [i for i in dis.get_instructions(f)
                         if i.family in ("Compare", "Identity", "Contains")])

    def test_instrumentation_sees_a_jump(self):
        f = make_function("def f(a, b):\n    if a < b:\n        return 1\n"
                          "    return 2\n")
        self.assertEqual(fused_names(f), ["TestBranch.Generic"])
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID
        events = []
        sys.monitoring.use_tool_id(tool, "test_ir")
        try:
            for event, name in ((E.BRANCH_LEFT, "left"),
                                (E.BRANCH_RIGHT, "right")):
                sys.monitoring.register_callback(
                    tool, event,
                    lambda code, src, dst, name=name: events.append(name))
            sys.monitoring.set_local_events(tool, f.__code__,
                                            E.BRANCH_LEFT | E.BRANCH_RIGHT)
            self.assertEqual(f(1, 2), 1)
            self.assertEqual(f(2, 1), 2)
            self.assertEqual(f(1, 2), 1)
            self.assertTrue(_testinternalcapi.code_is_observed(f.__code__))
        finally:
            sys.monitoring.set_local_events(tool, f.__code__, 0)
            sys.monitoring.free_tool_id(tool)
        # "if a < b" jumps over the body when the test is false
        self.assertEqual(events, ["left", "right", "left"])
        self.assertEqual(f(2, 1), 2)

    def test_pair_on_two_lines_stays_unfused(self):
        # The jump keeps its own line, so that a line event for it, and
        # the position of an error, stay what the source says
        for lines, fused in (((1, 1), True), ((1, 2), False)):
            with self.subTest(lines=lines):
                end = self.Label()
                insts = [
                    ("RESUME", 0),
                    ("LOAD_FAST", 0, 1),
                    ("LOAD_FAST", 1, 1),
                    ("COMPARE_OP", 18, lines[0]),
                    ("POP_JUMP_IF_FALSE", end, lines[1]),
                    ("LOAD_SMALL_INT", 1, 3),
                    ("RETURN_VALUE", None, 3),
                    end,
                    ("LOAD_SMALL_INT", 2, 4),
                    ("RETURN_VALUE", None, 4),
                ]
                metadata = {"argcount": 2, "varnames": {"a": 0, "b": 1}}
                co = self.insts_to_code_object(insts, metadata)
                ir = [w[0] for w in get_ir(co, True)]
                self.assertEqual("TestBranch.Generic" in ir, fused)
                self.assertEqual("BranchTruth.Generic" in ir, not fused)
                f = types.FunctionType(co, {})
                self.assertEqual(f(1, 2), 1)
                self.assertEqual(f(2, 1), 2)

    def complete_metadata(self, metadata):
        for key in ("name", "qualname"):
            metadata.setdefault(key, key)
        metadata.setdefault("consts", {})
        for key in ("names", "varnames", "cellvars", "freevars"):
            metadata.setdefault(key, {})
        metadata.setdefault("fasthidden", None)
        for key in ("argcount", "posonlyargcount", "kwonlyargcount"):
            metadata.setdefault(key, 0)
        metadata.setdefault("firstlineno", 1)
        metadata.setdefault("filename", "fused.py")
        return metadata

    def insts_to_code_object(self, insts, metadata):
        metadata = self.complete_metadata(metadata)
        seq = self.seq_from_insts(insts)
        return self.get_code_object(metadata["filename"], seq, metadata)

    def test_far_target_stays_unfused(self):
        # The distance of a TestBranch word has 12 bits and a sign; a jump
        # that does not fit is relaxed: the word skips over a jump to the
        # target, and still tests and branches in one word
        source = ("def f(a, b):\n    if a < b:\n        a = a + b\n"
                  "        b = b + a\n    return a, b\n")
        far = make_function_with_reach(source, 0)
        near = make_function(source)
        self.assertEqual(fused_names(far), ["TestBranch.Generic"])
        self.assertEqual(fused_names(near), ["TestBranch.Generic"])
        for a, b in ((1, 2), (2, 1), (2, 2)):
            self.assertEqual(far(a, b), near(a, b))

    def run_cases(self, test, cases):
        """test is the source of an if on a and b; its result, with and
        without the jump, is the compare itself"""
        f = make_function(
            f"def f(a, b):\n    if {test}:\n        return 1\n    return 0\n")
        g = make_function(f"def g(a, b):\n    return bool({test})\n", "g")
        self.assertEqual(len(fused_names(f)), 1, test)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
            for a, b in cases:
                self.assertEqual(f(a, b), int(g(a, b)), (test, a, b))
        return f

    def test_comparisons(self):
        nan = float("nan")
        families = {
            "TestBranch.Int": [(1, 2), (2, 2), (3, 2)],
            "TestBranch.Float": [(1.5, 2.5), (2.5, 2.5), (nan, 1.0),
                                      (1.0, nan), (nan, nan)],
            "TestBranch.Str": [("a", "b"), ("b", "b"), ("c", "b")],
        }
        relations = {"<": "LT", "<=": "LE", ">": "GT", ">=": "GE", "==": "EQ", "!=": "NE"}
        for op, relation in relations.items():
            for negated in ("", "not "):
                for family, cases in families.items():
                    if family.endswith("Str") and op not in ("==", "!="):
                        continue
                    test = f"{negated}(a {op} b)"
                    with self.subTest(test=test, family=family):
                        f = self.run_cases(test, cases)
                        if SPECIALIZES:
                            # An arm per test; `not` is the word's sense
                            self.assertEqual(fused_names(f), [f"{family}_TEST_{relation}"])
                        # Operands of another type deoptimise the site
                        for a, b in ((None, None), (1, 2.5), (1.5, 2),
                                     ("a", "b")):
                            try:
                                expected = int(eval(test, {"a": a, "b": b}))
                            except TypeError:
                                with self.assertRaises(TypeError):
                                    f(a, b)
                            else:
                                self.assertEqual(f(a, b), expected)
                        for a, b in cases:
                            self.assertEqual(
                                f(a, b), int(eval(test, {"a": a, "b": b})))

    def test_contains_and_is(self):
        pool = [1, 2, 3]
        cases = {
            "a in b": [(1, {1, 2}), (5, {1, 2}), (1, {1: 2}), (5, {1: 2}),
                       (1, pool), (5, pool), ("a", "abc"), ("z", "abc")],
            "a not in b": [(1, {1, 2}), (5, {1, 2}), (1, {1: 2}), (5, {1: 2}),
                           (1, pool), (5, pool), ("a", "abc"), ("z", "abc")],
            "a is b": [(None, None), (1, None), (pool, pool), (pool, [1])],
            "a is not b": [(None, None), (1, None), (pool, pool), (pool, [1])],
        }
        for test, args in cases.items():
            with self.subTest(test=test):
                for sense in ("", "not "):
                    f = self.run_cases(f"{sense}({test})", args)
                    for a, b in args:
                        self.assertEqual(
                            f(a, b), int(eval(f"{sense}({test})",
                                              {"a": a, "b": b})))

    def test_specialised_sites_of_sets_and_dicts(self):
        f = make_function("def f(a, b):\n    if a in b:\n        return 1\n"
                          "    return 0\n")
        for container in ({1, 2}, {1: 2}):
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 3):
                self.assertEqual(f(1, container), 1)
                self.assertEqual(f(3, container), 0)
            if SPECIALIZES:
                self.assertEqual(len(fused_names(f)), 1)
        # An unhashable operand is the TypeError of the generic form
        with self.assertRaises(TypeError):
            f([], {1})
        self.assertEqual(f(1, [1]), 1)

    def test_errors_keep_their_line(self):
        f = make_function("def f(a, b):\n    x = 1\n    if a < b:\n"
                          "        return 1\n    return 0\n")
        try:
            f(1, None)
        except TypeError as exc:
            # assertRaises would drop the traceback
            self.assertEqual(exc.__traceback__.tb_next.tb_lineno, 3)
        else:
            self.fail("no TypeError")

    def test_line_events(self):
        f = make_function("def f(a, b):\n    if a < b:\n        return 1\n"
                          "    return 0\n")
        result, events = trace(f, 1, 2)
        self.assertEqual(result, 1)
        first = f.__code__.co_firstlineno
        self.assertEqual([lineno - first for event, _, lineno in events
                          if event == "line"], [1, 2])
        result, events = trace(f, 2, 1)
        self.assertEqual(result, 0)
        self.assertEqual([lineno - first for event, _, lineno in events
                          if event == "line"], [1, 3])

    def test_set_lineno_through_a_fused_word(self):
        f = make_function("def f(a, b):\n    if a < b:\n        a = 10\n"
                          "    return a\n")
        first = f.__code__.co_firstlineno
        seen = []

        def tracer(frame, event, arg):
            if frame.f_code is f.__code__ and event == "line":
                seen.append(frame.f_lineno - first)
                if frame.f_lineno - first == 1:
                    # Skip the if, and the body with it
                    frame.f_lineno = first + 3
            return tracer

        sys.settrace(tracer)
        try:
            self.assertEqual(f(1, 2), 1)
        finally:
            sys.settrace(None)
        # The body, which would make it 10, did not run
        self.assertEqual(seen[0], 1)

    def test_compare_without_the_bool_bit_stays_unfused(self):
        # Oparg 2 is "<" without the bit that says the result is a bool:
        # the jump tests the truth of an arbitrary result, so it is a jump
        # of its own.  Oparg 18 is the same test with the bit.
        class Odd:
            def __lt__(self, other):
                return []

        for oparg, fused in ((2, False), (18, True)):
            with self.subTest(oparg=oparg):
                end = self.Label()
                insts = [
                    ("RESUME", 0),
                    ("LOAD_FAST", 0, 1),
                    ("LOAD_FAST", 1, 1),
                    ("COMPARE_OP", oparg, 1),
                    ("POP_JUMP_IF_FALSE", end, 1),
                    ("LOAD_SMALL_INT", 1, 3),
                    ("RETURN_VALUE", None, 3),
                    end,
                    ("LOAD_SMALL_INT", 2, 4),
                    ("RETURN_VALUE", None, 4),
                ]
                co = self.insts_to_code_object(
                    insts, {"argcount": 2, "varnames": {"a": 0, "b": 1}})
                ir = [w[0] for w in get_ir(co, True)]
                self.assertEqual("TestBranch.Generic" in ir, fused)
                if not fused:
                    f = types.FunctionType(co, {})
                    # [] is false: the jump is taken
                    self.assertEqual(f(Odd(), 1), 2)

    def test_result_read_again_stays_unfused(self):
        f = make_function("def f(a, b):\n    x = a < b\n    if x:\n"
                          "        return x\n    return x\n")
        self.assertEqual(fused_names(f), [])
        self.assertIs(f(1, 2), True)
        self.assertIs(f(2, 1), False)
        # The jump uses the value that is also returned
        g = make_function("def g(a, b):\n    if (x := a in b):\n"
                          "        return x\n    return not x\n", "g")
        self.assertEqual(fused_names(g), [])
        self.assertIs(g(1, [1]), True)
        self.assertIs(g(2, [1]), True)

    def test_far_targets_of_every_kind(self):
        # Pairs of all three kinds, in a loop whose exit is also out of
        # reach, run the same as pairs that fuse
        source = ("def f(xs, y):\n    n = 0\n    for x in xs:\n"
                  "        if x < y:\n            n += 1\n"
                  "        if x in (1, 2):\n            n += 10\n"
                  "        if x is y:\n            n += 100\n"
                  "        if x != y:\n            n += 1000\n"
                  "    return n\n")
        far = make_function_with_reach(source, 0)
        near = make_function(source)
        self.assertEqual(len(fused_names(far)), 4)
        self.assertEqual(len(fused_names(near)), 4)
        xs = [0, 1, 2, 3] * 3
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(far(xs, 2), near(xs, 2))
        # Some reach: the jumps that do not fit are relaxed
        for reach in (1, 2, 3, 5):
            with self.subTest(reach=reach):
                some = make_function_with_reach(source, reach)
                self.assertLessEqual(len(fused_names(some)), 4)
                self.assertEqual(some(xs, 2), near(xs, 2))

    def test_results_of_other_types(self):
        class Rich:
            def __init__(self, result):
                self.result = result

            def __lt__(self, other):
                return self.result

            def __contains__(self, other):
                return self.result

        class Raises:
            def __bool__(self):
                raise ZeroDivisionError

        def lt(a, b):
            if a < b:
                return 1
            return 0

        def chain(a, b):
            if a < b <= 3:
                return 1
            return 0

        def contains(a, b):
            if a in b:
                return 1
            return 0

        for result in (True, False, 0, 3, "", "x", [], [0], None):
            for func, args in ((lt, (Rich(result), 1)),
                               (contains, (1, Rich(result)))):
                with self.subTest(func=func.__name__, result=result):
                    self.assertEqual(func(*args), int(bool(result)))
                    for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
                        func(*args)
                    self.assertEqual(func(*args), int(bool(result)))
        for func, args in ((lt, (Rich(Raises()), 1)),
                           (contains, (1, Rich(Raises())))):
            with self.subTest(func=func.__name__):
                for _ in range(3):
                    with self.assertRaises(ZeroDivisionError):
                        func(*args)
        for a, b, expected in ((1, 2, 1), (2, 2, 0), (1, 4, 0), (3, 3, 0)):
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
                self.assertEqual(chain(a, b), expected)

    def test_set_and_dict_sites_deoptimise(self):
        source = ("def f(a, b):\n    if a in b:\n        return 1\n"
                  "    return 0\n")
        threshold = _testinternalcapi.SPECIALIZATION_THRESHOLD + 3
        for container, name in (({1, 2}, "Set_CONTAINS"),
                                (frozenset({1, 2}), "Set_CONTAINS"),
                                ({1: 0, 2: 0}, "Dict_CONTAINS")):
            with self.subTest(container=type(container)):
                f = make_function(source)
                for _ in range(threshold):
                    self.assertEqual(f(1, container), 1)
                    self.assertEqual(f(3, container), 0)
                if SPECIALIZES:
                    self.assertEqual(handlers(f).count(f"TestBranch.{name}"), 1)
                # Another type deoptimises the site; it still answers right
                for other in ([1], (1,), range(2), {3: 0}, {3}):
                    self.assertEqual(f(1, other), int(1 in other))
                for _ in range(4 * threshold):
                    self.assertEqual(f(1, [1]), 1)
                    self.assertEqual(f(2, [1]), 0)

    def test_branch_events_with_disable(self):
        # DISABLE on one side of a fused site turns off that side only,
        # whether the site had specialised or not
        E = sys.monitoring.events
        tool = sys.monitoring.DEBUGGER_ID
        for warm in (False, True):
            f = make_function("def f(a, b):\n    if a < b:\n        return 1\n"
                              "    return 0\n")
            if warm:
                for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
                    f(1, 2)
                    f(2, 1)
            with self.subTest(warm=warm):
                events = []

                def left(code, src, dst):
                    events.append("left")
                    return sys.monitoring.DISABLE

                def right(code, src, dst):
                    events.append("right")

                sys.monitoring.use_tool_id(tool, "test_ir")
                try:
                    sys.monitoring.register_callback(tool, E.BRANCH_LEFT, left)
                    sys.monitoring.register_callback(tool, E.BRANCH_RIGHT, right)
                    sys.monitoring.set_local_events(
                        tool, f.__code__, E.BRANCH_LEFT | E.BRANCH_RIGHT)
                    for _ in range(4):
                        self.assertEqual(f(1, 2), 1)
                        self.assertEqual(f(2, 1), 0)
                    sys.monitoring.restart_events()
                    self.assertEqual(f(1, 2), 1)
                    if warm:
                        self.assertTrue(
                            _testinternalcapi.code_is_observed(f.__code__))
                finally:
                    sys.monitoring.set_local_events(tool, f.__code__, 0)
                    sys.monitoring.register_callback(tool, E.BRANCH_LEFT, None)
                    sys.monitoring.register_callback(tool, E.BRANCH_RIGHT, None)
                    sys.monitoring.free_tool_id(tool)
                # "left" is disabled after its first event until restart
                self.assertEqual(events.count("right"), 4)
                self.assertEqual(events.count("left"), 2)
                self.assertEqual(f(2, 1), 0)

    def test_set_lineno_around_a_fused_word(self):
        # Lines, counted from the def: 1 r = 0, 2 the fused if, 3 its body,
        # 4 the tail.  Jump from one to another, once.
        source = ("def f(a, b):\n    r = 0\n    if a < b:\n"
                  "        r = 1\n    r += 10\n    return r\n")
        cases = ((2, 4, 1, 2, 10), (2, 3, 2, 1, 11), (3, 2, 1, 2, 11),
                 (3, 4, 1, 2, 10), (4, 2, 1, 2, 11), (4, 2, 2, 1, 10))
        for src, dst, a, b, expected in cases:
            with self.subTest(src=src, dst=dst, a=a, b=b):
                g = make_function(source)
                first = g.__code__.co_firstlineno
                done = []

                def tracer(frame, event, arg):
                    if frame.f_code is g.__code__ and event == "line":
                        if frame.f_lineno - first == src and not done:
                            done.append(True)
                            frame.f_lineno = first + dst
                    return tracer

                sys.settrace(tracer)
                try:
                    result = g(a, b)
                finally:
                    sys.settrace(None)
                self.assertEqual(result, expected)


if __name__ == "__main__":
    unittest.main()
