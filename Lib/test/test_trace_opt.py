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
    import rop_trace_ops

ALL = capi.TRACE_PASS_ALL
# The word of the inline int 1
W = backend.HARNESS.int_word(1)
F = rop_trace_ops.Fact
RESULT = rop_trace_ops.RESULT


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
            "PyRangeIter_Type": type(iter(range(0)))}[symbol]


LOAD_CSE, FORWARD, REFCOUNT, DCE, SHARE, FOLD, CSE, GUARDS, NAN, PEEL, SINK, VFRAME = (
    1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048)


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
        I("trace.Const", imm=W, rep="word", own="uncounted"),                  # 0
        (I("trace.Arg", imm=1, rep="word", own="owned") if item == "owned"
         else I("trace.Const", imm=W, rep="word", own="uncounted")),           # 1
        I("trace.Const", imm=2, rep="size"),                                   # 2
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


class SinkTests(unittest.TestCase):
    """A pair that nothing but its own fields sees is never built"""

    def test_a_pair_that_is_built_and_read_is_not_built(self):
        out = optimize(pair(), pair_snaps())
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["sunk"], 1)
        for gone in ("obj.AllocTuple", "obj.InitField", "val.AsObject", "obj.LoadField"):
            self.assertNotIn(gone, ops(out))
        # The owner of the item that the tuple held is closed where it was
        self.assertEqual(ops(out).count("own.Close"), 1)

    def test_the_pass_is_off_with_its_bit(self):
        out = optimize(pair(), pair_snaps(), ALL & ~SINK)
        self.assertEqual(out["stats"]["sunk"], 0)
        self.assertIn("obj.AllocTuple", ops(out))

    def test_uncounted_items_need_no_close(self):
        out = optimize(pair("uncounted"), pair_snaps("uncounted"))
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["sunk"], 1)
        self.assertNotIn("own.Close", ops(out))

    def test_a_pair_that_is_stored_stays(self):
        ins = pair()
        # The pair is stored into a field of an argument: it is seen
        ins[9:9] = [I("trace.Arg", imm=2, rep="ptr"),
                    I("obj.StoreField", 10, 3, field="Tuple.items", imm=0, own="owned")]
        ins[11] = I("trace.Return")
        out = optimize(ins[:11] + [ins[11]], pair_snaps())
        self.assertEqual(out["stats"]["sunk"], 0)
        self.assertIn("obj.AllocTuple", ops(out))

    def test_a_pair_that_a_snapshot_holds_stays(self):
        ins = pair()
        # A guard between the allocation and the close exits holding the owner
        ins[8:8] = [I("val.IsObject", 7), I("trace.Guard", 8, snap=2)]
        snaps = pair_snaps() + [dict(word=0, releases=[3])]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["sunk"], 0)
        self.assertIn("obj.AllocTuple", ops(out))


class TableTests(unittest.TestCase):
    """The op table states what the optimizer reads of each contract"""

    @classmethod
    def setUpClass(cls):
        cls.program = rop_check.load(sorted(rop_check.ROP_DIR.rglob("*.rop")))
        cls.entries, _, _ = rop_trace_ops.table(cls.program)
        cls.fields = [f"{lay.name}.{f.name}" for lay, f in rop_trace_ops.fields(cls.program)]

    def test_rules_of_each_op_are_the_declared_rules_in_order(self):
        entries_by_name = {e.name: e for e in self.entries}
        fns = rop_rules.matchers(self.program, entries_by_name)
        passes = {name: bit for name, bit, form, *_ in capi.trace_passes() if form == "rules"}
        self.assertTrue(set(rop_rules.PASSES[1:]) <= set(passes))
        for e in self.entries:
            want = [(f.name, 0 if f.rule.pass_name == "mandatory" else passes[f.rule.pass_name],
                     int(isinstance(f.rule, rop_rules.RewriteRule) or f.rule.operands_only))
                    for f in fns if e.name in rop_rules.selects(f.rule, self.entries)]
            with self.subTest(op=e.name):
                self.assertEqual(capi.trace_rules(e.name), want)

    def test_table_matches_the_generator(self):
        for e in self.entries:
            with self.subTest(op=e.name):
                info = capi.trace_op(e.name)
                writes, spends, fresh, pure, tests = info[5:10]
                if e.writes is rop_trace_ops.ALL_FIELDS:
                    self.assertIsNone(writes)
                else:
                    self.assertEqual(sorted(writes), sorted(self.fields[i] for i in e.writes))
                self.assertEqual(spends, e.spends)
                self.assertEqual(fresh, int(e.fresh))
                self.assertEqual(pure, int(e.pure))
                self.assertEqual(tests, tuple((f, i) for f, i, _ in e.tests))
                requires, ensures, decides = info[10:]
                self.assertEqual(requires, tuple((f, i, type_named(ty))
                                                 for f, i, ty in e.requires + e.home_requires))
                self.assertEqual(ensures, tuple((c, f, s, type_named(ty))
                                                for c, f, s, ty in e.ensures))
                self.assertEqual(decides, int(e.tests_decide))

    def fact_table(self, source):
        """The op table entry of the row probe that source declares, beside
        the library's rows and facts"""
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "row.rop")
            with open(path, "w") as f:
                f.write(source)
            program = rop_check.load(
                sorted(rop_check.ROP_DIR.rglob("*.rop")) + [Path(path)])
        self.assertEqual(program.diagnostics, ())
        entries, _, _ = rop_trace_ops.table(program)
        return next(e for e in entries if e.name in ("val.Probe",))

    @support.subTests("row,requires,ensures,witnessed", [
        # A precondition on an operand
        ("""extern val.Probe(%v: B) -> Scaled51 effects()
              requires(val.IsInlineInt(v)) c probe as scalar
              evidence(review: "r", contract: "c");""",
         ((F.INLINE_INT, 0, None),), (), ()),
        # A result fact, guaranteed of the result whenever the row gives it
        ("""extern val.Probe(%t: Bool) -> O effects()
              ensures(result.obj.IsExact(result, bool)) c probe as value
              evidence(review: "r", contract: "c");""",
         (), ((0, F.EXACT, RESULT, "PyBool_Type"),), ()),
        # A case's payload fact, and an operand fact its guard establishes
        ("""extern val.Probe(%z: F64) cases(hit(%v: O), cold absent())
              effects() ensures(hit.val.IsInlineFloat(v), hit.val.NotNaN(z))
              c probe as bool_out_hit evidence(review: "r", contract: "c");""",
         (), ((0, F.INLINE_FLOAT, RESULT, None), (0, F.NOT_NAN, 0, None)), ()),
        # A fact the trace's facts do not state is carried by a witness
        ("""extern val.Probe(%k: B, %v: B) -> B effects()
              requires(obj.InBounds(k, v)) c probe as borrow
              evidence(review: "r", contract: "c");""",
         (), (), ("obj.InBounds(k, v)",)),
    ])
    def test_facts_from_declarations(self, row, requires, ensures, witnessed):
        e = self.fact_table(row)
        self.assertEqual(e.requires, requires)
        self.assertEqual(e.ensures, ensures)
        self.assertEqual(e.witnessed, witnessed)

    def test_a_home_requirement_is_of_the_slot_value(self):
        # push_plan takes its callable's home by address: its exact-function
        # requirement is of the value the slot holds, which pass 7 proves
        e = next(e for e in self.entries if e.name == "call.PushPlan")
        self.assertEqual(e.requires, ())
        self.assertEqual([(f, ty) for f, _, ty in e.home_requires],
                         [(F.EXACT, "PyFunction_Type")])

    def test_the_ascii_char_requires_compact_ascii(self):
        e = next(e for e in self.entries if e.name == "obj.UnicodeAsciiChar")
        self.assertIn(F.EXACT, [f for f, _, _ in e.requires])
        self.assertEqual(e.witnessed, ("obj.InBounds(k, v)",))
        at = next(e for e in self.entries if e.name == "obj.AsciiCharAt")
        ensured = {f for _, f, _, _ in at.ensures}
        self.assertEqual(ensured, {F.IMMORTAL, F.COMPACT_ASCII})

    def test_no_lowered_row_has_an_unstated_fact(self):
        # Every declared fact of a lowered row is a fact of a value, of a
        # home's value, or a witnessed requirement; nothing is left unchecked
        out = io.StringIO()
        rop_trace_ops.write_table(out, self.program, [])
        self.assertNotIn("does not check", out.getvalue())

    def test_implications_from_facts_rop(self):
        implies, exact = rop_trace_ops.fact_implies(self.program, F.INLINE_INT)
        self.assertEqual(implies, {F.INLINE_INT, F.INLINE_NUMBER, F.PRESENT, F.EXACT})
        self.assertEqual(exact.name, "int")
        # An inline type's exact fact is no object; an immortal type's owns no count
        Builtin = rop_trace_ops.BuiltinType
        self.assertNotIn(F.OBJECT, rop_trace_ops.exact_implies(self.program, Builtin.int))
        self.assertIn(F.IMMORTAL, rop_trace_ops.exact_implies(self.program, Builtin.bool))
        self.assertEqual(rop_trace_ops.exact_implies(self.program, Builtin.str),
                         {F.EXACT, F.PRESENT, F.OBJECT})
        self.assertLessEqual({F.INLINE_INT, F.INLINE_FLOAT, F.TAGGED_INDEX, F.IMMORTAL},
                             rop_trace_ops.uncounted_facts())

    def test_kill_model_from_declarations(self):
        # A field op writes its own field; runs_python writes every field
        self.assertEqual(capi.trace_op("obj.StoreField")[5], [])
        self.assertIsNone(capi.trace_op("call.Native")[5])
        self.assertEqual(capi.trace_op("trace.Flush")[5], ["Frame.slots"])
        # own.Close writes nothing (heap facts survive a release)
        self.assertEqual(capi.trace_op("own.Close")[5], [])
        # obj.Allocate's rows give new objects
        self.assertEqual(capi.trace_op("obj.AllocTuple")[7], 1)
        # val.BothInlineInt establishes IsInlineInt of both operands
        self.assertEqual(capi.trace_op("val.BothInlineInt")[9], ((1, 0), (1, 1)))


