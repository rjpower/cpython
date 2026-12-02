"""The trace compiler's passes keep their cost (InternalDocs/trace_passes.md).

Every pass in the registry (_testinternalcapi.trace_passes), and the
backend's register allocator, runs on traces of several shapes at sizes n,
4n and 16n.  Its work is what the framework counts (_PyTraceWork): the
instructions a pass steps over with _PyTracePass_ForIns, the uses the walker
gives, analysis queries and the index entries they look at, and edits.  A
pass that is linear or n log n grows its work about 4x or 5x per step; one
that grows it more than 6x fails.  A pass gets this test by being
registered.

The shapes are those that made earlier passes quadratic: a chain of
own.Dup, loads of one field between stores of its other indices, owners
held across many snapshots, a shared DAG under a repeated guard, many
values live at once (the allocator's spills), and a long unpack loop that
the log compiler compiles from Python.
"""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_pass_work") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")
from test.test_trace_backend import HARNESS, I

# Sizes in units of each shape; a unit is a few instructions
SIZES = (64, 256, 1024)
# The most a 4x step may grow the work: n log n gives about 5x here,
# quadratic 16x
GROWTH = 6.0


def dup_chain(n):
    """Each own.Dup of the one before, the one before closed after it"""
    ins = [I("trace.Arg", imm=0, rep="word", own="borrowed")]
    snaps = [dict(word=0)]
    held = 0
    for _ in range(n):
        ins.append(I("own.Dup", held, own="owned"))
        dup = len(ins) - 1
        if held:
            # The close's exit releases the owner still held
            snaps.append(dict(word=0, releases=[dup]))
            ins.append(I("own.Close", held, snap=len(snaps) - 1))
        held = dup
    ins += [I("own.Close", held, snap=0), I("trace.Return")]
    return ins, snaps, True


def disjoint_writes(n):
    """Stores into one object's constant indices, each followed by two
    loads of another index"""
    ins = [I("trace.Arg", imm=0, rep="ptr"),
           I("trace.Const", imm=HARNESS.int_word(1), rep="word", own="uncounted")]
    for i in range(n):
        ins.append(I("obj.StoreField", 0, 1, field="Tuple.items", imm=i, own="owned"))
        ins.append(I("own.Close", len(ins) - 1, snap=0))
        j = (i * 7 + 3) % n
        for _ in range(2):
            ins.append(I("obj.LoadField", 0, field="Tuple.items", imm=j, own="borrowed",
                         keeper=0))
        ins.append(I("val.Same", len(ins) - 2, len(ins) - 1))
        ins.append(I("trace.Guard", len(ins) - 1, snap=0))
    ins.append(I("trace.Return"))
    return ins, [dict(word=0)], True


def pairs(n):
    """n pairs, each built, read and closed at once, with a word that the
    pair takes (the sink pass removes them)"""
    ins = [I("trace.Const", imm=HARNESS.int_word(1), rep="word", own="uncounted"),
           I("trace.Const", imm=2, rep="size")]
    snaps = [dict(word=0)]
    for _ in range(n):
        ins.append(I("obj.AllocTuple", 1, imm=0, snap=0, own="owned"))
        alloc = len(ins) - 1
        ins.append(I("val.AsObject", alloc))
        obj = alloc + 1
        ins.append(I("obj.InitField", obj, 0, field="Tuple.items", imm=0))
        ins.append(I("obj.InitField", obj, 0, field="Tuple.items", imm=1))
        ins.append(I("obj.LoadField", obj, field="Tuple.items", imm=1, own="borrowed",
                     keeper=alloc))
        ins.append(I("val.Same", len(ins) - 1, 0))
        ins.append(I("own.Close", alloc, snap=0))
    ins.append(I("trace.Return"))
    return ins, snaps, True


