"""The optimizer's passes over traces (jit.md §6.8) and the verifier's checks
behind them (pass 7).

Traces are built by hand as the backend's tests build them
(test_trace_backend): lists of instruction and snapshot dicts.
_testinternalcapi.trace_optimize replays such a trace through the forward
rules, as the log compiler emits, then runs the backward passes; it returns
the optimized trace in the same form.  An optimized kernel or frame trace is
compiled and run again where its behaviour matters.

The differential tests run every loop of test_trace_compile in a child
process, as that module does, with the passes and without them
(trace_set_passes, a test hook), and compare what the loops give.
"""

import ast
import io
import opcode
import os
import sys
import sysconfig
import tempfile
import textwrap
import types
import unittest
from pathlib import Path

from test import support, test_tools
from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_optimize") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")
from test import test_trace_backend as backend
from test.test_trace_backend import I, S, SLOT, h, loop_trace, run_kernel

test_tools.skip_if_missing("cases_generator")
with test_tools.imports_under_tool("cases_generator"):
    import rop_check
    import rop_rules
    import rop_jit_ops

ALL = capi.TRACE_PASS_ALL
# The word of the inline int 1
W = backend.HARNESS.int_word(1)
F = rop_jit_ops.Fact
RESULT = rop_jit_ops.RESULT


def type_named(symbol):
    """The type object of a C symbol that an op table entry names"""
    if symbol is None:
        return None
    return {"PyLong_Type": int, "PyFloat_Type": float, "PyBool_Type": bool,
            "_PyNone_Type": type(None), "PyUnicode_Type": str, "PyList_Type": list,
            "PyTuple_Type": tuple, "PyDict_Type": dict, "PySet_Type": set,
            "PySlice_Type": slice,
            "PyFunction_Type": types.FunctionType,
            "PyCell_Type": types.CellType,
            "PyCFunction_Type": type(len),
            "PyMethodDescr_Type": type(list.append),
            "PyRangeIter_Type": type(iter(range(0)))}[symbol]


LOAD_CSE, FORWARD, REFCOUNT, DCE, SHARE, FOLD, CSE, GUARDS, NAN, PEEL, SINK, VFRAME, UNROLL = (
    1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096)


def optimize(ins, snaps=(), passes=ALL, kernel=True):
    out = capi.trace_optimize(ins, list(snaps), passes, kernel)
    return out


def as_input(ins):
    """Optimized instructions in the form the builder takes"""
    keep = []
    for d in ins:
        d = {k: v for k, v in d.items()
             if not (v is None or (k in ("snap", "keeper") and v == -1))}
        keep.append(d)
    return keep


def ops(out):
    return [d["op"] for d in out["instructions"]]


def pair(item="owned"):
    """A pair of an uncounted word and a second word, built and read at once;
    the pair takes the owner of the second"""
    return [
        I("core.Const", imm=W, rep="word", own="uncounted"),                  # 0
        (I("trace.Arg", imm=1, rep="word", own="owned") if item == "owned"
         else I("core.Const", imm=W, rep="word", own="uncounted")),           # 1
        I("core.Const", imm=2, rep="size"),                                   # 2
        I("obj.AllocTuple", 2, imm=0, snap=0, own="owned"),                    # 3
        I("val.AsObject", 3),                                                  # 4
        I("obj.InitField", 4, 0, field="Tuple.items", imm=0),                  # 5
        I("obj.InitField", 4, 1, field="Tuple.items", imm=1),                  # 6
        I("obj.LoadField", 4, field="Tuple.items", imm=1, own="borrowed", keeper=3),   # 7
        I("trace.Result", 7, imm=0),                                           # 8
        I("own.Close", 3, snap=1),                                             # 9
        I("trace.Return"),
    ]


def pair_snaps(item="owned"):
    # The first exit holds the owner that the pair takes; the close's holds nothing
    return [dict(word=0, releases=[1]) if item == "owned" else dict(word=0), dict(word=0)]


# A kernel's frame: in[0] an object pointer, in[1] another
def args2():
    return [I("trace.Arg", imm=0, rep="ptr"), I("trace.Arg", imm=1, rep="ptr")]


def version_guard(obj, version_const):
    """obj.TypeIs's expansion: Object.type, Type.version, arith.Eq, guard"""
    return [I("obj.LoadField", obj, field="Object.type", imm=-1),
            I("obj.LoadField", None, field="Type.version", imm=-1),
            I("arith.Eq", None, version_const),
            I("core.Guard", None, snap=0)]


def place(ins, block):
    """Append block to ins, its None operands naming the instruction before"""
    for d in block:
        d = dict(d)
        d["args"] = tuple(len(ins) - 1 if a is None else a for a in d.get("args", ()))
        ins.append(d)
    return len(ins) - 1


