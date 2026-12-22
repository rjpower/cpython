"""Tests of the tracing JIT's backend: the trace IR and its verifier
(Python/trace_ir.c), the backend (Python/trace_backend.c, the allocator
Python/trace_alloc.c and the x86-64 target Python/trace_x64.c) and the exits
(Python/trace_exit.c).

Traces are built by hand through _testinternalcapi (trace_compile).  A
kernel is the frameless test form, int fn(in, out), with trace.Arg,
trace.Result and trace.Return; a frame trace is entered from a function's
backward jump in its baseline unit (trace_run) and leaves through its exits
into the evaluator or, under PYTHON_JIT=always, the unit.
"""

import itertools
import math
import os
import random
import sys
import textwrap
import unittest

from test import support, test_tools
from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_compile") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")
test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_differential
    import rop_eval
    import rop_machine
    import rop_jit_ops
    from rop_catalog import Scalar
    from rop_eval import Cases
    from rop_model import HandleType, ScalarType, WrapType

import functools


@functools.cache
def get_program():
    return rop_check.load(rop_check.source_files())


HARNESS = rop_differential.Harness(capi, None)
K = HARNESS.cx.k
SHIFT = K("Py_INT_SHIFT")
MASK = (1 << 64) - 1
INT51 = 1 << 50


def I(op, *args, **kw):
    "One instruction"
    return dict(op=op, args=args, **kw)


def s64(w):
    w &= MASK
    return w - (1 << 64) if w >> 63 else w


def kernel(ins, snaps=()):
    return capi.trace_compile(ins, list(snaps))


def run_kernel(trace, *inputs):
    status, outputs, exc = capi.trace_kernel_run(trace, list(inputs))
    return status, outputs, exc


def f64(bits):
    import struct
    return struct.unpack("<d", struct.pack("<Q", bits & MASK))[0]


# The backend verifies a trace before it compiles it in an assert build only;
# capi.trace_verify refuses the same traces in every build.
VERIFIES_IN_COMPILE = unittest.skipUnless(
    hasattr(capi, "honesty_run"), "the backend verifies in an assert build")


# A counted loop: out[0] = sum(range(in[0]))
INT_LOOP = [
    I("trace.Arg", imm=0, rep="i64"),          # 0 n
    I("trace.Const", imm=0, rep="i64"),        # 1
    I("trace.Const", imm=1, rep="i64"),        # 2
    I("trace.Loop"),                           # 3
    I("trace.Phi", 1, 9),                      # 4 i
    I("trace.Phi", 1, 10),                     # 5 total
    I("trace.Result", 5, imm=0),               # 6
    I("arith.Lt", 4, 0),                       # 7
    I("trace.Guard", 7, snap=0),               # 8
    I("arith.Add", 4, 2),                      # 9
    I("arith.Add", 5, 4),                      # 10
]


def is_tagged_index(w):
    return 0 <= w - K("Py_INDEX_BASE") < 1 << 48


# Preconditions that a row's C function asserts and its declaration does not
# state as requires
UNDECLARED = {"val.UntagIndex": is_tagged_index,
              "val.FromInlineInt": lambda v: -INT51 <= v < INT51,
              "val.ScaleInt": lambda v: -INT51 <= v < INT51}


def raw_word(t, v):
    "The word of a pool value of type t, as the kernel's input"
    if isinstance(t, ScalarType) and t.scalar is Scalar.F64:
        return float(v)
    return int(v) & MASK


# The called rows that the pools drive: their C functions take any word of
# their parameters' types, or state what they require
CALLED = (
    'arith.BoxFloat', 'arith.BoxI64', 'arith.ConcatText', 'arith.FloatPower',
    'arith.MultiplyWide', 'call.NotPyCallableEx',
    'call.NotPythonCallable', 'call.PyCallableEx', 'frame.GoesBack',
    'obj.DictAssignSlot', 'obj.DictFirstProbe', 'obj.DictSubscriptSlot',
    'obj.ExactAnyDict', 'obj.ExactAnySet',
    'obj.ExactGeneratorIter', 'obj.ExactRangeIter', 'obj.ExactSequence',
    'obj.GeneratorReceiver', 'obj.HasIternextValue', 'obj.IterByIndex', 'obj.IterSelf',
    'obj.SuperBuiltinReady', 'val.ExactInt',
    'val.IntNonzero', 'val.IsNone', 'val.StrNonempty',
    'math.AtanDouble', 'math.ExpDouble',
    'math.IsFiniteDouble', 'math.Log2Double', 'math.LogDouble', 'math.SinDouble',
)