def held_owners(n):
    """n // 3 owned home loads held across as many guards and their
    snapshots (the frame's spill area holds 512 values)"""
    ins = [I("trace.Frame")]
    for i in range(n // 3):
        ins.append(I("obj.LoadField", 0, field="Frame.slots", imm=i, rep="word",
                     own="owned"))
    for i in range(n // 3):
        ins.append(I("val.IsObject", i + 1))
        ins.append(I("trace.Guard", len(ins) - 1, snap=0))
    ins.append(I("trace.Exit", snap=0))
    return ins, [dict(word=0)], False


def shared_dag(n):
    """A chain of Adds, each of the one before twice, under a repeated guard"""
    ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Const", imm=1, rep="i64")]
    x = 0
    for _ in range(n):
        ins.append(I("arith.Add", x, x))
        x = len(ins) - 1
    ins.append(I("arith.Lt", x, 1))
    cond = len(ins) - 1
    ins += [I("trace.Guard", cond, snap=0) for _ in range(n)]
    ins.append(I("trace.Return"))
    return ins, [dict(word=0)], True


def live_values(n):
    """n // 3 values live at once, more than the registers: most spill (the
    frame's spill area holds 512)"""
    ins = [I("trace.Arg", imm=0, rep="i64")]
    values = []
    for i in range(n // 3):
        ins.append(I("trace.Const", imm=i + 2, rep="i64"))
        ins.append(I("arith.Add", 0, len(ins) - 1))
        values.append(len(ins) - 1)
    total = values.pop()
    for v in reversed(values):
        ins.append(I("arith.Add", total, v))
        total = len(ins) - 1
    ins += [I("trace.Result", total, imm=0), I("trace.Return")]
    return ins, [], True


SHAPES = [dup_chain, disjoint_writes, pairs, held_owners, shared_dag, live_values]


def growth(works):
    return [b / a for a, b in zip(works, works[1:])]


class ScalingTests(unittest.TestCase):

    def test_registry(self):
        names = [p[0] for p in capi.trace_passes()]
        self.assertEqual(len(names), len(set(names)))
        # The mandatory steps close the pipeline
        self.assertEqual(names[-2:], ["compact", "verify"])
        for name, bit, form, cost, _ in capi.trace_passes():
            with self.subTest(name=name):
                self.assertIn(form, ("rules", "trace"))
                self.assertIn(cost, ("linear", "nlogn"))
                if name not in ("compact", "verify"):
                    self.assertNotEqual(bit, 0)

    def test_shapes_verify(self):
        for shape in SHAPES:
            with self.subTest(shape=shape.__name__):
                self.assertIsNone(capi.trace_verify(*shape(16)))

    def test_every_pass_scales(self):
        names = [p[0] for p in capi.trace_passes()] + ["allocate"]
        for shape in SHAPES:
            traces = [shape(n) for n in SIZES]
            for name in names:
                with self.subTest(shape=shape.__name__, name=name):
                    works = [capi.trace_pass_work(ins, snaps, name, kernel)
                             for ins, snaps, kernel in traces]
                    self.assertGreater(works[0], 0)
                    for g in growth(works):
                        self.assertLessEqual(g, GROWTH, works)


LONG_UNPACK = """
import _testinternalcapi as t
t.trace_configure(-1, 0)
names = ", ".join("v%d" % i for i in range(10))
rows = []
for words in {sizes!r}:
    lines = ["def long_unpack(n, items):", "    " + names.replace(",", " =") + " = None",
             "    for i in range(n):"]
    lines += ["        " + names + " = items"] * words
    lines.append("    return v0, v9")
    exec("\\n".join(lines))
    long_unpack(30, tuple(range(10)))
    out = t.trace_compile_last()
    rows.append((out["why"], out["counts"]["instructions"], out["opt"]["work"]))
print(repr(rows))
"""


class LongUnpackTests(unittest.TestCase):

    def test_long_unpack_scales(self):
        # Unpack.Tuple words: some 32 instructions each, with ten owners
        # held and released per word
        sizes = (25, 100, 400)
        res = script_helper.assert_python_ok(
            "-c", textwrap.dedent(LONG_UNPACK.format(sizes=sizes)),
            PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
        rows = ast.literal_eval(res.out.decode().splitlines()[-1])
        for why, _, _ in rows:
            self.assertEqual(why, "")
        for name in rows[0][2]:
            works = [work[name] for _, _, work in rows]
            if works[0] == 0:
                continue
            with self.subTest(name=name):
                for g in growth(works):
                    self.assertLessEqual(g, GROWTH, works)


if __name__ == "__main__":
    unittest.main()