# The kernel of test_trace_backend's list walk: each item is loaded,
# duplicated, compared and closed
LIST_KERNEL = [
    I("trace.Arg", imm=0, rep="ptr"),                     # 0 list
    I("trace.Arg", imm=1, rep="word",
      own="borrowed", keeper=0),                           # 1 marker
    I("obj.LoadField", 0, field="List.size"),             # 2 size
    I("core.Const", imm=0, rep="size"),                  # 3
    I("core.Const", imm=1, rep="size"),                  # 4
    I("trace.Loop"),                                      # 5
    I("core.Phi", 3, 15),                                # 6 i
    I("core.Phi", 3, 16),                                # 7 count
    I("trace.Result", 7, imm=0),                          # 8
    I("arith.Lt", 6, 2),                                  # 9
    I("core.Guard", 9, snap=0),                          # 10
    I("obj.LoadField", 0, 6, field="List.items",
      own="borrowed", keeper=0),                           # 11 item
    I("own.Dup", 11, own="owned"),                        # 12
    I("val.Same", 12, 1),                                 # 13
    I("own.Close", 12, snap=0),                           # 14
    I("arith.Add", 6, 4),                                 # 15
    I("arith.Add", 7, 13),                                # 16
]

# The same with a store into the list's items between the Dup and the Close
LIST_KERNEL_WRITTEN = [
    *LIST_KERNEL[:6],
    I("core.Phi", 3, 18),                                # 6 i
    I("core.Phi", 3, 19),                                # 7 count
    *LIST_KERNEL[8:13],
    I("core.Const", imm=0, rep="word", own="uncounted"), # 13
    I("obj.StoreField", 0, 6, 13, field="List.items",
      own="owned"),                                        # 14 the old item
    I("own.Close", 14, snap=1),                           # 15
    I("val.Same", 12, 1),                                 # 16
    I("own.Close", 12, snap=0),                           # 17
    I("arith.Add", 6, 4),                                 # 18
    I("arith.Add", 7, 16),                                # 19
]


# The loops of test_trace_compile that the differential tests run, each
# with the arguments whose counts they compare
DIFF_LOOPS = [
    ("int_counter", "1000"),
    ("float_accumulator", "1000"),
    ("list_walk", "list(range(1000))"),
    ("branching", "1000, 0"),
    ("branching", "1000, 500"),
    ("attribute_read", "1000, Point(3)"),
    ("attribute_hold", "1000, Point(object())"),
    ("last_item", "[object() for _ in range(1000)]"),
    ("adding", "1000"),
]

DIFF_PROGRAM = """
t.trace_set_passes({mask})
rows = []
for name, argsrc in {loops!r}:
    fn = globals()[name]
    args = eval("(" + argsrc + ",)")
    objs = [a for a in args if not isinstance(a, int)]
    objs += [getattr(a, "x") for a in args if isinstance(a, Point)]
    before = [sys.getrefcount(o) for o in objs]
    start = exits(fn)
    results = [fn(*args) for _ in range(3)]
    shown = [r if isinstance(r, (int, float, tuple)) else type(r).__name__
             for r in results]
    del results
    after = [sys.getrefcount(o) for o in objs]
    rows.append((name, argsrc, shown, [a - b for a, b in zip(after, before)],
                 exits(fn) - start))
print(repr(rows))
"""

COUNTS_PROGRAM = """
rows = []
for name, argsrc in {loops!r}:
    for mask in {masks!r}:
        t.trace_set_passes(mask)
        # A fresh copy of the function records its loop anew
        fn = type(globals()[name])(globals()[name].__code__.replace(), globals())
        fn(*eval("(" + argsrc + ",)"))
        out = t.trace_compile_last()
        rows.append((name, mask, out["counts"], out["opt"], out["why"]))
print(repr(rows))
"""

# The cumulative pass masks of the per-pass counts.  Peeling emits the
# iteration twice, so every step peels and the passes reduce the doubled
# trace.
_EMIT = PEEL | FOLD | CSE | GUARDS
PASS_STEPS = [("peel", PEEL), ("fold", PEEL | FOLD), ("CSE", PEEL | FOLD | CSE),
              ("guards", _EMIT), ("load CSE", _EMIT | LOAD_CSE),
              ("forwarding", _EMIT | LOAD_CSE | FORWARD),
              ("refcount", _EMIT | LOAD_CSE | FORWARD | REFCOUNT),
              ("DCE", _EMIT | LOAD_CSE | FORWARD | REFCOUNT | DCE),
              ("sharing", ALL & ~UNROLL)]


def child(source, mode, sides=False):
    """Run source in a child; the programs that read the thread's last log
    grow no side traces"""
    from test import test_trace_compile
    script = (textwrap.dedent(test_trace_compile.PRELUDE) +
              ("\n" if sides else test_trace_compile.NO_SIDES) + textwrap.dedent(source))
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT="always", PYTHON_TRACE=mode, __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


def nb_op(name):
    return [n for n, _ in opcode._nb_ops].index(name)


LONG_PROGRAM = """
names = ", ".join("v%d" % i for i in range(10))
lines = ["def long_unpack(n, items):", "    " + names.replace(",", " =") + " = None",
         "    for i in range(n):"]
lines += ["        " + names + " = items"] * {words}
lines.append("    return v0, v9")
exec("\\n".join(lines))
result = long_unpack(30, tuple(range(10)))
out = t.trace_compile_last()
print(repr((result, out["why"], out["counts"], out["opt"]["work"])))
"""


WITH_ASSERTIONS = ("--with-assertions" in (sysconfig.get_config_var("CONFIG_ARGS") or "")
                   or hasattr(sys, "gettotalrefcount"))