# A kernel's frame: in[0] an object pointer, in[1] another
def args2():
    return [I("trace.Arg", imm=0, rep="ptr"), I("trace.Arg", imm=1, rep="ptr")]


def version_guard(obj, version_const):
    """obj.TypeIs's expansion: Object.type, Type.version, arith.Eq, guard"""
    return [I("obj.LoadField", obj, field="Object.type", imm=-1),
            I("obj.LoadField", None, field="Type.version", imm=-1),
            I("arith.Eq", None, version_const),
            I("trace.Guard", None, snap=0)]


def place(ins, block):
    """Append block to ins, its None operands naming the instruction before"""
    for d in block:
        d = dict(d)
        d["args"] = tuple(len(ins) - 1 if a is None else a for a in d.get("args", ()))
        ins.append(d)
    return len(ins) - 1


class ForwardRuleTests(unittest.TestCase):
    """Passes 3 and 4 and guard elimination, at emission"""

    def test_load_cse(self):
        ins = args2() + [
            I("obj.LoadField", 0, field="List.size"),          # 2
            I("obj.LoadField", 0, field="List.size"),          # 3: is 2
            I("arith.Add", 2, 3),
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out = optimize(ins)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["loads_cse"], 1)
        self.assertEqual(ops(out).count("obj.LoadField"), 1)
        add = out["instructions"][ops(out).index("arith.Add")]
        self.assertEqual(add["args"][0], add["args"][1])

    def test_guard_eliminated_as_compare_cse(self):
        ins = args2() + [I("trace.Const", imm=1234, rep="i64")]   # 2
        g1 = place(ins, version_guard(0, 2))
        g2 = place(ins, version_guard(0, 2))
        ins += [I("trace.Return")]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("trace.Guard"), 1)
        self.assertEqual(out["stats"]["guards_elided"], 1)
        self.assertEqual(out["stats"]["loads_cse"], 2)
        self.assertEqual(len(out["elided"]), 1)

    def elided_proof_trace(self, depth, shared):
        """A guard on a compare of a chain of depth Adds, guarded twice: the
        second guard is elided and its proof walks the chain.  In a shared
        chain each Add reads the one before twice."""
        ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Const", imm=1, rep="i64")]
        x = 0
        for _ in range(depth):
            ins.append(I("arith.Add", x, x if shared else 1))
            x = len(ins) - 1
        ins.append(I("arith.Lt", x, 1))
        cond = len(ins) - 1
        ins += [I("trace.Guard", cond, snap=0), I("trace.Guard", cond, snap=0),
                I("trace.Return")]
        return ins

    def test_elided_guard_proof_visits_a_shared_dag_once(self):
        # 2**40 paths, 41 instructions: the proof is linear in the DAG
        ins = self.elided_proof_trace(40, shared=True)
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["guards_elided"], 1)

    def test_elided_guard_proof_deeper_than_its_work_list(self):
        ins = self.elided_proof_trace(300, shared=False)
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["guards_elided"], 1)

    def test_guard_after_a_store_to_its_field_stays(self):
        ins = args2() + [I("trace.Const", imm=1234, rep="i64")]   # 2
        place(ins, version_guard(0, 2))                            # 3..6
        # A different version: storing 1234 would forward it to the second
        # load and prove the guard by its constants
        ins.append(I("trace.Const", imm=4321, rep="i64"))          # 7
        ins.append(I("obj.StoreField", 3, 7, field="Type.version", imm=-1))
        place(ins, version_guard(0, 2))
        ins += [I("trace.Return")]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("trace.Guard"), 2)
        self.assertEqual(out["stats"]["guards_elided"], 0)
        # Object.type is not written, so its load is shared; Type.version is
        self.assertEqual(out["stats"]["loads_cse"], 1)

    def test_store_to_a_different_field_keeps_the_guard_away(self):
        "A store kills facts over its own field only (jit.md 6.9, self.x += 1)"
        ins = args2() + [I("trace.Const", imm=1234, rep="i64")]
        place(ins, version_guard(0, 2))
        ins.append(I("obj.StoreField", 0, 2, field="List.size"))
        place(ins, version_guard(0, 2))
        ins += [I("trace.Return")]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("trace.Guard"), 1)

    def test_load_after_store_takes_the_stored_value(self):
        ins = args2() + [
            I("trace.Const", imm=7, rep="size"),               # 2
            I("obj.StoreField", 0, 2, field="List.size"),      # 3
            I("obj.LoadField", 0, field="List.size"),          # 4: is 2
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        out = optimize(ins)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["loads_forwarded"], 1)
        self.assertNotIn("obj.LoadField", ops(out))
        result = out["instructions"][ops(out).index("trace.Result")]
        self.assertEqual(out["instructions"][result["args"][0]]["op"], "trace.Const")
        # The store stays: other code can see the object
        self.assertIn("obj.StoreField", ops(out))

    def test_store_to_another_object_may_alias(self):
        ins = args2() + [
            I("obj.LoadField", 0, field="List.size"),          # 2
            I("trace.Const", imm=7, rep="size"),               # 3
            I("obj.StoreField", 1, 3, field="List.size"),      # 4: may be in[0]
            I("obj.LoadField", 0, field="List.size"),          # 5
            I("arith.Add", 2, 5),
            I("trace.Result", 6, imm=0),
            I("trace.Return"),
        ]
        out = optimize(ins)
        self.assertEqual(ops(out).count("obj.LoadField"), 2)
        self.assertEqual(out["stats"]["loads_cse"], 0)

    def allocations(self):
        return [
            I("trace.Const", imm=2, rep="size"),                            # 0
            I("obj.AllocTuple", 0, imm=0, snap=0, own="owned"),  # 1
            I("obj.AllocTuple", 0, imm=0, snap=0, own="owned"),  # 2
            I("val.AsObject", 1),                                           # 3
            I("val.AsObject", 2),                                           # 4
        ]

    def test_different_allocations_do_not_alias(self):
        ins = self.allocations() + [
            I("obj.LoadField", 3, field="Tuple.size"),         # 5
            I("obj.StoreField", 4, 0, field="Tuple.size"),     # 6: the other tuple
            I("obj.LoadField", 3, field="Tuple.size"),         # 7: is 5
            I("arith.Add", 5, 7),
            I("trace.Result", 8, imm=0),
            I("own.Close", 1, snap=2),
            I("own.Close", 2, snap=3),
            I("trace.Return"),
        ]
        ins[2] = dict(ins[2], snap=1)
        snaps = [dict(word=0), dict(word=0, releases=[1]), dict(word=0, releases=[2]),
                 dict(word=0)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["loads_cse"], 1)
        self.assertEqual(ops(out).count("obj.LoadField"), 1)

    def test_an_allocation_does_not_alias_an_older_object(self):
        ins = [I("trace.Arg", imm=0, rep="ptr")] + [
            dict(d, args=tuple(a + 1 for a in d.get("args", ())))
            for d in self.allocations()[:2]] + [
            I("val.AsObject", 2),                              # 3
            I("obj.LoadField", 0, field="Tuple.size"),         # 4
            I("obj.StoreField", 3, 1, field="Tuple.size"),     # 5: the new tuple
            I("obj.LoadField", 0, field="Tuple.size"),         # 6: is 4
            I("arith.Add", 4, 6),
            I("trace.Result", 7, imm=0),
            I("own.Close", 2, snap=0),
            I("trace.Return"),
        ]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["loads_cse"], 1)

    def test_loop_header_drops_loads(self):
        "A store later in the body changes the field for the next iteration"
        ins = args2() + [
            I("obj.LoadField", 0, field="List.size"),          # 2
            I("trace.Const", imm=1, rep="size"),               # 3
            I("trace.Loop"),                                   # 4
            I("trace.Phi", 2, 8),                              # 5
            I("obj.LoadField", 0, field="List.size"),          # 6: not 2
            I("arith.Lt", 6, 5),                               # 7
            I("arith.Add", 5, 3),                              # 8
            I("trace.Guard", 7, snap=0),
        ]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("obj.LoadField"), 2)

    def test_pure_values_survive_the_header(self):
        ins = args2() + [
            I("obj.LoadField", 0, field="List.size"),          # 2
            I("trace.Const", imm=1, rep="size"),               # 3
            I("arith.Add", 2, 3),                              # 4
            I("trace.Loop"),                                   # 5
            I("trace.Phi", 3, 8),                              # 6
            I("arith.Add", 2, 3),                              # 7: is 4
            I("arith.Add", 6, 7),                              # 8
            I("arith.Lt", 6, 7),                               # 9
            I("trace.Guard", 9, snap=0),
        ]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("arith.Add"), 2)

    def test_runs_python_kills_every_field(self):
        for call, guards in ((I("trace.Flush"), 1),                 # Frame.slots only
                             (I("call.Native", 0, 1, 2, 0, snap=0), 2)):
            with self.subTest(op=call["op"]):
                ins = args2() + [I("trace.Const", imm=1234, rep="i64")]
                place(ins, version_guard(0, 2))
                ins.append(call)
                place(ins, version_guard(0, 2))
                ins += [I("trace.Return")]
                out = optimize(ins, [dict(word=0)])
                self.assertEqual(ops(out).count("trace.Guard"), guards)


