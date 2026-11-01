"""Tests for the register IR (Include/internal/pycore_ir.h) that the
assembler (Python/assemble.c) emits."""

import dis
import gc
import inspect
import io
import json
import marshal
import operator
import os
import platform
import sys
import sysconfig
import types
import unittest
import weakref
from test import support
from test.support import import_helper
from test.support.bytecode_helper import encode_words
from test.support.script_helper import assert_python_ok

_testinternalcapi = import_helper.import_module("_testinternalcapi")
get_ir = _testinternalcapi.get_ir

# The free-threaded build does not specialise the IR.
SPECIALIZES = not support.Py_GIL_DISABLED
# Include/internal/pycore_ir.h
IR_MAX_SLOTS = 4095
IR_FIELD_MAX = 4095
IR_MAX_FORWARD = 2047


def handlers(func):
    """The handlers of the executing copy of func's code"""
    return [word[0] for word in get_ir(func.__code__, True)]


def nlocalsplus(func):
    return len(_testinternalcapi.get_co_localskinds(func.__code__))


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


class C:
    attr = 5


class AssemblerTest(unittest.TestCase):

    def check_offsets(self, func):
        # An instruction per word, at the word's index, and line ranges
        # that cover the words
        nwords = len(func.__code__.co_code) // 8
        self.assertEqual(len(get_ir(func.__code__)), nwords)
        self.assertEqual([instr.offset for instr in dis.get_instructions(func)],
                         list(range(nwords)))
        ranges = [(start, end) for start, end, _ in func.__code__.co_lines()]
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
                    if instr.opname == "CONTAINS_OP"][0]
        self.assertEqual(contains.dst, base)
        self.assertEqual(contains.srcs, (base, base + 1))
        o = types.SimpleNamespace(x=1, y=[1])
        self.assertTrue(f(o, o))

    def test_borrowed_load_folds(self):
        # The load of the owner has no word: LOAD_ATTR reads the local
        def f(o):
            return o.attr
        ir = get_ir(f.__code__)
        self.assertNotIn("LOAD_FAST_BORROW", [word[0] for word in ir])
        attr = [word for word in ir if word[0] == "LOAD_ATTR"][0]
        self.assertEqual(attr[1], nlocalsplus(f))
        self.assertEqual(attr[2], 0)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), 5)
        if SPECIALIZES:
            self.assertNotIn("LOAD_ATTR", handlers(f))
        # The words of the code object stay as the compiler emitted them
        self.assertEqual(get_ir(f.__code__), ir)

    def test_deopt_after_borrowing_a_local(self):
        # A Py_STACKREF_DEBUG build aborts when the frame closes a local
        # whose borrow a deoptimising LOAD_ATTR left out.
        def f(o):
            try:
                return o.attr
            except AttributeError:
                return None
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), 5)
        if SPECIALIZES:
            self.assertNotIn("LOAD_ATTR", handlers(f))
        for _ in range(3):
            self.assertIsNone(f(object()))

    def test_exception_from_a_pushed_frame(self):
        # LOAD_ATTR_PROPERTY pushes the frame of the getter.  When the getter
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
            self.assertIn("LOAD_ATTR_PROPERTY", handlers(f))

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
        # One event per word from the first RESUME on, at its index
        def f(o):
            return o.attr
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), 5)
        result, events = trace(f, C(), opcodes=True)
        self.assertEqual(result, 5)
        lasti = list(range(1, len(get_ir(f.__code__))))
        self.assertEqual([e[1] for e in events if e[0] == "opcode"], lasti)
        self.assertEqual(f(C()), 5)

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
    def test_yield_to_each_kind_of_resumer(self):
        # A yield returns past the instruction that resumed the generator:
        # FOR_ITER_GEN, SEND_GEN or the trampoline of a C-level next().  One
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
        self.assertIn("SEND_GEN", handlers(delegate))

    @unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
    def test_compare_and_branch(self):
        # A specialised compare and the jump that consumes its result keep
        # a word each.
        source = ("def f(xs, y):\n"
                  "    n = 0\n"
                  "    for x in xs:\n"
                  "        if x == y or y == x:\n"
                  "            n += 1\n"
                  "        if x != y:\n"
                  "            n += 10\n"
                  "    return n\n")
        cases = (([1, 2, 3], 2, "COMPARE_OP_INT"),
                 ([1.5, 2.5], 2.5, "COMPARE_OP_FLOAT"),
                 (["a", "b"], "b", "COMPARE_OP_STR"))
        for xs, y, handler in cases:
            with self.subTest(handler=handler):
                f = make_function(source)
                xs = xs * _testinternalcapi.SPECIALIZATION_THRESHOLD
                expected = xs.count(y) + 10 * (len(xs) - xs.count(y))
                self.assertEqual(f(xs, y), expected)
                ir = handlers(f)
                self.assertEqual(ir.count(handler), 3)
                # The jumps test the bool that the compare makes
                self.assertIn("POP_JUMP_IF_FALSE_BOOL", ir)
                self.assertIn("POP_JUMP_IF_TRUE_BOOL", ir)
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
        self.assertIn("COMPARE_OP_INT", handlers(f))
        jump = [instr for instr in dis.get_instructions(f)
                if instr.opname.startswith("POP_JUMP_IF_")][0]
        if_true = jump.opname == "POP_JUMP_IF_TRUE"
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
                        events.append(name) if src == jump.offset else None)
            sys.monitoring.set_local_events(tool, f.__code__,
                                            E.BRANCH_LEFT | E.BRANCH_RIGHT)
            self.assertEqual(f(xs), len(xs) // 3)
            ir = handlers(f)
        finally:
            sys.monitoring.set_local_events(tool, f.__code__, 0)
            sys.monitoring.free_tool_id(tool)
        self.assertEqual(events, expected)
        self.assertIn("COMPARE_OP_INT", ir)
        self.assertEqual(f(xs), len(xs) // 3)

    def test_f_lasti(self):
        def f():
            return sys._getframe().f_lasti
        load_attr = [instr for instr in dis.get_instructions(f)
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
        self.assertGreater(len(f.__code__.co_code) // 8, 65535)
        self.assertGreater(f.__code__.co_names.index("attr"), IR_FIELD_MAX)
        ir = get_ir(f.__code__)
        # The last LOAD_CONST, which may push its constant inline, names it
        # through CD
        index = [k for k, word in enumerate(ir)
                 if word[0].startswith("LOAD_CONST")][-1]
        _, _, _, c, d = ir[index]
        arg = list(dis.get_instructions(f))[index].arg
        self.assertGreater(arg, IR_FIELD_MAX)
        self.assertEqual(d << 12 | c, arg)
        self.check_offsets(f)

        # The handlers that run the LOAD_ATTR: specialised, deoptimised and
        # instrumented
        class D:
            attr = 6
        last = nconsts - 1 + 0.5
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(C()), (last, 5))
        if SPECIALIZES:
            self.assertNotIn("LOAD_ATTR", handlers(f))
        self.assertEqual(f(D()), (last, 6))
        lines = 0

        def tracer(frame, event, arg):
            nonlocal lines
            lines += event == "line"
            return tracer

        sys.settrace(tracer)
        try:
            result = f(C())
        finally:
            sys.settrace(None)
        self.assertEqual(result, (last, 5))
        self.assertEqual(lines, nnames + nconsts + 1)

    def test_slot_limit(self):
        # Locals, cells, free variables and the stack share IR_MAX_SLOTS
        # slots; code that needs more does not compile.
        def make(nlocals):
            source = ("def f():\n"
                      + "".join(f"    v{i} = {i}\n" for i in range(nlocals))
                      + "    return [v0]\n")
            return make_function(source)
        # The list's window is the one temporary
        stacksize = make(1).__code__.co_stacksize
        self.assertEqual(stacksize, 1)
        f = make(IR_MAX_SLOTS - stacksize)
        self.assertEqual(f.__code__.co_nlocals + f.__code__.co_stacksize,
                         IR_MAX_SLOTS)
        self.assertEqual(f(), [0])
        with self.assertRaisesRegex(SystemError, "slots"):
            make(IR_MAX_SLOTS - stacksize + 1)

    def test_shared_feedback_entry(self):
        # The sites past the IR_FIELD_MAX-th share entry 0: they never
        # specialise, and those with a static operand run a NOFB form that
        # carries it in the word.
        class O:
            attr = 5
            other = 7
        nsites = IR_FIELD_MAX + 10
        source = ("def f(o, n):\n"
                  + "".join(f"    x = o.attr\n" for i in range(nsites))
                  + "    return (o.attr - o.other, o.other // n,\n"
                  + "            o.attr < o.other, 5 in [o.attr])\n")
        f = make_function(source)
        expected = (-2, 3, True, True)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(O(), 2), expected)
        load_attrs = [instr for instr in dis.get_instructions(f)
                      if instr.opname == "LOAD_ATTR"]
        self.assertEqual([instr.fb for instr in load_attrs[:3]], [1, 2, 3])
        shared = load_attrs[IR_FIELD_MAX:]
        self.assertEqual({instr.fb for instr in shared}, {None})
        self.assertEqual({instr.handler for instr in shared},
                         {"LOAD_ATTR_NOFB"})
        self.assertEqual({instr.argval for instr in shared},
                         {"attr", "other"})
        ir = handlers(f)
        if SPECIALIZES:
            self.assertNotEqual(ir[load_attrs[0].offset], "LOAD_ATTR")
        self.assertEqual({ir[instr.offset] for instr in shared},
                         {"LOAD_ATTR_NOFB"})
        for name in ("BINARY_OP_SUBTRACT", "BINARY_OP_FLOOR_DIVIDE",
                     "COMPARE_OP_NOFB", "CONTAINS_OP_NOFB"):
            self.assertIn(name, ir)
        # Other operands take the generic paths
        self.assertEqual(f(O(), 2.0), (-2, 3.0, True, True))
        with self.assertRaises(ZeroDivisionError):
            f(O(), 0)
        # The shared entry holds nothing that dis could show
        dis.dis(f, adaptive=True, show_caches=True, file=io.StringIO())

    def test_sizeof(self):
        # The first call makes the executing copy
        code = compile("x = [i for i in range(3)]", "<test>", "exec")
        before = sys.getsizeof(code)
        exec(code, {})
        self.assertGreater(sys.getsizeof(code), before)

    def test_constructor_checks_the_words(self):
        def f(a):
            return a.attr
        code = f.__code__
        words = get_ir(code)
        index = [k for k, word in enumerate(words) if word[0] == "LOAD_ATTR"][0]
        _, a, b, c, d = words[index]

        def with_word(word):
            return code.co_code[:8 * index] + encode_words(word) \
                + code.co_code[8 * (index + 1):]

        nslots = nlocalsplus(f) + code.co_stacksize
        with self.assertRaisesRegex(ValueError, "slot"):
            code.replace(co_code=with_word(("LOAD_ATTR", nslots, b, c, d)))
        with self.assertRaisesRegex(ValueError, "feedback"):
            code.replace(co_code=with_word(("LOAD_ATTR", a, b, IR_FIELD_MAX, d)))
        with self.assertRaisesRegex(ValueError, "malformed"):
            code.replace(co_code=code.co_code + b"\0")
        self.assertEqual(code.replace(co_code=with_word(("LOAD_ATTR", a, b, c, d))),
                         code)

    def test_binary_op_handlers(self):
        # BINARY_OP runs the handler of its operation
        def f(a, b):
            a -= b
            return a - b, a * b
        ir = [word[0] for word in get_ir(f.__code__)]
        self.assertEqual(ir.count("BINARY_OP_SUBTRACT"), 1)
        self.assertIn("BINARY_OP_INPLACE_SUBTRACT", ir)
        self.assertIn("BINARY_OP_MULTIPLY", ir)
        self.assertEqual(f(7, 2), (3, 10))
        self.assertEqual(f(7.0, 2), (3.0, 10.0))
        ops = [instr.opname for instr in dis.get_instructions(f)]
        self.assertNotIn("BINARY_OP_SUBTRACT", ops)
        self.assertEqual(ops.count("BINARY_OP"), 3)

    @unittest.skipUnless(SPECIALIZES, "the IR is not specialised")
    def test_binary_op_deopt(self):
        # A specialisation of BINARY_OP deoptimises to the handler of its own
        # operation, which the specialiser installs when it gives up.
        class Sub:
            def __sub__(self, other):
                return "sub"
            def __rsub__(self, other):
                return "rsub"
            def __add__(self, other):
                return "add"

        def f(a, b):
            return a - b
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(3, 1), 2)
        self.assertIn("BINARY_OP_SUBTRACT_INT", handlers(f))
        self.assertEqual(f(Sub(), 1), "sub")
        self.assertEqual(f(1, Sub()), "rsub")
        # Each deoptimisation advances the counter of the specialisation
        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN + 1):
            self.assertEqual(f(Sub(), 1), "sub")
        self.assertIn("BINARY_OP_SUBTRACT", handlers(f))
        self.assertNotIn("BINARY_OP_SUBTRACT_INT", handlers(f))
        self.assertEqual(f(3, 1), 2)


