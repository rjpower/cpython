"""Tests for the register IR (Include/internal/pycore_ir.h) that the
assembler (Python/assemble.c) emits."""

import dis
import gc
import io
import sys
import types
import unittest
from test import support
from test.support import import_helper
from test.support.bytecode_helper import encode_words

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


class HandlerScalarBoundaryTest(unittest.TestCase):
    def test_precast_handler_boundaries(self):
        from opcode import opmap
        nop = opmap["NOP"]
        for rewrite in (False, True):
            for handler in (-1, 65536, 65536 + nop):
                with self.subTest(rewrite=rewrite, handler=handler):
                    accepted, before, after = _testinternalcapi.ir_scalar_boundary(
                        rewrite, handler)
                    self.assertEqual(accepted, 0)
                    self.assertEqual(after, before)
            accepted, before, after = _testinternalcapi.ir_scalar_boundary(rewrite, nop)
            self.assertEqual(accepted, 1)
            self.assertEqual(after, before)

    def test_runtime_wrapper_is_rewrite_only(self):
        from opcode import opmap
        handler = opmap["INSTRUMENTED_LINE"]
        accepted, before, after = _testinternalcapi.ir_scalar_boundary(False, handler)
        self.assertEqual((accepted, after), (0, before))
        accepted, before, after = _testinternalcapi.ir_scalar_boundary(True, handler)
        self.assertEqual(accepted, 1)
        self.assertEqual(after & 65535, handler)
        self.assertEqual(after >> 16, before >> 16)