# The kernel of test_trace_backend's list walk: each item is loaded,
# duplicated, compared and closed
LIST_KERNEL = [
    I("trace.Arg", imm=0, rep="ptr"),                     # 0 list
    I("trace.Arg", imm=1, rep="word",
      own="borrowed", keeper=0),                           # 1 marker
    I("obj.LoadField", 0, field="List.size"),             # 2 size
    I("trace.Const", imm=0, rep="size"),                  # 3
    I("trace.Const", imm=1, rep="size"),                  # 4
    I("trace.Loop"),                                      # 5
    I("trace.Phi", 3, 15),                                # 6 i
    I("trace.Phi", 3, 16),                                # 7 count
    I("trace.Result", 7, imm=0),                          # 8
    I("arith.Lt", 6, 2),                                  # 9
    I("trace.Guard", 9, snap=0),                          # 10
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
    I("trace.Phi", 3, 18),                                # 6 i
    I("trace.Phi", 3, 19),                                # 7 count
    *LIST_KERNEL[8:13],
    I("trace.Const", imm=0, rep="word", own="uncounted"), # 13
    I("obj.StoreField", 0, 6, 13, field="List.items",
      own="owned"),                                        # 14 the old item
    I("own.Close", 14, snap=1),                           # 15
    I("val.Same", 12, 1),                                 # 16
    I("own.Close", 12, snap=0),                           # 17
    I("arith.Add", 6, 4),                                 # 18
    I("arith.Add", 7, 16),                                # 19
]


class RefcountTests(unittest.TestCase):
    """Pass 5"""

    def test_pair_cancelled(self):
        out = optimize(LIST_KERNEL, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["pairs"], 1)
        self.assertNotIn("own.Dup", ops(out))
        self.assertNotIn("own.Close", ops(out))
        # The optimized kernel runs with the same result and refcounts
        marker = object()
        items = [marker, 1, marker, "x", 2.5, marker, None] * 5
        before = sys.getrefcount(marker)
        t = capi.trace_compile(as_input(out["instructions"]), out["snapshots"])
        for _ in range(3):
            status, outs, _ = run_kernel(t, id(items), backend.HARNESS.object_word(marker))
            self.assertEqual(status, 1)
            self.assertEqual(outs[0], items.count(marker))
        self.assertEqual(sys.getrefcount(marker), before)

    def test_pair_kept_when_its_keeper_is_written(self):
        ins, snaps = LIST_KERNEL_WRITTEN, [dict(word=0), dict(word=0, releases=[12])]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["pairs"], 0)
        self.assertIn("own.Dup", ops(out))

    def test_no_op_on_an_uncounted_value(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="owned"),        # 0
            I("own.Dup", 0, own="owned"),                          # 1
            I("val.BothInlineInt", 1, 1),                          # 2
            I("trace.Guard", 2, snap=0),                           # 3: 1, and so 0, is an int
            I("own.Close", 0, snap=1),                             # 4: goes
            I("trace.Const", imm=W, rep="word",
              own="uncounted"),                                    # 5
            I("own.Dup", 5, own="owned"),                          # 6: goes
            I("trace.Result", 6, imm=0),
            I("trace.Result", 1, imm=1),
            I("trace.Return"),
        ]
        snaps = [dict(word=0, releases=[0, 1]), dict(word=0, releases=[1])]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["closes"], 1)
        # Both #6 (already uncounted) and #1 (proven uncounted at #3 with no
        # consuming/flush/phi use) are eliminated while keeping the exit balance.
        self.assertEqual(out["stats"]["dups"], 2)
        self.assertEqual(ops(out).count("own.Dup"), 0)
        self.assertNotIn("own.Close", ops(out))


class DeadCodeTests(unittest.TestCase):
    """Pass 6 keeps guards, effects and values a snapshot names"""

    def test_dead_code(self):
        ins = args2() + [
            I("trace.Const", imm=5, rep="size"),                    # 2: dead
            I("obj.LoadField", 0, field="List.size"),               # 3: dead
            I("arith.Add", 3, 2),                                   # 4: dead
            I("obj.LoadField", 0, field="Tuple.size"),              # 5: a guard's
            I("arith.Lt", 5, 5),                                    # 6
            I("trace.Guard", 6, snap=0),                            # 7
            I("obj.LoadField", 0, field="List.items", imm=1,
              own="borrowed", keeper=0),                             # 8: a snapshot's
            I("trace.Const", imm=0, rep="size"),                    # 9
            I("obj.StoreField", 1, 9, field="List.size"),           # 10: an effect
            I("arith.LtU", 5, 5),                                   # 11
            I("trace.Guard", 11, snap=1),                           # 12
            I("trace.Return"),
        ]
        snaps = [dict(word=0), dict(word=1, homes=[(0, 8)])]
        out = optimize(ins, snaps, passes=DCE)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["dead"], 3)
        self.assertEqual(out["stats"]["dead_loads"], 1)
        names = ops(out)
        self.assertEqual(names.count("obj.LoadField"), 2)
        self.assertIn("obj.StoreField", names)
        self.assertEqual(names.count("trace.Guard"), 2)
        home = out["snapshots"][out["instructions"][-2]["snap"]]["homes"][0]
        self.assertEqual(out["instructions"][home[1]]["field"], "List.items")


class SnapshotSharingTests(unittest.TestCase):
    def test_equal_snapshots_are_shared(self):
        ins = args2() + [
            I("obj.LoadField", 0, field="List.size"),          # 2
            I("arith.Lt", 2, 2),                               # 3
            I("trace.Guard", 3, snap=0),                       # 4
            I("arith.Eq", 2, 2),                               # 5
            I("trace.Guard", 5, snap=1),                       # 6: same state
            I("arith.LtU", 2, 2),                              # 7
            I("trace.Guard", 7, snap=2),                       # 8: another word
            I("trace.Return"),
        ]
        snaps = [dict(word=3, homes=[(0, 2)]), dict(word=3, homes=[(0, 2)]),
                 dict(word=4, homes=[(0, 2)])]
        out = optimize(ins, snaps, passes=SHARE)
        self.assertEqual(out["stats"]["snaps_shared"], 1)
        self.assertEqual(len(out["snapshots"]), 2)
        guards = [d for d in out["instructions"] if d["op"] == "trace.Guard"]
        self.assertEqual(guards[0]["snap"], guards[1]["snap"])
        self.assertNotEqual(guards[1]["snap"], guards[2]["snap"])

    def test_shared_snapshot_restores_the_right_homes(self):
        """h's loop with a second guard after the bound test, which fails at
        i == 4 and leaves through the bound test's snapshot: the
        interpreter goes on from there with i written back"""
        ins, snaps, head, jump = loop_trace([])
        loop = next(k for k, d in enumerate(ins) if d["op"] == "trace.Loop")
        phi, guard = loop + 1, loop + 3
        ins[guard + 1:guard + 1] = [
            I("trace.Const", imm=4 * S, rep="scaled"),
            I("arith.Ne", phi, guard + 1),
            I("trace.Guard", guard + 2, snap=len(snaps)),
        ]
        for d in ins[guard + 4:]:
            d["args"] = tuple(a + 3 if a > guard else a for a in d.get("args", ()))
        ins[phi]["args"] = (ins[phi]["args"][0], ins[phi]["args"][1] + 3)
        # The snapshots name the moved rows too (the backedge's names the
        # increment), which a forced exit restores
        for s in snaps:
            s["homes"] = [(slot, ref + 3 if ref > guard else ref)
                          for slot, ref in s.get("homes", ())]
        snaps.append(dict(snaps[ins[guard]["snap"]]))
        out = optimize(ins, snaps, kernel=False)
        self.assertIsNone(out["verify_after"], out)
        self.assertGreaterEqual(out["stats"]["snaps_shared"], 1)
        guards = [d for d in out["instructions"] if d["op"] == "trace.Guard"]
        self.assertEqual(guards[-2]["snap"], guards[-1]["snap"])
        t = capi.trace_compile(as_input(out["instructions"]), out["snapshots"], h.__code__,
                               head)
        for n in (3, 10):
            with self.subTest(n=n):
                result, entered = capi.trace_run(t, h, jump, (n, None, 1.0))
                self.assertEqual(entered, 1)
                self.assertEqual(result, h(n, None, 1.0))