def relaxed_compile(source):
    """The namespace of source compiled with every loop relaxed"""
    old = _testinternalcapi.set_ir_max_forward(0)
    try:
        namespace = {}
        exec(source, namespace)
    finally:
        _testinternalcapi.set_ir_max_forward(old)
    return namespace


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
            if word[0] != "IR_JUMP":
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
        index, jumps = self.relaxed(f, "FOR_ITER")
        self.assertEqual(jumps, ["IR_JUMP"] * 3)
        # The loop exits by distance 1, to the second jump
        self.assertEqual(list(dis.get_instructions(f))[index].arg, 1)
        AssemblerTest.check_offsets(self, f)

        # A generator returns to the second jump
        f = make_function(source)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(f(gen(4)), 6 * nlines)
        if SPECIALIZES:
            self.assertEqual(handlers(f)[index], "FOR_ITER_GEN")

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
            _, jumps = self.relaxed(namespace[name], "SEND")
            self.assertEqual(jumps, ["IR_JUMP"] * 2)
        expected = [1, 5, "done", "stop", "a", "b"]
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(namespace["run"](), expected)
        if SPECIALIZES:
            self.assertIn("SEND_GEN", handlers(namespace["outer"]))

    def test_events_of_a_relaxed_loop(self):
        # The jumps that relaxation adds have no events, and the branches of
        # the loop go where they would without them.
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
        self.assertEqual(self.relaxed(relaxed, "FOR_ITER")[1], ["IR_JUMP"] * 3)
        self.assertEqual(self.relaxed(plain, "FOR_ITER")[1], [])

        def canonical(func, offset):
            # The index of the word at offset among the words that are not
            # IR_JUMP
            ir = get_ir(func.__code__)
            self.assertNotEqual(ir[offset][0], "IR_JUMP")
            return offset - sum(word[0] == "IR_JUMP" for word in ir[:offset])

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
                            events.append((event, canonical(func, src),
                                           canonical(func, dst))))
                sys.monitoring.set_local_events(
                    tool, func.__code__,
                    E.BRANCH_LEFT | E.BRANCH_RIGHT | E.JUMP)
                self.assertEqual(func([0, 1, 1]), 2)
            finally:
                sys.monitoring.set_local_events(tool, func.__code__, 0)
                sys.monitoring.free_tool_id(tool)
            return events

        def opcodes(func):
            result, events = trace(func, [0, 1, 1], opcodes=True)
            return result, [(event, canonical(func, lasti), line)
                            for event, lasti, line in events]

        self.assertEqual(branches(relaxed), branches(plain))
        self.assertEqual(opcodes(relaxed), opcodes(plain))