# Frame traces.  h's loop counts i up to n; the trace enters at the backward
# jump, runs the loop, and its exits write i and a, which the function
# returns.
def h(n, obj, x):
    i = 0
    a = None
    while i < n:
        i += 1
    return i, a


def words_of(func):
    for _ in range(3):
        func(3, None, 1.0)
    words = [w[0] for w in capi.get_ir(func.__code__, True)]
    head = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
    add = next(k for k, w in enumerate(words) if w.startswith("Binary."))
    jump = next(k for k, w in enumerate(words) if w.startswith("Jump."))
    return head, add, jump


SLOT = {name: k for k, name in enumerate(h.__code__.co_varnames)}
S = 1 << SHIFT


def loop_trace(a_ins, a_home="home"):
    """The instructions and snapshots of h's loop, with a_ins computing the
    value a before the trace's first guard (its last instruction is a);
    a_home "home" homes it at every exit, "release" closes it there"""
    head, add, jump = words_of(h)
    ins = [
        I("trace.Frame"),                                                  # 0
        I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["i"],
          own="uncounted"),                                                # 1
        I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["n"],
          own="uncounted"),                                                # 2
    ]
    ins += a_ins                    # numbered from 3; snapshot 4 has no homes
    a = len(ins) - 1 if a_ins else None
    b = len(ins)
    ins += [
        I("val.BothInlineInt", 1, 2),                                      # b
        I("trace.Guard", b, snap=0),
        I("val.IntScaled", 1),                                             # b + 2
        I("val.IntScaled", 2),                                             # b + 3
        I("trace.Const", imm=S, rep="scaled"),                             # b + 4
    ]
    loop = len(ins)
    phi, lt, guard, inc, poll = loop + 1, loop + 2, loop + 3, loop + 4, loop + 5
    ins += [
        I("trace.Loop"),
        I("trace.Phi", b + 2, inc),
        I("arith.Lt", phi, b + 3),
        I("trace.Guard", lt, snap=1),
        I("arith.AddChecked", phi, b + 4, imm=0, snap=2),
        I("trace.PollGuard", snap=3),
    ]

    def snap(word, i):
        d = dict(kind="before", word=word, homes=[] if i is None else [(SLOT["i"], i)])
        if a is not None and a_home == "home":
            d["homes"].append((SLOT["a"], a))
        elif a is not None and a_home == "release":
            d["releases"] = [a]
        return d
    snaps = [snap(head, None), snap(head, phi), snap(add, phi), snap(jump, inc),
             dict(kind="before", word=head)]
    return ins, snaps, head, jump


# Inlined frames.  A hand-built trace pushes real callee frames with
# frame.PushGetitem (a class's cached __getitem__, the container and the
# subscript moved into its first two slots) and links each as the
# interpreter's enter does: the caller's instr_ptr at its call word (a
# trace.Flush of the caller's level), its return_slot and return_pc; the
# push writes the callee's depth.  Its exits rebuild the stack of frames.
class Leaf:
    def __init__(self, base):
        self.base = base

    def __getitem__(self, k):
        y = k + self.base
        return y


class Mid:
    def __init__(self, inner):
        self.inner = inner

    def __getitem__(self, k):
        inner = self.inner
        y = inner[k]
        return y


# Each call word reads locals only, so that a trace that enters at the call
# word has no temporary to fill; aux is a value the trace can take
def outer(g, n, aux=None):
    t = 0
    i = 0
    while i < n:
        x = g[i]
        t += x
        i += 1
    return t


def collect(g, n, aux=None):
    out = []
    i = 0
    while i < n:
        x = g[i]
        out.append(x)
        i += 1
    return out


def caught(g, n, aux=None):
    t = 0
    i = 0
    try:
        while i < n:
            x = g[i]
            t += x
            i += 1
    except TypeError as e:
        return "caught", t, str(e)
    return t


def word_named(code, prefix):
    words = [w[0] for w in capi.get_ir(code, True)]
    return next(k for k, w in enumerate(words) if w.startswith(prefix))