class VerifierTests(unittest.TestCase):
    """Pass 7: what the verifier refuses"""

    def refuse(self, ins, snaps, kernel=True):
        msg = capi.trace_verify(ins, snaps, kernel)
        self.assertIsNotNone(msg)
        return msg

    def owner_trace(self, homes, releases, close=True):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                                       # 1
            I("trace.Const", imm=1, rep="bool"),                                # 2
            I("trace.Guard", 2, snap=0),                                        # 3
        ]
        if close:
            ins.append(I("own.Close", 1, snap=1))
        ins.append(I("trace.Return"))
        return ins, [dict(word=0, homes=homes, releases=releases), dict(word=0)]

    def test_snapshot_ownership(self):
        ok = self.owner_trace([], [1])
        self.assertIsNone(capi.trace_verify(*ok, True))
        ok = self.owner_trace([(0, 1)], [])
        self.assertIsNone(capi.trace_verify(*ok, True))
        self.assertIn("loses the owner", self.refuse(*self.owner_trace([], [])))
        self.assertIn("twice", self.refuse(*self.owner_trace([(0, 1)], [1])))
        ins, snaps = self.owner_trace([], [1])
        snaps[1] = dict(word=0, releases=[1])       # the close's snapshot
        self.assertIn("no longer holds", self.refuse(ins, snaps))

    def test_owned_home_stays_in_its_slot(self):
        """A load that takes a home's count leaves it in the frame until a
        snapshot writes the home: a snapshot that writes the home with
        another value must release it"""
        def ins(snap):
            return [
                I("trace.Frame"),                                               # 0
                I("obj.LoadField", 0, field="Frame.slots", imm=1, rep="word", own="owned"),  # 1
                I("trace.Const", imm=W, rep="word", own="uncounted"),  # 2
                I("trace.Const", imm=1, rep="bool"),                            # 3
                I("trace.Guard", 3, snap=snap),                                 # 4
                I("trace.Exit", snap=snap),                                     # 5
            ]
        snaps = [dict(word=0), dict(word=0, homes=[(1, 2)]),
                 dict(word=0, homes=[(1, 2)], releases=[1])]
        self.assertIsNone(capi.trace_verify(ins(0), snaps, False))
        self.assertIn("loses the owner %1", self.refuse(ins(1), snaps, False))
        self.assertIsNone(capi.trace_verify(ins(2), snaps, False))

    def test_owner_leaking_round_the_loop(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("trace.Const", imm=1, rep="bool"),                                # 1
            I("trace.Loop"),                                                    # 2
            I("own.Dup", 0, own="owned"),                                       # 3
            I("trace.Guard", 1, snap=0),                                        # 4
        ]
        self.assertIn("neither spent nor carried",
                      self.refuse(ins, [dict(word=0, releases=[3])]))

    def test_preheader_owner_spent_in_the_loop(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                                       # 1
            I("trace.Loop"),                                                    # 2
            I("own.Close", 1, snap=0),                                          # 3
        ]
        self.assertIn("defined before the loop, on every iteration",
                      self.refuse(ins, [dict(word=0)]))

    def test_removed_guard_proved_by_facts_or_an_earlier_guard(self):
        def is_object(value):
            return [value,                                                         # 0
                    I("val.IsObject", 0),                                          # 1
                    dict(elide=1), I("trace.Return")]
        # A constant's facts are of its bits; an annotation proves nothing
        none = I("trace.Const", imm=backend.HARNESS.object_word(None), rep="word",
                 own="uncounted")
        self.assertIsNone(capi.trace_verify(is_object(none), [], True))
        arg = I("trace.Arg", imm=0, rep="word", own="borrowed")
        self.assertIn("nothing proves", self.refuse(is_object(arg), []))
        # A guard that b is false is a guard on arith.Eq(b, 0)
        def guarded_false(want):
            return [I("trace.Arg", imm=0, rep="bool"),                          # 0
                    I("trace.Const", imm=0, rep="bool"),                        # 1
                    I("arith.Eq", 0, 1),                                        # 2
                    I("trace.Guard", 2, snap=0),                                # 3
                    dict(elide=0, want=want), I("trace.Return")]
        self.assertIsNone(capi.trace_verify(guarded_false(0), [dict(word=0)], True))
        self.assertIn("nothing proves", self.refuse(guarded_false(1), [dict(word=0)]))

    def test_removed_guard_whose_fact_is_killed(self):
        ins = args2() + [I("trace.Const", imm=1234, rep="i64")]   # 2
        place(ins, version_guard(0, 2))                            # 3..6
        cond = 5
        good = ins + [dict(elide=cond), I("trace.Return")]
        self.assertIsNone(capi.trace_verify(good, [dict(word=0)], True))
        bad = ins + [I("obj.StoreField", 3, 2, field="Type.version", imm=-1),
                     dict(elide=cond), I("trace.Return")]
        self.assertIn("writes before it", self.refuse(bad, [dict(word=0)]))
        unproved = args2() + [I("arith.Eq", 0, 1), dict(elide=2), I("trace.Return")]
        self.assertIn("nothing proves", self.refuse(unproved, []))

    def test_removed_guard_on_an_operand_whose_load_is_overwritten(self):
        """The elided guard is the check of the next instruction's template on
        its operands: a load behind an operand is that operand's, which the
        template does not read again (nqueens: a loop's index, read from a
        range iterator that the loop then advances)"""
        ins = args2() + [
            I("obj.LoadField", 0, field="RangeIter.start", imm=-1),             # 2
            I("obj.LoadField", 1, field="List.size", imm=-1),                   # 3
            I("arith.Lt", 2, 3),                                                # 4
            I("trace.Guard", 4, snap=0),                                        # 5
            I("trace.Const", imm=1, rep="i64"),                                 # 6
            I("obj.StoreField", 0, 6, field="RangeIter.start", imm=-1),         # 7
            dict(elide=4),
        ]
        uses_index = ins + [I("arith.Add", 2, 6), I("trace.Return")]        # 8
        self.assertIsNone(capi.trace_verify(uses_index, [dict(word=0)], True))
        other = ins + [I("arith.Add", 6, 6), I("trace.Return")]
        self.assertIn("reads %2 of RangeIter.start, which %7 writes before it",
                      self.refuse(other, [dict(word=0)]))

    def test_borrow_used_after_a_write_to_its_field(self):
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                                   # 0
            I("trace.Const", imm=0, rep="size"),                                # 1
            I("obj.LoadField", 0, 1, field="List.items", own="borrowed",
              keeper=0),                                                        # 2
            I("trace.Const", imm=W, rep="word", own="uncounted"),   # 3
            I("obj.StoreField", 0, 1, 3, field="List.items", own="owned"),      # 4
            I("own.Close", 4, snap=0),                                          # 5
            I("val.Same", 2, 3),                                                # 6
            I("trace.Return"),
        ]
        self.assertIn("is used after", self.refuse(ins, [dict(word=0)]))
        # Before the write it may be used
        ok = ins[:4] + [
            I("val.Same", 2, 3),                                                # 4
            I("obj.StoreField", 0, 1, 3, field="List.items", own="owned"),      # 5
            I("own.Close", 5, snap=0),
            I("trace.Return"),
        ]
        self.assertIsNone(capi.trace_verify(ok, [dict(word=0)], True))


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
              ("DCE", _EMIT | LOAD_CSE | FORWARD | REFCOUNT | DCE), ("sharing", ALL)]


def child(source, mode, sides=False):
    """Run source in a child; the programs that read the thread's last log
    grow no side traces"""
    from test import test_trace_compile
    script = (textwrap.dedent(test_trace_compile.PRELUDE) +
              ("\n" if sides else test_trace_compile.NO_SIDES) + textwrap.dedent(source))
    res = script_helper.assert_python_ok(
        "-c", script, PYTHON_JIT="always", PYTHON_TRACE=mode, __isolated=False)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class DifferentialTests(unittest.TestCase):
    """The loops give the same results and leave the same counts with the
    passes as without them"""

    def run_loops(self, mode):
        rows = {}
        for mask in (0, ALL):
            rows[mask] = child(DIFF_PROGRAM.format(mask=mask, loops=DIFF_LOOPS), mode,
                               sides=True)
        for off, on in zip(rows[0], rows[ALL]):
            with self.subTest(mode=mode, loop=f"{off[0]}({off[1]})"):
                # Per loop: the results and the objects' counts.  The exits
                # follow the guards the passes keep (and, under forced
                # exits, every guard exits), so they are not compared.
                self.assertEqual(on[:4], off[:4])
                # Each loop's objects keep their counts
                self.assertEqual(on[3], [0] * len(on[3]))
        return rows

    def test_same_behaviour_with_and_without_the_passes(self):
        rows = self.run_loops("always")
        # Every loop compiles and runs under both masks: each call leaves
        # its trace at least once
        for mask in (0, ALL):
            for name, argsrc, _, _, exits in rows[mask]:
                with self.subTest(mask=mask, loop=f"{name}({argsrc})"):
                    self.assertGreater(exits, 0)

    def test_same_behaviour_under_forced_exits(self):
        self.run_loops("exits")