def words(func):
    """The handler and slot fields of each word of func, RESUME excluded:
    (handler, dst or None, srcs)"""
    return [(instr.handler, instr.dst, instr.srcs)
            for instr in dis.get_instructions(func)
            if instr.opname != "RESUME"]


class FoldTest(unittest.TestCase):
    """Loads folded into the next word (Python/regcfg_passes.c)"""

    def test_attribute_sum(self):
        # boil/design/06-architecture-v2.md, section 2.2
        def g(o):
            return o.x + o.y
        t = nlocalsplus(g)
        self.assertEqual(words(g), [
            ("LOAD_ATTR", t, (0,)),
            ("LOAD_ATTR", t + 1, (0,)),
            ("BINARY_OP_ADD", t, (t, t + 1)),
            ("RETURN_VALUE", None, (t,)),
        ])
        o = types.SimpleNamespace(x=2, y=3)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            self.assertEqual(g(o), 5)

    @support.requires_refcounting
    def test_return_local(self):
        # RETURN_VALUE takes a new reference to the local before the frame
        # releases its locals
        def f(x):
            return x
        def g():
            y = [1, 2]
            return y
        self.assertEqual(words(f), [("RETURN_VALUE", None, (0,))])
        self.assertEqual(words(g)[-1], ("RETURN_VALUE", None, (0,)))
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
        self.assertNotIn("LOAD_FAST_BORROW", [w[0] for w in words(f)])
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
        self.assertEqual(words(f)[0], ("POP_JUMP_IF_FALSE", None, (0,)))
        self.assertEqual(words(g)[0], ("POP_JUMP_IF_TRUE", None, (0,)))
        for func in f, g:
            names = [instr.opname for instr in dis.get_instructions(func)]
            self.assertNotIn("TO_BOOL", names)
            self.assertNotIn("UNARY_NOT", names)

    def test_copy_of_a_local_is_a_load(self):
        # The second load folds into the jump, so no COPY is left
        def f(x, y):
            return x and y
        def g(o):
            o.a += 1
        for func in f, g:
            names = [instr.opname for instr in dis.get_instructions(func)]
            self.assertNotIn("COPY", names)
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
                self.assertIn(f"POP_JUMP_IF_FALSE_{kind}", handlers(f))
                self.assertIn(f"POP_JUMP_IF_TRUE_{kind}", handlers(g))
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
                if instr.opname.startswith("POP_JUMP_IF_")][0]
        if_true = jump.opname == "POP_JUMP_IF_TRUE"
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
                        events.append(name) if src == jump.offset else None)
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
            ("BINARY_OP_ADD", 2, (0, 1)),
            ("RETURN_VALUE", None, (2,)),
        ])
        self.assertEqual(t, 3)
        self.run_specialized(lambda: self.assertEqual(f(1, 2), 3))
        self.run_specialized(lambda: self.assertEqual(f("a", "b"), "ab"))

    def test_copy_before_the_store_to_its_source(self):
        # The store to y is folded into the load of x; the later store to x
        # must not change y.
        def f(x):
            y = x
            x = x + 1
            return y
        self.assertNotIn("STORE_FAST", [w[0] for w in words(f)])
        self.run_specialized(lambda: self.assertEqual(f(1), 1))

    def test_loop_index(self):
        def f(a, b):
            total = 0.0
            for i in range(len(a)):
                total += a[i] * b[i]
            return total
        handlers = [w[0] for w in words(f)]
        self.assertNotIn("STORE_FAST", handlers)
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
        # The frame-state simulation (frameobject.c) pops the result of a
        # word that stores it.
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