class FrameStack:
    """The instructions and snapshots of a trace of a frame stack, root
    first: push() adds a callee level"""

    def __init__(self, root):
        self.codes = [root]
        self.ins = [I("trace.Thread"), I("trace.Frame")]
        self.thread = 0
        # [frame instruction, code index, call word] of each level
        self.levels = [[1, 0, None]]
        self.snaps = []

    def add(self, op, *args, **kw):
        self.ins.append(I(op, *args, **kw))
        return len(self.ins) - 1

    def snap(self, kind, word, homes=(), releases=(), **kw):
        frames = [tuple(level) for level in self.levels]
        frames[-1] = (frames[-1][0], frames[-1][1], word)
        self.snaps.append(dict(kind=kind, word=word, frames=frames, homes=list(homes),
                               releases=list(releases), **kw))
        return len(self.snaps) - 1

    def slot(self, level, name):
        return self.codes[self.levels[level][1]].co_varnames.index(name)

    @property
    def frame(self):
        return self.levels[-1][0]

    def load(self, level, name, own="borrowed"):
        f = self.levels[level][0]
        keeper = dict(keeper=f) if own == "borrowed" else {}
        return self.add("obj.LoadField", f, field="Frame.slots", imm=self.slot(level, name),
                        own=own, **keeper)

    def push(self, container, sub, func, homes=()):
        """At the innermost level's call word (its GetItem), as the
        interpreter's enter: the container (that local) dup'd and sub, an
        inline int, moved into a new frame of func's code; homes, the
        level's dirty homes, are stored by the flush that sets the caller's
        instr_ptr"""
        f, c, _ = self.levels[-1]
        code = self.codes[c]
        call = word_named(code, "GetItem.")
        dst = capi.get_ir(code, True)[call][1]
        self.levels[-1][2] = call
        self.add("trace.Flush", snap=self.snap("before", call, homes))
        owner = self.add("own.Dup", self.load(len(self.levels) - 1, container), own="owned")
        k = self.add("val.FromIntScaled",
                     self.add("trace.Const", imm=sub << SHIFT, rep="scaled"),
                     own="uncounted")
        new = self.add("frame.PushGetitem", self.thread, f, owner, k, rep="ptr")
        self.add("obj.StoreField", f, self.add("trace.Const", imm=dst, rep="i64"),
                 field="Frame.return_slot")
        # The word after the call word, where the flush left instr_ptr
        here = self.add("obj.LoadField", f, field="Frame.instr_ptr")
        self.add("obj.StoreField", f,
                 self.add("arith.Add", here, self.add("trace.Const", imm=8, rep="i64"),
                          rep="ptr"),
                 field="Frame.return_pc")
        self.add("obj.StoreField", self.thread, new, field="Thread.current_frame")
        if func.__code__ not in self.codes:
            self.codes.append(func.__code__)
        self.levels.append([new, self.codes.index(func.__code__), None])
        return new

    def compile(self, anchor):
        return capi.trace_compile(self.ins, self.snaps, self.codes[0], anchor,
                                  self.codes[1:])

    def verify(self):
        return capi.trace_verify(self.ins, self.snaps, False, self.codes)


def retire_fixed(fs, frame, code):
    """own.RetireFixed of frame, a frame of code, with the layout its
    return word carries (nlocals, nconst)"""
    ret = capi.get_ir(code, True)[word_named(code, "Return.")]
    nlocals = fs.add("trace.Const", imm=ret[2], rep="i64")
    nconst = fs.add("trace.Const", imm=ret[3], rep="i64")
    return fs.add("own.RetireFixed", fs.thread, frame, nlocals, nconst)


def retire_callee(fs, homes):
    """At the innermost level's return word: a flush that stores homes (the
    callee's dirty homes), the departure (the caller current), and
    own.RetireFixed, which closes the callee's slots
    and pops it; the caller is the innermost level after it"""
    code = fs.codes[fs.levels[-1][1]]
    ret = word_named(code, "Return.")
    fs.add("trace.Flush", snap=fs.snap("before", ret, homes))
    fs.add("obj.StoreField", fs.thread, fs.levels[-2][0], field="Thread.current_frame")
    retire = retire_fixed(fs, fs.frame, code)
    fs.levels.pop()
    return retire


def warm(func, g, *args):
    """Run func, and make the __getitem__ of g and of what it holds the
    cached one that frame.PushGetitem pushes (a site of a fresh code
    specializes for each)"""
    for _ in range(3):
        func(g, *args)
    while g is not None:
        site = eval("lambda o: o[0]")
        for _ in range(100):
            site(g)
        g = getattr(g, "inner", None)


def _has_c_backtrace():
    if not hasattr(capi, "gnu_backtrace_unwind"):
        return False
    try:
        capi.gnu_backtrace_unwind()
        return True
    except RuntimeError:
        return False