class RegionTest(unittest.TestCase):
    def test_production_planner_and_physical_admission(self):
        for mode in ('valid', 'equal_inputs', 'reuse_input'):
            with self.subTest(mode=mode):
                self.assertEqual(_testinternalcapi.region_plan_fixture(mode), (1, 1))
        for mode in ('extra_read', 'implicit_read', 'live_out', 'exception_live',
                     'local_result', 'canonical', 'line', 'context', 'backward', 'window'):
            with self.subTest(mode=mode):
                self.assertEqual(_testinternalcapi.region_plan_fixture(mode), (0, 0))
        self.assertEqual(_testinternalcapi.region_plan_fixture('bad_physical'), (1, 0))
        self.assertEqual(_testinternalcapi.region_plan_fixture('bad_physical_high'), (1, 0))

    def function(self, relation='<='):
        return make_function(f'def f(a, b):\n    if a {relation} b:\n        return 11\n    return 22\n')

    def test_original_words_and_all_relations(self):
        for relation in ('<', '<=', '==', '!=', '>', '>='):
            f = self.function(relation)
            original = get_ir(f.__code__)
            self.assertIn('COMPARE_OP_BRANCH', [w[0] for w in original])
            head = next(i for i, w in enumerate(original) if w[0] == 'COMPARE_OP_BRANCH')
            self.assertEqual(original[head+1][0], 'POP_JUMP_IF_FALSE')
            self.assertEqual(original[head][1], original[head+1][1])
            self.assertGreaterEqual(original[head][1], nlocalsplus(f))
            for a,b in ((0,1), (1,0), (1,1), (-2**31,2**31-1), (True,False),
                        (2**80,1), (1.5,float('nan'))):
                expected = 11 if eval(f'a {relation} b') else 22
                for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
                    self.assertEqual(f(a,b), expected)
            self.assertEqual(get_ir(f.__code__), original)

    @unittest.skipUnless(SPECIALIZES, 'the IR is not specialised')
    def test_warm_fallback_and_observer_restoration(self):
        f = self.function()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            self.assertEqual(f(1,2),11)
        self.assertIn('COMPARE_OP_BRANCH_INT', handlers(f))
        original = f.__code__.co_code
        result, events = trace(f, 2, 1, opcodes=True)
        self.assertEqual(result,22)
        self.assertTrue(any(event=='opcode' for event,_,_ in events))
        self.assertEqual(f.__code__.co_code,original)
        # Monitoring storage may conservatively leave ordinary execution active.
        self.assertEqual(f(1.5,2.5),11)
        self.assertEqual(f(2**80,1),22)
        self.assertEqual(f(1,2),11)

    def test_generic_truth_callback_and_error_order(self):
        f = self.function();events=[]
        class Result:
            def __bool__(self):
                events.append('bool')
                raise RuntimeError('truth')
        class Left:
            def __le__(self,other):
                events.append('compare')
                return Result()
        for _ in range(3):
            with self.assertRaisesRegex(RuntimeError,'truth'):f(Left(),Left())
        self.assertEqual(events,['compare','bool']*3)
        self.assertEqual(f(1,2),11)

    def test_line_callback_writes_actual_local(self):
        f=self.function()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD+2):f(1,2)
        seen=[]
        def tracer(frame,event,arg):
            if frame.f_code is f.__code__ and event=='line':
                seen.append(frame.f_lasti)
                frame.f_locals['a']=9
            return tracer
        sys.settrace(tracer)
        try:self.assertEqual(f(1,2),22)
        finally:sys.settrace(None)
        self.assertTrue(seen)
        self.assertEqual(f(1,2),11)

    def test_temporary_operands_preserve_other_local(self):
        f=make_function('def f(a,b,marker):\n    if a+b <= a-b:\n        return marker,11\n    return marker,22\n')
        marker=object()
        self.assertIn('COMPARE_OP_BRANCH',[w[0] for w in get_ir(f.__code__)])
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD+2):
            self.assertEqual(f(4,1,marker),(marker,22))
            self.assertEqual(f(4,-1,marker),(marker,11))

    def test_reflected_and_subclass_fallback(self):
        f=self.function();events=[]
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD+2):f(1,2)
        class SubInt(int):
            def __le__(self,other):
                events.append('subclass')
                return False
        class Right:
            def __ge__(self,other):
                events.append('reflected')
                return True
        self.assertEqual(f(SubInt(1),2),22)
        self.assertEqual(f(object(),Right()),11)
        self.assertEqual(events,['subclass','reflected'])

    def test_shared_feedback_stays_ordinary(self):
        source='def f(a,b):\n'+('    x=a+b\n'*(IR_FIELD_MAX+2))
        source+='    if a<=b:\n        return 11\n    return 22\n'
        f=make_function(source)
        self.assertIn('COMPARE_OP_NOFB',[w[0] for w in get_ir(f.__code__)])
        self.assertNotIn('COMPARE_OP_BRANCH',[w[0] for w in get_ir(f.__code__)])
        self.assertEqual(f(1,2),11)
        self.assertEqual(f(2,1),22)

    @unittest.skipUnless(SPECIALIZES, 'the IR is not specialised')
    def test_region_branch_history(self):
        f=self.function()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD+2):f(1,2)
        head=next(i for i,w in enumerate(get_ir(f.__code__)) if w[0]=='COMPARE_OP_BRANCH')
        self.assertEqual(handlers(f)[head:head+2],['COMPARE_OP_BRANCH_INT','POP_JUMP_IF_FALSE_BOOL'])
        def history():
            instruction=list(dis.get_instructions(f,adaptive=True))[head+1]
            raw=next(data for name,size,data in instruction.cache_info if name=='arg')
            return int.from_bytes(raw,sys.byteorder)&0xffff
        self.assertEqual(f(2,1),22)
        self.assertEqual(history()&1,1)
        self.assertEqual(f(1,2),11)
        self.assertEqual(history()&1,0)

    @unittest.skipUnless(SPECIALIZES, 'the IR is not specialised')
    def test_monitoring_words_and_form_restoration(self):
        f=self.function()
        original=f.__code__.co_code
        h=next(i for i,w in enumerate(get_ir(f.__code__)) if w[0]=='COMPARE_OP_BRANCH')
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD+2):f(1,2)
        self.assertIn('COMPARE_OP_BRANCH_INT',handlers(f))
        tool=5;events=[]
        sys.monitoring.use_tool_id(tool,'test_ir_region')
        def instruction(code,offset):
            if code is f.__code__:events.append(offset)
        try:
            sys.monitoring.register_callback(tool,sys.monitoring.events.INSTRUCTION,instruction)
            sys.monitoring.set_local_events(tool,f.__code__,sys.monitoring.events.INSTRUCTION)
            self.assertEqual(f(1,2),11)
            self.assertIn(h,events)
            self.assertIn(h+1,events)
        finally:
            sys.monitoring.set_local_events(tool,f.__code__,0)
            sys.monitoring.register_callback(tool,sys.monitoring.events.INSTRUCTION,None)
            sys.monitoring.free_tool_id(tool)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD+2):self.assertEqual(f(1,2),11)
        self.assertEqual(f.__code__.co_code,original)
        self.assertIn('COMPARE_OP_BRANCH_INT',handlers(f))
        # Retained monitoring storage conservatively disables fusion, while
        # pristine restoration and ordinary warmup preserve the region form.

    def test_malformed_pairs(self):
        f=self.function();code=f.__code__;words=get_ir(code)
        h=next(i for i,w in enumerate(words) if w[0]=='COMPARE_OP_BRANCH')
        for branch in (('POP_JUMP_IF_FALSE',0,*words[h+1][2:]),
                       ('POP_JUMP_IF_FALSE',words[h+1][1],0,*words[h+1][3:]),
                       ('POP_JUMP_IF_FALSE',*words[h+1][1:3],h,0),
                       ('NOP',0,0,0,0)):
            with self.subTest(branch=branch),self.assertRaises(ValueError):
                code.replace(co_code=code.co_code[:8*(h+1)]+encode_words(branch)+code.co_code[8*(h+2):])
        with self.assertRaisesRegex(ValueError,'comparison region'):
            code.replace(co_code=code.co_code[:8*(h+1)])
        with self.assertRaisesRegex(ValueError,'pristine'):
            code.replace(co_code=code.co_code[:8*h]+encode_words(('COMPARE_OP_BRANCH_INT',*words[h][1:]))+code.co_code[8*(h+1):])

    def test_direct_branch_entry_with_materialized_value(self):
        f=make_function("def f(a,b,flag):\n    pass\n    pass\n    if a<=b:\n        return 11\n    return 22\n")
        code=f.__code__;words=get_ir(code)
        head=next(i for i,w in enumerate(words) if w[0]=='COMPARE_OP_BRANCH')
        nops=[i for i,w in enumerate(words[:head]) if w[0]=='NOP']
        self.assertGreaterEqual(len(nops),2)
        replacement=list(words)
        replacement[nops[0]]=('LOAD_FAST_BORROW',words[head][1],2,0,0)
        replacement[nops[1]]=('IR_JUMP',0,0,head+1,0)
        direct=types.FunctionType(code.replace(co_code=encode_words(*replacement)),f.__globals__)
        class Bomb:
            def __le__(self,other):raise AssertionError('head must be bypassed')
        self.assertEqual(direct(Bomb(),Bomb(),True),11)
        self.assertEqual(direct(Bomb(),Bomb(),False),22)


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

    def test_deopt_after_reading_a_local(self):
        # A LOAD_ATTR that deoptimises after reading a local leaves the
        # local intact for the generic path and the exception handler.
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
                family = (('COMPARE_OP_INT', 'COMPARE_OP_BRANCH_INT')
                          if handler == 'COMPARE_OP_INT' else (handler,))
                self.assertEqual(sum(ir.count(name) for name in family), 3)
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
        self.assertTrue(any(name in handlers(f) for name in
                            ('COMPARE_OP_INT', 'COMPARE_OP_BRANCH_INT')))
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
        self.assertTrue(any(name in ir for name in
                            ('COMPARE_OP_INT', 'COMPARE_OP_BRANCH_INT')))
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
        with self.assertRaisesRegex(
                SyntaxError, "too many local variables and temporaries"):
            make(IR_MAX_SLOTS - stacksize + 1)

    def test_inline_constant_display(self):
        def f():
            a = 1000
            b = 2.5
            c = 7
            return a, b, c
        bases = {"LOAD_CONST_INLINE_INT": "LOAD_CONST",
                 "LOAD_CONST_INLINE_FLOAT": "LOAD_CONST",
                 "LOAD_SMALL_INT_INLINE": "LOAD_SMALL_INT"}
        raw = {item.handler for item in dis.get_instructions(f)}
        self.assertLessEqual(bases.keys(), raw)
        for item in dis.get_instructions(f):
            if item.handler in bases:
                self.assertEqual(item.opname, bases[item.handler])
        self.assertEqual(f(), (1000, 2.5, 7))
        for item in dis.get_instructions(f, adaptive=True):
            if item.handler in bases:
                self.assertEqual(item.opname, item.handler)

    def test_instrumented_nofb_restores_pristine_word(self):
        class A:
            value = 7
        class B(A):
            def f(self):
                return super().value

        f = B.f
        item = next(i for i in dis.get_instructions(f)
                    if i.opname == "LOAD_SUPER_ATTR")
        pristine = get_ir(f.__code__)[item.offset]
        _, a, b, _, _ = pristine
        word = ("LOAD_SUPER_ATTR_NOFB", a, b,
                item.arg & IR_FIELD_MAX, item.arg >> 12)
        raw = f.__code__.co_code
        f.__code__ = f.__code__.replace(co_code=(
            raw[:item.offset * 8]
            + encode_words((dis._all_opmap[word[0]], *word[1:]))
            + raw[(item.offset + 1) * 8:]))
        original_bytes = f.__code__.co_code
        self.assertEqual(f(B()), 7)
        self.assertEqual(get_ir(f.__code__, True)[item.offset], word)

        mon = sys.monitoring
        tool = mon.PROFILER_ID
        mon.use_tool_id(tool, "nofb restoration")
        self.addCleanup(mon.free_tool_id, tool)
        self.addCleanup(mon.set_local_events, tool, f.__code__, 0)
        events = []
        def callback(event):
            def collect(code, offset, callable, arg0):
                if code is f.__code__ and offset == item.offset:
                    events.append((event, get_ir(code, True)[offset]))
                    gc.collect()
            return collect
        for event in (mon.events.CALL, mon.events.C_RETURN, mon.events.C_RAISE):
            self.addCleanup(mon.register_callback, tool, event, None)
            mon.register_callback(tool, event, callback(event))
        mon.set_local_events(tool, f.__code__, mon.events.CALL)
        expected = ("INSTRUMENTED_LOAD_SUPER_ATTR_NOFB", *word[1:])
        self.assertEqual(get_ir(f.__code__, True)[item.offset], expected)
        self.assertEqual(f(B()), 7)
        self.assertIn((mon.events.CALL, expected), events)
        self.assertIn((mon.events.C_RETURN, expected), events)
        with self.assertRaises(TypeError):
            f(object())
        self.assertIn((mon.events.C_RAISE, expected), events)
        mon.set_local_events(tool, f.__code__, 0)
        self.assertEqual(get_ir(f.__code__, True)[item.offset], word)
        self.assertEqual(f.__code__.co_code, original_bytes)
        self.assertEqual(f(B()), 7)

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

    def test_return_local(self):
        # RETURN_VALUE returns the local before the frame releases its locals
        def f(x):
            return x
        def g():
            y = [1, 2]
            return y
        self.assertEqual(words(f), [("RETURN_VALUE", None, (0,))])
        self.assertEqual(words(g)[-1], ("RETURN_VALUE", None, (0,)))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
            o = object()
            self.assertIs(f(o), o)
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

    def test_load_folds_under_a_constant_only(self):
        # A pending load dies at an op that may run Python code: a global
        # (a dict subclass or a colliding key) and a call may rebind x
        # through frame.f_locals before the reader runs
        def const(x):
            return x * 3
        def mul(x):
            return x * K
        def add(x):
            return x + one()
        for f, folded in (const, True), (mul, False), (add, False):
            with self.subTest(f=f.__name__):
                names = self.names(f)
                op = [w for w in words(f) if w[0].startswith("BINARY_OP")][0]
                if folded:
                    self.assertNotIn("LOAD_FAST_BORROW", names)
                    self.assertEqual(op[2][0], 0)
                else:
                    self.assertIn("LOAD_FAST_BORROW", names)
                    self.assertNotEqual(op[2][0], 0)
        self.run_specialized(lambda: self.assertEqual(const(2), 6))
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


if __name__ == "__main__":
    unittest.main()