def nb_op(name):
    return [n for n, _ in opcode._nb_ops].index(name)


class TestFoldTests(unittest.TestCase):
    """A test row's facts are necessary for true: one that fails folds it to
    false.  Only a row declared `test(...) decides` folds to true when they
    all hold; each kind of row that tests more stays a test"""

    def folded(self, guard, row, *args):
        """Whether row(x, y, ...) folds after a guard of guard(x, y)"""
        ins = [I("trace.Arg", imm=0, rep="word", own="borrowed"),           # 0: x
               I("trace.Arg", imm=1, rep="word", own="borrowed"),           # 1: y
               I(guard, 0, 1),                                              # 2
               I("trace.Guard", 2, snap=0)]                                 # 3
        for a in args:
            if isinstance(a, int):
                continue
            ins.append(I("trace.Const", imm=nb_op(a), rep="i64"))
        operands = [a if isinstance(a, int) else len(ins) - 1 for a in args]
        ins += [I(row, *operands), I("trace.Result", len(ins), imm=0), I("trace.Return")]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        return row not in ops(out)

    def test_a_deciding_row_folds(self):
        self.assertEqual(capi.trace_op("val.ExactInt")[12], 1)
        self.assertTrue(self.folded("val.BothInlineInt", "val.ExactInt", 0))

    @support.subTests("guard", ["val.BothInlineInt", "val.BothInlineFloat"])
    def test_sufficient_sets_that_decide_fold(self, guard):
        # val.FloatOperands is true exactly when one of its sufficient sets
        # holds: two inline ints fail both, two inline floats hold the first
        self.assertTrue(self.folded(guard, "val.FloatOperands", 0, 1))

    @support.subTests("guard,row,args", [
        # FloatOperands(x, y) gives inline numbers: whether y is a float,
        # which each set of FloatOperands(y, x) needs, stays unknown
        ("val.FloatOperands", "val.FloatOperands", (1, 0)),
    ])
    def test_a_row_that_tests_more_stays(self, guard, row, args):
        self.assertFalse(self.folded(guard, row, *args))
        self.assertEqual(capi.trace_op(row)[12], 0)

    def test_an_exact_str_constant(self):
        # A test row whose test facts do not decide it: a failed fact on a
        # constant folds the row to false, while holding facts do not fold it
        # to true.
        for a, folds in ((backend.HARNESS.int_word(1), False),
                         (backend.HARNESS.object_word(["a"]), True)):
            with self.subTest(a=a):
                ins = [I("trace.Const", imm=a,
                         rep="word", own="uncounted"),                       # 0
                       I("trace.Arg", imm=0, rep="word", own="borrowed"),    # 1
                       I("val.FloatOperands", 0, 1),                         # 2
                       I("trace.Result", 2, imm=0), I("trace.Return")]
                out = optimize(ins)
                self.assertIsNone(out["verify_after"], out)
                self.assertEqual("val.FloatOperands" not in ops(out), folds)

    def test_val_from_object_does_not_fold_is_object_on_unknown_ptr(self):
        # val.FromObject(ptr) unboxes inlineable PyLong/PyFloat pointers into
        # inline-tagged PyValues where val.IsObject is False. Having only the
        # generic _PyTRACE_FACT_OBJECT fact on ptr (without a proven exact
        # non-int/non-float type) MUST NOT fold away val.IsObject on the result.
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),          # 0
            I("val.IsObject", 0),                                       # 1
            I("trace.Guard", 1, snap=0),                                # 2
            I("val.AsObject", 0),                                       # 3 (OBJECT fact only)
            I("val.FromObject", 3, own="borrowed", keeper=0),           # 4
            I("val.IsObject", 4),                                       # 5: must NOT fold!
            I("trace.Result", 5, imm=0),                                # 6
            I("trace.Return"),                                          # 7
        ]
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("val.IsObject"), 2, out)

        # Contrast: when ptr is proven exact list (never unboxed to inline
        # int/float), val.IsObject on val.FromObject(ptr) safely folds to True.
        ins_list = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),          # 0
            I("val.IsObject", 0),                                       # 1
            I("trace.Guard", 1, snap=0),                                # 2
            I("val.AsObject", 0),                                       # 3
            I("obj.LoadField", 3, field="Object.type", imm=-1),         # 4
            I("trace.Const", imm=id(list), rep="ptr"),                  # 5
            I("arith.Eq", 4, 5),                                        # 6
            I("trace.Guard", 6, snap=0),                                # 7: exact list
            I("val.FromObject", 3, own="borrowed", keeper=0),           # 8
            I("val.IsObject", 8),                                       # 9: folds to True
            I("trace.Result", 9, imm=0),                                # 10
            I("trace.Return"),                                          # 11
        ]
        out_list = optimize(ins_list, [dict(word=0)])
        self.assertIsNone(out_list["verify_after"], out_list)
        self.assertEqual(ops(out_list).count("val.IsObject"), 1, out_list)


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class EvaluationAdapterTests(unittest.TestCase):
    """Each called row has an evaluation adapter of one signature that calls
    its C function under its prototype (rop_trace_ops.adapter_lines)"""

    @classmethod
    def setUpClass(cls):
        cls.program = rop_check.load(sorted(rop_check.ROP_DIR.rglob("*.rop")))
        assert not cls.program.diagnostics
        cls.entries, cls.calls, _ = rop_trace_ops.table(cls.program)

    @staticmethod
    def args(text, symbol):
        """The arguments of the call of symbol in text"""
        start = text.index(f"{symbol}(") + len(symbol) + 1
        depth, out, cur = 0, [], ""
        for ch in text[start:]:
            if ch == ")" and depth == 0:
                break
            depth += ch in "({"
            depth -= ch in ")}"
            if ch == "," and depth == 0:
                out.append(cur)
                cur = ""
            else:
                cur += ch
        return out + [cur] if cur.strip() else out

    def call_line(self, i, call):
        lines = rop_trace_ops.adapter_lines(call, i, self.program)
        symbol = rop_trace_ops.call_symbol(call)
        return lines, next(line for line in lines if f"{symbol}(" in line)

    def test_every_call_has_an_adapter_that_matches_it(self):
        for i, call in enumerate(self.calls):
            with self.subTest(call=i):
                lines, line = self.call_line(i, call)
                self.assertEqual(lines[1], f"_PyTraceEval_{i}(const uint64_t *args, "
                                           "uint64_t *parts)")
                nparams = len(call.ctypes) + (
                    isinstance(call, rop_trace_ops.RowCall) and call.out is not None)
                symbol = rop_trace_ops.call_symbol(call)
                self.assertEqual(len(self.args(line, symbol)), nparams, line)

    def test_the_table_names_the_c_function_of_each_called_row(self):
        out = io.StringIO()
        rop_trace_ops.write_table(out, self.program, [])
        text = out.getvalue()
        self.assertNotIn("_PyTraceRow_", text)
        for e in self.entries:
            with self.subTest(op=e.name):
                if e.callee is None:
                    continue
                symbol = rop_trace_ops.call_symbol(self.calls[e.callee])
                callee = f"(const void *){symbol}" if (
                    e.lowering is rop_trace_ops.Lowering.CALL) else "NULL"
                self.assertIn(f", {callee}, _PyTraceEval_{e.callee}, ", text)

    def test_each_class_of_operand_converts_from_its_word(self):
        for ctype, struct, want in (
            ("int64_t", False, "(int64_t)args[3]"),
            ("PyObject *", False, "(PyObject *)(uintptr_t)args[3]"),
            ("double", False, "_PyTrace_BitsDouble(args[3])"),
            ("PyValueBorrow", False, "(PyValueBorrow){args[3]}"),
            ("_PyAttrRecipe", True, "*(const _PyAttrRecipe *)(uintptr_t)args[3]"),
        ):
            with self.subTest(ctype=ctype):
                self.assertEqual(rop_trace_ops.operand_c(ctype, 3, struct), want)

    def test_an_out_slot_is_the_last_operand(self):
        slotted = [(i, c) for i, c in enumerate(self.calls)
                   if isinstance(c, rop_trace_ops.RowCall) and c.slot is not None]
        self.assertTrue(slotted)
        for i, call in slotted:
            with self.subTest(call=i):
                lines, line = self.call_line(i, call)
                n = len(call.ctypes)
                symbol = rop_trace_ops.call_symbol(call)
                self.assertEqual(self.args(line, symbol)[-1].strip(),
                                 f"({call.out} *)(uintptr_t)args[{n}]", line)
                self.assertIn(f"    parts[_PyTRACE_PART_SLOT] = args[{n}];", lines)