K = 3


def one():
    return 1


class RegCfgTest(unittest.TestCase):
    """The passes over the register CFG (Python/regcfg_passes.c) and its
    compaction (Python/regcfg.c)"""

    def run_specialized(self, check):
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            check()

    def names(self, func):
        return [w[0] for w in words(func)]

    # a. Copy propagation

    def test_load_folds_under_a_global_and_a_call(self):
        def mul(x):
            return x * K
        def add(x):
            return x + one()
        for f in mul, add:
            self.assertNotIn("LOAD_FAST_BORROW", self.names(f))
            op = [w for w in words(f) if w[0].startswith("BINARY_OP")][0]
            self.assertEqual(op[2][0], 0)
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
        self.assertIn("LOAD_FAST", self.names(walrus))
        self.run_specialized(lambda: self.assertEqual(copy(1), 1))
        self.run_specialized(lambda: self.assertEqual(walrus(1), 3))

    # b. Store elimination

    def test_store_elimination(self):
        def f(a, b):
            x = a + b
            return x
        self.assertEqual(words(f), [
            ("BINARY_OP_ADD", 2, (0, 1)),
            ("RETURN_VALUE", None, (2,)),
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
        def f():
            x = Counted()
            x = py(1)
            y = Counted()
            y = len("ab")
            return x, y
        def fails(z):
            raise ValueError
        def keeps(z):
            try:
                z = fails(z)
            except ValueError:
                pass
            return z
        self.assertNotIn("STORE_FAST", self.names(f))
        call = [w for w in words(f) if w[0].startswith("CALL")][1]
        self.assertEqual(call[1], 0)
        n = _testinternalcapi.SPECIALIZATION_THRESHOLD + 2
        for _ in range(n):
            self.assertEqual(f(), (1, 2))
            self.assertEqual(keeps(5), 5)
        support.gc_collect()  # For other GCs.
        self.assertEqual(Counted.freed, 2 * n)

    def test_pushed_frame_result_to_a_local(self):
        # LOAD_ATTR_PROPERTY and BINARY_OP_SUBSCR_GETITEM push the frame of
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
        self.assertNotIn("POP_TOP", self.names(f))
        # Each line keeps its event
        first = f.__code__.co_firstlineno
        _, events = trace(f, 0)
        self.assertEqual([e[2] - first for e in events if e[0] == "line"],
                         [1, 2, 3])

    def test_pop_top_of_a_call_stays(self):
        def f(g):
            g()
        self.assertIn("POP_TOP", self.names(f))

    # d. Truth folding in value context

    def test_truth_folding(self):
        def conj(o, b):
            return o.x and b
        def disj(o, b):
            return o.x or b
        self.assertIn("JUMP_IF_FALSE_OR_POP", self.names(conj))
        self.assertIn("JUMP_IF_TRUE_OR_POP", self.names(disj))
        for f in conj, disj:
            self.assertNotIn("COPY", self.names(f))
            self.assertNotIn("POP_TOP", self.names(f))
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
        self.assertIn("JUMP_IF_TRUE_OR_POP", self.names(disj))
        self.assertNotIn("POP_TOP", self.names(disj))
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
        self.assertEqual(f.__code__.co_stacksize, 2)
        self.assertEqual(words(f), [
            ("BINARY_OP_ADD", t, (0, 1)),
            ("BINARY_OP_ADD", t + 1, (2, 3)),
            ("BINARY_OP_MULTIPLY", t, (t, t + 1)),
            ("RETURN_VALUE", None, (t,)),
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


@unittest.skipUnless(
    sys.platform == "linux" and platform.machine() == "x86_64"
    and not support.Py_GIL_DISABLED and not sysconfig.get_config_var("Py_STATS")
    and vars(_testinternalcapi).get("TAGGED_VALUES", False),
    "the scalar prefix requires Linux x86-64, GIL, inline values and no stats")
class JitPrefixTest(unittest.TestCase):
    # Compile afresh: the execution copy and its entry count belong to code,
    # rather than to each function made from a shared nested code object.
    source = "def f(i, j):\n return 1.0 / (((i+j)*(i+j+1)//2)+i+1)\n"

    def fresh(self, source=None, name="f"):
        return make_function(self.source if source is None else source, name)

    def info(self, f):
        return _testinternalcapi.jit_prefix_info(f.__code__)

    @staticmethod
    def oracle(i, j):
        a = operator.add(i, j)
        b = operator.add(operator.add(i, j), 1)
        c = operator.floordiv(operator.mul(a, b), 2)
        return operator.truediv(1.0, operator.add(operator.add(c, i), 1))

    def activate(self, f):
        for i in range(80):
            self.assertEqual(f(i, 2), self.oracle(i, 2))
        state = self.info(f)
        self.assertTrue(state["active"])
        self.assertTrue(state["success_seen"])
        self.assertEqual(state["eligible_entries"], 64)
        return state

    def check_decline(self, result, continuation=2):
        self.assertEqual(result["entered"], 0)
        for key in ("slots_unchanged", "locals_unchanged", "owners_unchanged",
                    "exception_unchanged"):
            self.assertEqual(result[key], 1, key)
        self.assertEqual(result["ip"], 2)
        self.assertEqual(result["continuation"], continuation)

    @staticmethod
    def mapping(address):
        with open("/proc/self/maps", encoding="ascii") as maps:
            for line in maps:
                extent, permissions, *_ = line.split()
                start, end = (int(x, 16) for x in extent.split("-"))
                if start <= address < end:
                    return {"start": start, "end": end,
                            "permissions": permissions, "raw": line.rstrip()}
        return None

    def test_plan_and_scalar_oracle(self):
        f = self.fresh()
        state = self.info(f)
        self.assertTrue(state["plan_eligible"])
        self.assertEqual(state["first_word"], 2)
        self.assertEqual(state["continuation_word"], 12)
        self.assertEqual(state["inputs"], [0, 1])
        self.assertEqual(state["arithmetic_ops"], 7)
        self.assertEqual([out[0] for out in state["outputs"]], [3])
        # The repeated add is shared, but literal transport is still explicit.
        arithmetic = [op for op in state["ops"] if op[0] != 1]
        self.assertEqual(len(arithmetic), 6)
        self.assertEqual(sum(op[0] == 2 for op in arithmetic), 4)
        for i in range(130):
            for j in range(130):
                ok, values = _testinternalcapi.jit_prefix_run(f.__code__, i, j)
                self.assertEqual(ok, 1)
                homes = dict(zip((out[0] for out in state["outputs"]), values))
                self.assertNotIn(2, homes)
                self.assertEqual(homes[3], ((i+j)*(i+j+1)//2)+i+1)
        # Direct scalar evaluation must not masquerade as automatic entry.
        self.assertFalse(self.info(f)["success_seen"])
        self.assertEqual(self.info(f)["eligible_entries"], 0)
        # This deliberately has more live values than the six allocatable
        # registers. The fixture uses the same compiler and native runner.
        pairs = ((0, 1), (0, 1), (0, 1), (0, 0), (1, 1), (0, 2),
                 (2, 3), (4, 5), (6, 7), (8, 9), (10, 11), (0, 12),
                 (1, 13), (2, 14), (3, 15), (4, 16))
        for i in range(-7, 8):
            for j in range(-5, 6):
                values = [i, j]
                for k, (left, right) in enumerate(pairs):
                    operation = (operator.sub if k == 1 else
                                 operator.mul if k == 2 else operator.add)
                    values.append(operation(values[left], values[right]))
                result = _testinternalcapi.jit_prefix_pressure(i, j)
                self.assertTrue(result["compiled"])
                self.assertTrue(result["success"])
                self.assertTrue(result["scratch_bounds"])
                self.assertTrue(result["inputs_unchanged"])
                self.assertEqual(result["values"], (values[17], values[5]))
                self.assertGreater(result["native"]["spills"], 0)
        self.assertEqual(_testinternalcapi.jit_prefix_pressure(
            2**31-1, 1)["values"], None)
        for malformed in (1, 2, 3):
            self.assertFalse(_testinternalcapi.jit_prefix_pressure(
                3, 2, 0, malformed)["compiled"])
        pressure = result["native"].copy()
        pressure["code"] = pressure["code"].hex()
        pressure["mapping_lifetime"] = "freed before fixture returned"
        print("JIT_PREFIX_PRESSURE_WITNESS " + json.dumps(pressure, sort_keys=True))

    def test_automatic_entry_and_argument_identity(self):
        f = self.fresh()
        self.assertFalse(self.info(f)["success_seen"])
        left, right = int("1000"), int("1001")
        before = sys.getrefcount(left), sys.getrefcount(right)
        state = self.activate(f)
        adaptive = get_ir(f.__code__, True)
        self.assertEqual(adaptive[2][0], "BINARY_OP_NATIVE")
        self.assertEqual(sum(word[0] == "BINARY_OP_NATIVE" for word in adaptive), 1)
        for _ in range(20):
            self.assertEqual(f(left, right), self.oracle(left, right))
        self.assertEqual((sys.getrefcount(left), sys.getrefcount(right)), before)
        if state["counters_available"]:
            self.assertGreater(state["successes"], 0)
        else:
            self.assertEqual(state["successes"], 0)
        native = _testinternalcapi.jit_prefix_native_info(f.__code__)
        self.assertEqual(native["code_size"], len(native["code"]))
        self.assertGreater(native["code_size"], 0)
        self.assertGreaterEqual(native["mapping_size"], native["code_size"])
        mapping = self.mapping(native["address"])
        self.assertIsNotNone(mapping)
        self.assertIn("x", mapping["permissions"])
        self.assertNotIn("w", mapping["permissions"])
        self.assertLessEqual(native["address"] + native["mapping_size"], mapping["end"])
        witness = native.copy()
        witness["code"] = witness["code"].hex()
        witness.update(pid=os.getpid(), mapping=mapping,
                       success_seen=self.info(f)["success_seen"])
        print("JIT_PREFIX_NATIVE_WITNESS " + json.dumps(witness, sort_keys=True))

    def test_renamed_and_one_input_prefix(self):
        f = self.fresh(self.source.replace("def f", "def renamed"), "renamed")
        self.activate(f)
        one = self.fresh(
            "def f(x, unused):\n return 1.0 / (((x+x)*(x+x+1)//2)+x+1)\n")
        self.assertEqual(self.info(one)["inputs"], [0])
        for x in range(100):
            self.assertEqual(one(x, object()), 1.0 / (((x+x)*(x+x+1)//2)+x+1))
        self.assertTrue(self.info(one)["success_seen"])
        # Selection uses relative bounds, not the first sixteen code words.
        late = self.fresh("def f(i,j):\n" + " abs(i)\n" * 20 +
                          " return 1.0/(((i+j)*(i+j+1)//2)+i+1)\n")
        self.assertGreater(self.info(late)["first_word"], 16)
        self.activate(late)
        self.assertEqual(handlers(late).count("BINARY_OP_NATIVE"), 1)

    def test_noncompact_and_dunder_fallback(self):
        f = self.fresh()
        self.activate(f)
        for left, right in ((2**40, 7), (1.5, 2), (True, 2)):
            with self.subTest(left=left):
                self.assertEqual(f(left, right), self.oracle(left, right))
        events = []

        class Number:
            def __add__(self, other):
                events.append(("add", other))
                return 3

            def __radd__(self, other):
                events.append(("radd", other))
                return other + 1

        value = Number()
        expected = self.oracle(value, 2)
        expected_events = events[:]
        events.clear()
        self.assertEqual(f(value, 2), expected)
        self.assertEqual(events, expected_events)
        class IntSubclass(int):
            def __add__(self, other):
                events.append(("subclass-add", other))
                return int(self) + other

            def __radd__(self, other):
                events.append(("subclass-radd", other))
                return other + int(self)

        events.clear()
        value = IntSubclass(3)
        expected = self.oracle(value, 2)
        expected_events = events[:]
        self.assertTrue(expected_events)
        events.clear()
        self.assertEqual(f(value, 2), expected)
        self.assertEqual(events, expected_events)
        marker = RuntimeError("arithmetic callback")

        class Raising:
            def __add__(self, other):
                raise marker

        with self.assertRaises(RuntimeError) as caught:
            f(Raising(), 2)
        self.assertIs(caught.exception, marker)

    def test_overflow_and_zero_division_continuation(self):
        f = self.fresh()
        self.activate(f)
        # These fail at distinct checked operations, without exposing scratch.
        maximum = 2**31 - 1
        for left, right in ((maximum, 1), (46341, 0), (-2**31, -1),
                            (maximum, 0), (maximum, 1-maximum),
                            (maximum, -maximum)):
            with self.subTest(left=left, right=right):
                self.assertEqual(_testinternalcapi.jit_prefix_run(
                    f.__code__, left, right), (0, None))
                self.assertEqual(f(left, right), self.oracle(left, right))
                self.check_decline(_testinternalcapi.jit_prefix_try(
                    f.__code__, left, right, None, 1))
        negative = self.fresh(
            "def f(i, j):\n return 1.0 / (((i+j)*(i+j+2)//2)+i+1)\n")
        self.assertTrue(self.info(negative)["plan_eligible"])
        self.assertEqual(_testinternalcapi.jit_prefix_run(
            negative.__code__, -1, 0), (0, None))
        self.assertEqual(negative(-1, 0), -1.0)
        subtract = self.fresh(
            "def f(i, j):\n return 1.0 / (((i+j)*(i+j-1)//2)+i+1)\n")
        self.assertTrue(self.info(subtract)["plan_eligible"])
        self.assertEqual(_testinternalcapi.jit_prefix_run(
            subtract.__code__, 10, 2), (1, (77,)))
        self.assertEqual(_testinternalcapi.jit_prefix_run(
            subtract.__code__, -2**31, 0), (0, None))
        self.assertEqual(subtract(-2**31, 0),
                         1.0 / (((-2**31)*(-2**31-1)//2)-2**31+1))
        try:
            f(-1, 0)
        except ZeroDivisionError as error:
            tb = error.__traceback__
            while tb.tb_next is not None:
                tb = tb.tb_next
            self.assertIs(tb.tb_frame.f_code, f.__code__)
            self.assertEqual(tb.tb_lasti, 12)
        else:
            self.fail("the ordinary continuation must raise ZeroDivisionError")

    def test_direct_entry_transaction_and_owned_temp(self):
        f = self.fresh()
        self.activate(f)
        result = _testinternalcapi.jit_prefix_try(f.__code__, 3, 4, None, 1)
        self.assertEqual(result["entered"], 1)
        self.assertEqual(result["continuation"], 12)
        self.assertEqual(result["ip"], 2)
        self.assertEqual(result["slots"][:6], (3, 4, 1.0, 32, None, None))
        self.assertTrue(result["locals_unchanged"])
        self.assertTrue(result["owners_unchanged"])
        keeper = object()
        before = sys.getrefcount(keeper)
        self.check_decline(_testinternalcapi.jit_prefix_try(
            f.__code__, 3, 4, keeper, 1))
        self.assertEqual(sys.getrefcount(keeper), before)
        rejected = self.fresh("def f(i, j):\n return i+j\n")
        self.assertFalse(self.info(rejected)["plan_eligible"])
        self.check_decline(_testinternalcapi.jit_prefix_try(
            rejected.__code__, 3, 4, None, 1))

    def test_direct_entry_null_pending_breaker(self):
        f = self.fresh()
        self.activate(f)
        for flag in (1, 2, 4, 8):
            with self.subTest(flag=flag):
                self.check_decline(_testinternalcapi.jit_prefix_try(
                    f.__code__, 3, 4, None, 1, flag), 1 if flag == 4 else 2)
        # Heap-owned compact integers are read without transferring owners.
        result = _testinternalcapi.jit_prefix_try(
            f.__code__, int("1000"), int("1001"))
        self.assertEqual(result["entered"], 1)
        self.assertTrue(result["owners_unchanged"])

    def test_trace_and_profile(self):
        for warm in (False, True):
            f = self.fresh()
            if warm:
                self.activate(f)
            result, events = trace(f, 3, 4, opcodes=True)
            self.assertEqual(result, self.oracle(3, 4))
            self.assertIn("call", [event[0] for event in events])
            self.assertIn("opcode", [event[0] for event in events])
            self.assertIn("return", [event[0] for event in events])
            profile_events = []

            def profile(frame, event, arg):
                if frame.f_code is f.__code__:
                    profile_events.append(event)

            sys.setprofile(profile)
            try:
                self.assertEqual(f(3, 4), self.oracle(3, 4))
            finally:
                sys.setprofile(None)
            self.assertEqual(profile_events, ["call", "return"])
            if not warm:
                self.assertEqual(self.info(f)["eligible_entries"], 0)

    def test_local_and_global_monitoring(self):
        tool = sys.monitoring.DEBUGGER_ID
        E = sys.monitoring.events
        for local in (True, False):
            f = self.fresh()
            self.activate(f)
            events = []
            sys.monitoring.use_tool_id(tool, "test_jit_prefix")
            try:
                def callback(code, offset):
                    if code is f.__code__:
                        events.append(offset)
                sys.monitoring.register_callback(tool, E.INSTRUCTION, callback)
                if local:
                    sys.monitoring.set_local_events(tool, f.__code__, E.INSTRUCTION)
                else:
                    sys.monitoring.set_events(tool, E.INSTRUCTION)
                self.assertEqual(f(3, 4), self.oracle(3, 4))
            finally:
                sys.monitoring.set_events(tool, 0)
                sys.monitoring.set_local_events(tool, f.__code__, 0)
                sys.monitoring.free_tool_id(tool)
            self.assertEqual(events, list(range(1, len(f.__code__.co_code)//8)))
            # Restore before the RX owner can ever be retired.
            self.assertNotIn("BINARY_OP_NATIVE", handlers(f))
            # Retained monitoring storage intentionally keeps this code out.
            self.assertFalse(self.info(f)["active"])
            self.assertTrue(self.info(f)["success_seen"])
            self.assertEqual(f(3, 4), self.oracle(3, 4))
            # A later code object synchronizes the nonzero global epoch but
            # has no observer payload; it must still be able to enter.
            fresh = self.fresh()
            self.activate(fresh)

    def test_existing_eval_frame_and_generator_exclusion(self):
        f = self.fresh()
        seen = []
        _testinternalcapi.set_eval_frame_record(seen)
        try:
            for i in range(70):
                self.assertEqual(f(i, 2), self.oracle(i, 2))
        finally:
            _testinternalcapi.set_eval_frame_default()
        self.assertIn("f", seen)
        self.assertEqual(self.info(f)["eligible_entries"], 0)
        gen = self.fresh(self.source.replace("return", "yield"))
        self.assertFalse(self.info(gen)["plan_eligible"])
        self.assertEqual(list(gen(3, 4)), [self.oracle(3, 4)])

    def test_malformed_words_and_metadata(self):
        f = self.fresh()
        original = [(dis._all_opmap[handler], *fields)
                    for handler, *fields in get_ir(f.__code__)]
        self.assertTrue(self.info(f)["plan_eligible"])
        # Read-only inspection cannot patch a site or count as automatic entry.
        self.assertNotIn("BINARY_OP_NATIVE", [word[0] for word in get_ir(f.__code__, True)])
        self.assertEqual(self.info(f)["eligible_entries"], 0)
        # The normal code constructor owns physical-slot/feedback validation.
        for replacement in ((65535, 0, 0, 0, 0),
                            (127, *original[2][1:]),
                            (original[2][0], 4095, *original[2][2:]),
                            (*original[2][:4], 4095)):
            mutated = original[:]
            mutated[2] = replacement
            with self.assertRaises(ValueError):
                f.__code__.replace(co_code=encode_words(*mutated))
        # Marshal constructs code through shared validation, independently
        # of the public .replace() field checker.
        native_words = original[:]
        native_words[2] = (127, *native_words[2][1:])
        encoded = marshal.dumps(f.__code__)
        self.assertEqual(encoded.count(f.__code__.co_code), 1)
        forged = encoded.replace(f.__code__.co_code, encode_words(*native_words))
        with self.assertRaises(ValueError):
            marshal.loads(forged)
        # Ordinary binary operations may use shared feedback entry zero,
        # but this tier needs a private, validated semantic operand entry.
        zero_feedback = original[:]
        zero_feedback[2] = (*original[2][:4], 0)
        code = f.__code__.replace(co_code=encode_words(*zero_feedback))
        self.assertFalse(_testinternalcapi.jit_prefix_info(code)["plan_eligible"])
        # A private entry must agree with the ADD head's semantic kind/arg.
        fbindex = original[2][4]
        entry = int.from_bytes(f.__code__.co_fbinit[4*fbindex:4*fbindex+4],
                               sys.byteorder)
        for bad in ((entry & 0xFFFFFF) | (1 << 24),
                    (entry & 0xFF000000) | 1):
            fbinit = bytearray(f.__code__.co_fbinit)
            fbinit[4*fbindex:4*fbindex+4] = bad.to_bytes(4, sys.byteorder)
            malformed = f.__code__.replace(co_fbinit=bytes(fbinit))
            self.assertFalse(_testinternalcapi.jit_prefix_info(malformed)["plan_eligible"])
        guarded = self.fresh(
            "def f(i,j):\n try:\n  return 1.0/(((i+j)*(i+j+1)//2)+i+1)\n"
            " except ArithmeticError:\n  return None\n")
        self.assertFalse(self.info(guarded)["plan_eligible"])
        short = self.fresh("def f(i,j):\n return i\n")
        self.assertLess(len(short.__code__.co_code)//8, 5)
        empty = f.__code__.replace(co_code=b"", co_fbinit=b"")
        self.assertFalse(_testinternalcapi.jit_prefix_info(empty)["plan_eligible"])
        coro = self.fresh("async def f(i,j):\n return i+j\n")
        asyncgen = self.fresh("async def f(i,j):\n yield i+j\n")
        for excluded in (coro, asyncgen):
            self.assertFalse(_testinternalcapi.jit_prefix_info(excluded.__code__)["plan_eligible"])
        for flag in (inspect.CO_GENERATOR, inspect.CO_COROUTINE,
                     inspect.CO_ASYNC_GENERATOR, inspect.CO_ITERABLE_COROUTINE):
            # Flag-only code is not executed: these immutable flags exclude
            # entry even if its word prefix otherwise has a scalar plan.
            flagged = f.__code__.replace(co_flags=f.__code__.co_flags | flag)
            self.assertFalse(_testinternalcapi.jit_prefix_info(flagged)["plan_eligible"])
        local_store = self.fresh(
            "def f(i,j):\n i=i+j\n return 1.0/(((i+j)*(i+j+1)//2)+i+1)\n")
        # A later independent block can be selected, but it cannot overwrite
        # an owned local inside the native transaction.
        state = self.info(local_store)
        if state["plan_eligible"]:
            self.assertGreater(state["first_word"], 1)
        self.assertEqual(f.__code__.co_code, encode_words(*original))
        if support.has_subprocess_support:
            # Runtime policy also applies when the interpreter was compiled
            # with inline-value support. This is a fresh process, not a mode
            # mutation of the running test interpreter.
            script = (
                "import _testinternalcapi as capi\n"
                + self.source
                + "assert capi.TAGGED_VALUES is False\n"
                "for i in range(80): f(i, 2)\n"
                "s = capi.jit_prefix_info(f.__code__)\n"
                "assert not s['plan_eligible'] and not s['success_seen']\n"
                "assert s['eligible_entries'] == 0\n"
            )
            assert_python_ok("-c", script, PYTHON_TAGGED_VALUES="0")

    def test_lifetime_and_cold_allocation_failure(self):
        for stage in (1, 2, 3, 4):
            f = self.fresh()
            self.assertTrue(_testinternalcapi.jit_prefix_fail_next_allocation(
                f.__code__, stage))
            for i in range(100):
                self.assertEqual(f(i, 2), self.oracle(i, 2))
            state = self.info(f)
            self.assertFalse(state["active"])
            self.assertFalse(state["success_seen"])
            self.assertEqual(state["eligible_entries"], 64)
            self.assertIsNone(_testinternalcapi.jit_prefix_native_info(f.__code__))
            self.assertFalse(_testinternalcapi.jit_prefix_fail_next_allocation(f.__code__))
            self.assertFalse(_testinternalcapi.jit_prefix_pressure(3, 2, stage)["compiled"])
        healthy = self.fresh()
        self.info(healthy)  # Include the executing copy before measuring ownership.
        before = sys.getsizeof(healthy.__code__)
        self.activate(healthy)
        native = _testinternalcapi.jit_prefix_native_info(healthy.__code__)
        self.assertEqual(sys.getsizeof(healthy.__code__) - before,
                         native["owner_size"] + native["mapping_size"])
        self.assertIsNotNone(self.mapping(native["address"]))
        code_ref = weakref.ref(healthy.__code__)
        del healthy
        gc.collect()
        self.assertIsNone(code_ref())
        self.assertIsNone(self.mapping(native["address"]))


if __name__ == "__main__":
    unittest.main()