class FoldRowTests(unittest.TestCase):
    """A pure row on constants folds through its evaluation adapter, which
    passes its double operands in the double registers"""

    def test_a_row_of_doubles_folds(self):
        for op, x, y, want in (("arith.MulDoubles", 1.5, 2.0, 3.0),
                               ("arith.SubDoubles", 1.25, 1.75, -0.5)):
            with self.subTest(op=op):
                out = optimize([I("trace.Const", imm=x, rep="f64"),
                                I("trace.Const", imm=y, rep="f64"),
                                I(op, 0, 1),
                                I("trace.Result", 2, imm=0), I("trace.Return")])
                self.assertIsNone(out["verify_after"], out)
                self.assertEqual(out["stats"]["folds"], 1)
                const = out["instructions"][0]
                self.assertEqual(const["op"], "trace.Const")
                self.assertEqual(backend.f64(const["imm"]), want)


class PartialTestTests(unittest.TestCase):
    """compact_ascii_str tests more than its facts state (an exact str):
    the facts that its operand has do not fold it to true"""

    # x == "]" proves x an exact str; x[0] (GetItem.Ascii) must still test
    # that x is compact ASCII.  Folded by the exact-str fact, the trace read
    # a Latin-1 string's character as an index into the ASCII singletons.
    PROGRAM = """
        def loop(xs):
            n = 0
            for x in xs:
                if x == "]":
                    n += 1
                if x[0] == "\\\\":
                    n += 2
                else:
                    n += 3
            return n
        print(loop(["a"] * 2000 + ["\\xe9", "\\\\", "\\xff"] * 3))
    """

    def test_compact_ascii_is_tested_on_an_exact_str(self):
        for jit, trace in (("on", "on"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", textwrap.dedent(self.PROGRAM), PYTHON_JIT=jit,
                    PYTHON_TRACE=trace, __isolated=False)
                self.assertEqual(res.out.decode().split(), ["6024"])

    def test_regular_expression_parser(self):
        # The case found: re's charset parser, under the test-mode pair
        script_helper.assert_python_ok(
            "-c", "import test.libregrtest.utils", PYTHON_JIT="always",
            PYTHON_TRACE="always", __isolated=False)


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class PassCountTests(unittest.TestCase):
    """What each pass removes from the loops' traces"""

    def test_counts_per_pass(self):
        loops = [loop for loop in DIFF_LOOPS[:6] if loop != ("branching", "1000, 500")]
        rows = child(COUNTS_PROGRAM.format(loops=loops, masks=[m for _, m in PASS_STEPS]),
                     "always")
        by_loop = {}
        for name, mask, counts, opt, why in rows:
            self.assertEqual(why, "", name)
            by_loop.setdefault(name, []).append((mask, counts, opt))
        for name, steps in by_loop.items():
            with self.subTest(loop=name):
                # No pass adds an instruction, a guard, a load or a count
                for (_, a, _), (_, b, _) in zip(steps, steps[1:]):
                    for key in ("instructions", "guards", "loads", "refcounts"):
                        self.assertLessEqual(b[key], a[key], key)
                # Sharing leaves fewer snapshots than guards
                self.assertLess(steps[-1][1]["snapshots"], steps[0][1]["snapshots"])
        if support.verbose:
            print()
            for name, steps in by_loop.items():
                print(name)
                for (label, _), (_, n, opt) in zip(PASS_STEPS, steps):
                    print(f"  {label:10} ins {n['instructions']:3} guards {n['guards']:2} "
                          f"loads {n['loads']:2} refcounts {n['refcounts']:2} "
                          f"snapshots {n['snapshots']:2}  {opt}")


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


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class LongTraceTests(unittest.TestCase):
    """The passes take work linear in the trace's length"""

    def test_long_trace_compiles_in_linear_work(self):
        # 300 and 1200 Unpack.Tuple words, each with ten loads, dups and
        # closes and its snapshots when emitted: the tuple's items are
        # visible, so CSE and pair cancellation leave little of them.
        # Emission and each pass do the work that the framework counts
        # (InternalDocs/trace_passes.md): about 4x for 4x the words, 5x if
        # n log n; a scan to the trace's end per dup made it 16x.
        sizes = (300, 1200)
        rows = [child(LONG_PROGRAM.format(words=words), "always") for words in sizes]
        for words, (result, why, _, work) in zip(sizes, rows):
            with self.subTest(words=words):
                self.assertEqual(result, (0, 9))
                self.assertEqual(why, "")
                self.assertGreater(work["emit"], 20 * words)
        (*_, short), (*_, long) = rows
        self.assertGreater(short["emit"], 0)
        for name, work in short.items():
            if work == 0:
                continue
            with self.subTest(name=name):
                self.assertLessEqual(long[name], 6 * work, (work, long[name]))


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class Stage3CleanupTests(unittest.TestCase):
    """Regressions for C10 trace refusal fixes and fast native call gathering"""

    def test_inlined_materialize_kwargs_pending(self):
        # An inlined Call.Plan callee with **kwargs executes
        # MaterializeKwargs.Pending, writing the untouched bound **kwargs slot.
        program = textwrap.dedent("""
            import _testinternalcapi as t

            def f(x, **kw):
                return kw.get("a", x)

            def loop_empty(n):
                s = 0
                for i in range(n):
                    s += f(i)
                return s

            def loop_nonempty(n):
                s = 0
                for i in range(n):
                    s += f(i, a=i + 1)
                return s

            r1 = loop_empty(5000)
            c1 = t.trace_compile_last()
            r2 = loop_nonempty(5000)
            c2 = t.trace_compile_last()
            print(repr((r1, c1["why"], [f[0] for f in c1.get("lframes", [])],
                        r2, c2["why"], [f[0] for f in c2.get("lframes", [])])))
        """)
        res = script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="always", PYTHON_TRACE="on",
            __isolated=False)
        r1, why1, lf1, r2, why2, lf2 = ast.literal_eval(
            res.out.decode().splitlines()[-1])
        self.assertEqual(r1, sum(range(5000)))
        self.assertEqual(why1, "")
        self.assertEqual(lf1, ["loop_empty", "f"])
        self.assertEqual(r2, sum(i + 1 for i in range(5000)))
        self.assertEqual(why2, "")
        self.assertEqual(lf2, ["loop_nonempty", "f"])

    def test_inlined_bound_param_overwrite_and_delete(self):
        # Overwriting (HOME_OLD) and deleting (EVICT) bound parameter slots in
        # an inlined Call.Plan callee preserves reference counts cleanly.
        program = textwrap.dedent("""
            import sys
            import _testinternalcapi as t

            class Box:
                def __init__(self, v):
                    self.v = v

            def g(x, y=None):
                res = x.v + (0 if y is None else y.v)
                x = Box(res)
                del y
                return x.v

            def loop(n, a, b):
                s = 0
                for i in range(n):
                    s += g(a, b)
                return s

            a, b = Box(3), Box(4)
            rc_a = sys.getrefcount(a)
            rc_b = sys.getrefcount(b)
            r = loop(5000, a, b)
            c = t.trace_compile_last()
            print(repr((r, c["why"], [f[0] for f in c.get("lframes", [])],
                        sys.getrefcount(a) - rc_a, sys.getrefcount(b) - rc_b)))
        """)
        res = script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="always", PYTHON_TRACE="on",
            __isolated=False)
        r, why, lf, da, db = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertEqual(r, 5000 * 7)
        self.assertEqual(why, "")
        self.assertEqual(lf, ["loop", "g", "Box.__init__"])
        self.assertEqual((da, db), (0, 0))

    def test_binary_int_rest_arm_rejects_unadmitted_ops(self):
        # Inline-int true divide and power must not select Binary.Int's rest
        # arm only to refuse on arith.IntAdmits' miss edge.
        program = textwrap.dedent("""
            import _testinternalcapi as t

            def div_loop(n):
                s = 0.0
                for i in range(1, n):
                    s += i / 2
                return s

            def pow_loop(n):
                s = 0
                for i in range(n):
                    s += (i & 3) ** 2
                return s

            r1 = div_loop(5000)
            c1 = t.trace_compile_last()
            r2 = pow_loop(5000)
            c2 = t.trace_compile_last()
            print(repr((r1, c1["why"], r2, c2["why"])))
        """)
        res = script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="always", PYTHON_TRACE="on",
            __isolated=False)
        r1, why1, r2, why2 = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertEqual(r1, sum(i / 2 for i in range(1, 5000)))
        self.assertEqual(why1, "")
        self.assertEqual(r2, sum((i & 3) ** 2 for i in range(5000)))
        self.assertEqual(why2, "")

    def test_native_call_fast_gather_arities(self):
        # Exercise native builtin, class, and descriptor calls across arities
        # 0, 1, 2, 3, 4, and >4 (METH_NOARGS, METH_O, METH_FASTCALL, METH_VALUE).
        program = textwrap.dedent("""
            def exercise(n):
                d = {"k": 7}
                s = "AbCdAb"
                acc = 0
                for i in range(n):
                    # Builtins: 0, 1, 2, 3, 5 args
                    acc += len(s) + abs(-i) + pow(2, 3, 5) + max(1, 2, 3, 4, 5)
                    # Classes: 0, 1, 2, 3 args
                    acc += int() + int(i) + len(range(1, 5, 2)) + (slice(1, 4, 1).stop)
                    # Descriptors: 0-arg (n==1), 1-arg (n==2), 2-arg (n==3), 3-arg (n==4)
                    acc += len(s.lower()) + d.get("k") + d.get("missing", 2)
                    acc += len(s.replace("A", "x", 1))
                    lst = [i]
                    lst.append(i + 1)
                    acc += lst.pop()
                return acc

            print(exercise(2000))
        """)
        expected = sum(
            6 + i + 3 + 5 + 0 + i + 2 + 4 + 6 + 7 + 2 + 6 + (i + 1)
            for i in range(2000)
        )
        for jit, trace in (("off", "off"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                res = script_helper.assert_python_ok(
                    "-c", program, PYTHON_JIT=jit, PYTHON_TRACE=trace,
                    __isolated=False)
                self.assertEqual(int(res.out.decode().strip()), expected)

    def test_uncounted_borrow_survives_residual_call_json_dumps(self):
        # An uncounted borrowed load (e.g. None from InlineValues.values proven
        # ExactNone before a residual call) stays valid across the call and lets
        # json.dumps compile end-to-end with default passes enabled.
        program = textwrap.dedent("""
            import json, _testinternalcapi
            def run():
                data = [{"a": i, "b": [1, 2, 3]} for i in range(5)]
                out = None
                for _ in range(2000):
                    out = json.dumps(data)
                return out
            res = run()
            assert res.startswith('[{"a": 0'), res
            s = _testinternalcapi.trace_summary()
            assert s["roots_compiled"] >= 1, s
            assert s["aborts"].get("refused", 0) == 0, s
        """)
        script_helper.assert_python_ok(
            "-c", program, PYTHON_JIT="on", PYTHON_TRACE="on", __isolated=False)

    def test_unicode_ascii_char_return_facts_elide_dup_and_type_guard(self):
        # obj.UnicodeAsciiChar returns PyValue_NULL or an immortal exact
        # PyUnicode singleton: once guarded Present, own.Dup, val.IsObject,
        # and the PyUnicode_Type check all vanish.
        str_type = id(str)
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),          # 0: s
            I("trace.Arg", imm=1, rep="word", own="uncounted"),         # 1: idx
            I("obj.UnicodeAsciiChar", 0, 1, own="borrowed"),            # 2
            I("val.Present", 2),                                        # 3
            I("trace.Guard", 3, snap=0),                                # 4
            I("own.Dup", 2, own="owned"),                               # 5
            I("val.IsObject", 5),                                       # 6
            I("trace.Guard", 6, snap=1),                                # 7
            I("val.AsObject", 5),                                       # 8
            I("obj.LoadField", 8, field="Object.type", imm=-1),         # 9
            I("trace.Const", imm=str_type, rep="ptr"),                  # 10
            I("arith.Eq", 9, 10),                                       # 11
            I("trace.Guard", 11, snap=1),                               # 12
            I("own.Close", 5, snap=2),                                  # 13
            I("trace.Return"),                                          # 14
        ]
        snaps = [dict(word=0), dict(word=1, releases=[5]), dict(word=2)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        res_ops = ops(out)
        self.assertNotIn("own.Dup", res_ops)
        self.assertNotIn("own.Close", res_ops)
        self.assertNotIn("val.IsObject", res_ops)
        self.assertNotIn("obj.LoadField", res_ops)
        self.assertEqual(res_ops.count("trace.Guard"), 1)

    def test_ascii_char_and_str1_extern_return_facts(self):
        str_type = id(str)
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                           # 0
            I("trace.Arg", imm=1, rep="size"),                          # 1
            I("obj.AsciiCharAt", 0, 1, own="borrowed"),                 # 2
            I("own.Dup", 2, own="owned"),                               # 3
            I("val.IsObject", 3),                                       # 4
            I("trace.Guard", 4, snap=0),                                # 5
            I("val.AsObject", 3),                                       # 6
            I("obj.LoadField", 6, field="Object.type", imm=-1),         # 7
            I("trace.Const", imm=str_type, rep="ptr"),                  # 8
            I("arith.Eq", 7, 8),                                        # 9
            I("trace.Guard", 9, snap=0),                                # 10
            I("own.Close", 3, snap=1),                                  # 11
            I("trace.Return"),                                          # 12
        ]
        snaps = [dict(word=0, releases=[3]), dict(word=1)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        res_ops = ops(out)
        self.assertNotIn("own.Dup", res_ops)
        self.assertNotIn("own.Close", res_ops)
        self.assertNotIn("val.IsObject", res_ops)
        self.assertNotIn("trace.Guard", res_ops)

    def test_readonly_dup_close_on_const_keeper_cancels(self):
        # A read-only own.Dup + own.Close on a value borrowed through a
        # trace.Const pointer cancels when nothing between them can release
        # objects, and stays intact when an unrelated release intervenes.
        clean = [
            I("trace.Const", imm=0x1000, rep="ptr"),                    # 0
            I("obj.LoadField", 0, field="Function.globals"),            # 1
            I("obj.LoadField", 1, field="Dict.keys"),                   # 2
            I("obj.LoadField", 2, field="UnicodeEntry.value",
              own="borrowed", keeper=2),                                # 3
            I("own.Dup", 3, own="owned"),                               # 4
            I("val.IsObject", 4),                                       # 5
            I("trace.Guard", 5, snap=0),                                # 6
            I("own.Close", 4, snap=1),                                  # 7
            I("trace.Return"),                                          # 8
        ]
        out = optimize(clean, [dict(word=0, releases=[4]), dict(word=1)])
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertNotIn("own.Dup", ops(out))
        self.assertNotIn("own.Close", ops(out))

        # With an intervening release (own.Close of an owned arg), a borrowed
        # trace.Const keeper cannot be assumed alive across the release.
        intervening = [
            I("trace.Arg", imm=0, rep="word", own="owned"),             # 0
            I("trace.Const", imm=0x1000, rep="ptr"),                    # 1
            I("obj.LoadField", 1, field="Function.globals"),            # 2
            I("obj.LoadField", 2, field="Dict.keys"),                   # 3
            I("obj.LoadField", 3, field="UnicodeEntry.value",
              own="borrowed", keeper=3),                                # 4
            I("own.Dup", 4, own="owned"),                               # 5
            I("own.Close", 0, snap=0),                                  # 6
            I("val.IsObject", 5),                                       # 7
            I("trace.Guard", 7, snap=1),                                # 8
            I("own.Close", 5, snap=2),                                  # 9
            I("trace.Return"),                                          # 10
        ]
        snaps = [dict(word=0, releases=[5]), dict(word=1, releases=[5]), dict(word=2)]
        out2 = optimize(intervening, snaps)
        self.assertIsNone(out2["verify_before"], out2)
        self.assertIsNone(out2["verify_after"], out2)
        self.assertIn("own.Dup", ops(out2))

    def test_init_scalar_field_cse_across_python_call(self):
        # Immutable scalar `init` fields (e.g. CFunction.ml, MethodDef.flags)
        # survive wholesale runs_python calls for Load CSE.
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                           # 0: cfunc
            I("trace.Const", imm=W, rep="word", own="uncounted"),       # 1: int arg
            I("obj.LoadField", 0, field="CFunction.ml"),                # 2
            I("obj.LoadField", 2, field="MethodDef.flags"),             # 3
            I("trace.Flush", imm=0, snap=0),                            # 4
            I("call.Str1", 1, imm=0, snap=0, own="owned"),              # 5
            I("obj.LoadField", 0, field="CFunction.ml"),                # 6
            I("obj.LoadField", 6, field="MethodDef.flags"),             # 7
            I("arith.Add", 3, 7),                                       # 8
            I("trace.Result", 8, imm=0),                                # 9
            I("own.Close", 5, snap=1),                                  # 10
            I("trace.Return"),                                          # 11
        ]
        snaps = [dict(word=0), dict(word=1)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_before"], out)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(ops(out).count("obj.LoadField"), 2)


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class LoopReentryTests(unittest.TestCase):
    """Peeled root loop_reentry: side traces jump directly to trace.Loop when
    disjoint from peel_deps/peel_slot_reads, and fall back to root->entry when
    a peel dependency is mutated or a phi type guard fails."""

    def run_reentry(self, source, mode="on"):
        cfg = "t.trace_configure(4, 2)\n" if mode != "off" else ""
        script = textwrap.dedent("""
            import sys
            import _testinternalcapi as t
        """) + cfg + textwrap.dedent(source)
        res = script_helper.assert_python_ok(
            "-c", script, PYTHON_JIT="always", PYTHON_TRACE=mode, __isolated=False)
        return ast.literal_eval(res.out.decode().splitlines()[-1])

    def test_loop_reentry_50_50_branches_and_refcounts(self):
        src = """
            def f(xs, objs):
                total = 0
                ftot = 0.0
                last = objs[0]
                n = len(objs)
                for i, x in enumerate(xs):
                    if x & 1:
                        total += x
                        ftot += 0.5
                    else:
                        total += x * 3
                        ftot += 1.25
                        last = objs[i % n]
                return total, ftot, last

            xs = list(range(200))
            objs = [object() for _ in range(5)]
            before = [sys.getrefcount(o) for o in objs]
            out = [f(xs, objs) for _ in range(6)]
            res = [(a, b, objs.index(c)) for a, b, c in out]
            del out
            after = [sys.getrefcount(o) for o in objs]
            linked = t.trace_side_stats()["exits_linked"]
            print((res, [a - b for a, b in zip(after, before)], linked))
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                got = self.run_reentry(src, mode=mode)
                self.assertEqual(got[0], expected[0])
                self.assertEqual(got[1], [0] * 5)
                if mode != "exits":
                    self.assertGreater(got[2], 100)

    def test_loop_reentry_peel_dep_mutation_fallback(self):
        src = """
            SCALE = 2

            class Box:
                def __init__(self, v):
                    self.v = v

            def mutate_all(n, box, data):
                global SCALE
                limit = 10
                acc = 0
                for i in range(n):
                    # Hoisted peel deps: global SCALE, attribute box.v,
                    # invariant local limit, and len(data).
                    step = SCALE + box.v + limit + len(data)
                    if i % 17 == 16:
                        SCALE += 1
                        box.v += 2
                        limit += 1
                        data.append(i)
                        acc += step + 1000
                    else:
                        acc += step
                return acc

            def run_once():
                global SCALE
                SCALE = 2
                return mutate_all(120, Box(3), [0, 1])

            out = [run_once() for _ in range(5)]
            print(out)
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_reentry(src, mode=mode), expected)

    def test_loop_reentry_phi_type_change_fallback(self):
        src = """
            def type_flip(n, sentinel):
                acc = 0
                tag = sentinel
                for i in range(n):
                    if i == n - 10:
                        acc = float(acc) + 0.5
                        tag = 42
                    elif i & 1:
                        acc = acc + 2
                    else:
                        acc = acc + 1
                return acc, tag

            sentinel = object()
            rc0 = sys.getrefcount(sentinel)
            out = [type_flip(80, sentinel) for _ in range(5)]
            rc1 = sys.getrefcount(sentinel)
            print((out, rc1 - rc0))
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                got = self.run_reentry(src, mode=mode)
                self.assertEqual(got[0], expected[0])
                self.assertEqual(got[1], 0)

    def test_loop_reentry_nested_side_writes_propagation(self):
        src = """
            def nested(n):
                factor = 1
                acc = 0
                for i in range(n):
                    if i % 4 == 0:
                        acc += i * factor
                    else:
                        # Depth-1 side writes invariant local `factor`;
                        # depth-2 nested side branches on i % 3 without writing `factor`.
                        factor = 2 if (i % 8 == 1) else factor
                        if i % 3 == 0:
                            acc += i * factor + 7
                        else:
                            acc += i * factor + 3
                return acc

            print([nested(120) for _ in range(5)])
        """
        expected = self.run_reentry(src, mode="off")
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_reentry(src, mode=mode), expected)


@unittest.skipUnless(sys._jit.is_available(), "the JIT is not available")
class InlineStringOpsTests(unittest.TestCase):
    """Inline trace lowerings for obj.UnicodeAsciiChar and obj.EqualStrings."""

    def _run_modes(self, src):
        base = script_helper.assert_python_ok(
            "-c", textwrap.dedent(src),
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        ).out.decode().strip()
        for mode in ("on", "always", "exits"):
            with self.subTest(mode=mode):
                got = script_helper.assert_python_ok(
                    "-c", textwrap.dedent(src),
                    PYTHON_JIT="on", PYTHON_TRACE=mode, __isolated=False,
                ).out.decode().strip()
                self.assertEqual(got, base)

    def test_unicode_ascii_char_all_kinds(self):
        src = """
            def scan(s):
                hits = 0
                non_ascii = 0
                n = len(s)
                i = 0
                while i < n:
                    ch = s[i]
                    if ch == "a" or ch == "\\n":
                        hits += 1
                    elif ord(ch) >= 128:
                        non_ascii += 1
                    i += 1
                return hits, non_ascii

            samples = [
                "ab\\ncd" * 40,                   # compact ASCII
                ("ab\\n\\xe9\\xff" * 40),          # compact Latin-1
                ("ab\\n\\u03b1\\u2603" * 40),      # compact UCS-2
                ("ab\\n\\U0001f600z" * 40),       # compact UCS-4
            ]
            out = [scan(s) for s in samples]
            # Warm on ASCII then mix all kinds through the same loop.
            for _ in range(4):
                out.extend(scan(s) for s in samples)
            print(out)
        """
        self._run_modes(src)

    def test_equal_strings_inline_lengths_and_kinds(self):
        src = """
            def compare_all(pairs):
                eq_cnt = 0
                ne_cnt = 0
                for a, b in pairs:
                    if a == b:
                        eq_cnt += 1
                    if a != b:
                        ne_cnt += 1
                return eq_cnt, ne_cnt

            # Construct non-identical string objects across all length buckets
            # (0, 1, 2..7, 8, >8) and kinds (ASCII, Latin-1, UCS-2, UCS-4),
            # including pre-hashed and unhashed strings.
            def fresh(s):
                return "".join(list(s))

            p = [
                ("", fresh("")),
                ("x", fresh("x")),
                ("x", "y"),
                ("true", fresh("true")),
                ("true", "trux"),
                ("abcdefgh", fresh("abcdefgh")),
                ("abcdefgh", "abcdefgx"),
                ("0123456789abcdef", fresh("0123456789abcdef")),
                ("0123456789abcdef", "0123456789abcdez"),
                ("0123456789abcdef", "01234567X9abcdef"),
                ("caf\\xe9", fresh("caf\\xe9")),
                ("caf\\xe9", "caf\\xe8"),
                ("hi\\u2603!", fresh("hi\\u2603!")),
                ("hi\\U0001f600!", fresh("hi\\U0001f600!")),
                ("hi\\U0001f600!", "hi\\U0001f601!"),
            ]
            # Populate cached hashes on half the pairs.
            for a, b in p[::2]:
                hash(a); hash(b)
            pairs = p * 25
            print(compare_all(pairs))
        """
        self._run_modes(src)


if __name__ == "__main__":
    unittest.main()


WITH_ASSERTIONS = ("--with-assertions" in (sysconfig.get_config_var("CONFIG_ARGS") or "")
                   or hasattr(sys, "gettotalrefcount"))


class ViewTests(unittest.TestCase):
    """An instruction read through the view of its op gives its named operands
    and immediate (pycore_jit_views.h)"""

    TRACE = args2() + [
        I("trace.Const", imm=5, rep="i64"),                 # 2
        I("arith.AddChecked", 2, 2, imm=0, snap=0),         # 3
        I("obj.LoadField", 0, field="List.size"),           # 4
        I("obj.LoadField", 0, 2, field="Frame.slots"),      # 5
        I("obj.StoreField", 0, 4, field="List.size"),       # 6
    ]

    def test_views_name_operands_and_immediates(self):
        self.assertEqual(capi.trace_view(self.TRACE, 2, "trace.Const"), {"value": 5})
        self.assertEqual(capi.trace_view(self.TRACE, 3, "arith.AddChecked"),
                         {"a": 2, "b": 2, "ncase": 0})
        load = capi.trace_view(self.TRACE, 4, "obj.LoadField")
        self.assertEqual((load["obj"], load["index"], load["field"]), (0, -1, "List.size"))
        indexed = capi.trace_view(self.TRACE, 5, "obj.LoadField")
        self.assertEqual((indexed["obj"], indexed["index"]), (0, 2))
        store = capi.trace_view(self.TRACE, 6, "obj.StoreField")
        self.assertEqual((store["obj"], store["index"], store["value"]), (0, -1, 4))

    @unittest.skipUnless(WITH_ASSERTIONS, "the view's check is an assert")
    def test_view_of_the_wrong_op_fails_the_assert(self):
        code = textwrap.dedent("""
            import _testinternalcapi as capi
            from test.test_trace_backend import I
            ins = [I("trace.Arg", imm=0, rep="ptr"), I("trace.Const", imm=1, rep="i64")]
            capi.trace_view(ins, 1, "arith.AddChecked")
        """)
        rc, out, err = script_helper.assert_python_failure("-c", code)
        self.assertIn(b"ins->op == op", err)
