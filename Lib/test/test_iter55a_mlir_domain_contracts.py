"""Tests for Track 55A: MLIR-lite .rop/IR domain, call-home transfer,
rewrite-soundness, and static observer contracts.
"""

import gc
import re
import unittest
from pathlib import Path

from test import test_tools
from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
HAS_JIT = (
    hasattr(capi, "jit_memory_info")
    and capi.jit_memory_info() is not None
)
HAS_TRACE = HAS_JIT and hasattr(capi, "trace_verify") and hasattr(capi, "trace_optimize")

ROOT = Path(test_tools.basepath)
GEN_OPS_CH = ROOT / "Python" / "jit" / "generated" / "generated_jit_ops.c.h"
TRACE_PASS_H = ROOT / "Python" / "jit" / "trace" / "api" / "jit_trace_pass.h"


def I(op, *args, **kw):
    return dict(op=op, args=args, **kw)


def _load_rop_modules():
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
        import rop_jit_ops
        import rop_rules
        import rop_syntax
        import rop_verify
    return rop_check, rop_jit_ops, rop_rules, rop_syntax, rop_verify


def _load_rop_program(overrides=None):
    rop_check, _, _, rop_syntax, rop_verify = _load_rop_modules()
    overrides = overrides or {}
    files = []
    for p in rop_check.source_files():
        text = p.read_text()
        if p.name in overrides:
            text = overrides[p.name](text)
        files.append(rop_syntax.parse(text, str(p)))
    prog = rop_check.load_files(files)
    if not overrides:
        prog = rop_verify.verified(prog)
    return prog


class TestRopStaticGates(unittest.TestCase):
    """Build-time static rejection of bad .rop call_homes, engine rules, and observer arms."""

    @classmethod
    def setUpClass(cls):
        cls.rchk, cls.rjo, cls.rrules, cls.rsyn, cls.rver = _load_rop_modules()
        cls.program = _load_rop_program()
        cls.entries, cls.calls, cls.refused = cls.rjo.table(cls.program)

    def test_call_homes_gate_rejects_missing_protocol_and_missing_requires(self):
        def drop_call_homes(text):
            new = re.sub(
                r"(extern call\.Native\([^\n]+\n(?:  [^\n]+\n)*?)  call_homes\(borrow\)\n",
                r"\1",
                text,
                count=1,
            )
            self.assertNotEqual(new, text)
            return new

        prog1 = _load_rop_program({"calls.rop": drop_call_homes})
        msgs1 = [str(d) for d in prog1.diagnostics]
        self.assertTrue(
            any("call_homes" in m for m in msgs1),
            msgs1,
        )

        def drop_requires(text):
            new = re.sub(
                r"(extern call\.Native\([^\n]+\n(?:  [^\n]+\n)*?)  requires\(call\.NativeTarget\(fn\)\)\n",
                r"\1",
                text,
                count=1,
            )
            self.assertNotEqual(new, text)
            return new

        prog2 = _load_rop_program({"calls.rop": drop_requires})
        msgs2 = [str(d) for d in prog2.diagnostics]
        self.assertTrue(
            any("requires" in m for m in msgs2),
            msgs2,
        )

    def test_engine_rules_gate_rejects_unsound_mandatory_and_effectful_rules(self):
        # 1. Mandatory rule dropping a release/write branch without witness(...) must fail.
        def drop_witness(text):
            new = text.replace(
                "rule no_pair_recycling in mandatory on obj.PairIdle witness(enumerate_uncounted_pair)",
                "rule no_pair_recycling in mandatory on obj.PairIdle",
                1,
            )
            self.assertNotEqual(new, text)
            return new

        prog1 = _load_rop_program({"rules.rop": drop_witness})
        diags1 = [str(d) for d in self.rrules.check(prog1)]
        self.assertTrue(
            any("no_pair_recycling" in m and "witness" in m for m in diags1),
            diags1,
        )

        # 2. operands_only on a rule with a memory-reading witness must fail.
        def add_operands_only(text):
            new = text.replace(
                "rule no_pair_recycling in mandatory on obj.PairIdle witness(enumerate_uncounted_pair)",
                "rule no_pair_recycling in mandatory on obj.PairIdle operands_only witness(enumerate_uncounted_pair)",
                1,
            )
            self.assertNotEqual(new, text)
            return new

        prog2 = _load_rop_program({"rules.rop": add_operands_only})
        diags2 = [str(d) for d in self.rrules.check(prog2)]
        self.assertTrue(
            any("no_pair_recycling" in m and "operands_only" in m for m in diags2),
            diags2,
        )

        # 3. Constant-folding rule targeting a non-pure/effectful op must fail.
        def bad_const_fold(text):
            extra = (
                "\nrule bad_const_pair in mandatory on obj.PairIdle false c _PyTraceRule_NoPairRecycling;\n"
                "rule bad_fold_native in fold on call.Native c _PyTraceRule_FoldConst;\n"
            )
            return text + extra

        prog3 = _load_rop_program({"rules.rop": bad_const_fold})
        diags3 = [str(d) for d in self.rrules.check(prog3)]
        self.assertTrue(
            any("bad_const_pair" in m and ("pure" in m or "effect" in m) for m in diags3),
            diags3,
        )
        self.assertTrue(
            any("bad_fold_native" in m and ("pure" in m or "effect" in m) for m in diags3),
            diags3,
        )

    def test_observer_gate_rejects_event_after_retire_and_post_yield_take(self):
        # Rule O1: ForIter arm retiring spent pair before ForIterLateExit must fail.
        def swap_foriter_retire(text):
            target = (
                "^Exhausted(%ev: O):\n"
                "  frame.ForIterLateExit %thread, %frame, %site, %a0, %ev ->\n"
                "      ok ^Exit,\n"
                "      cold moved ^ExitMoved,\n"
                "      cold err ^ExitEventFailed\n"
                "^Exit:\n"
                "  frame.Publish {} retire [spent pair] at py.ForIter.Exhausted\n"
            )
            replacement = (
                "^Exhausted(%ev: O):\n"
                "  frame.Publish {} retire [spent pair] at py.ForIter.Exhausted\n"
                "  frame.ForIterLateExit %thread, %frame, %site, %a0, %ev ->\n"
                "      ok ^Exit,\n"
                "      cold moved ^ExitMoved,\n"
                "      cold err ^ExitEventFailed\n"
                "^Exit:\n"
            )
            self.assertIn(target, text)
            return text.replace(target, replacement, 1)

        prog_o1 = _load_rop_program({"iteration.rop": swap_foriter_retire})
        msgs_o1 = [str(d) for d in prog_o1.diagnostics]
        self.assertTrue(
            any("retire" in m or "event" in m or "O1" in m for m in msgs_o1),
            msgs_o1,
        )

        # Rule O2: Yield arm doing own.Take value after frame.YieldEvent must fail.
        def inject_post_yield_take(text):
            target = (
                "^Go(%v: O):\n"
                "  frame.MarkDeparture : Unit\n"
                "  frame.Publish {} retire [spent value] at py.Yield.Retire\n"
            )
            replacement = (
                "^Go(%v: O):\n"
                "  %bad_re_read = own.Take value : O\n"
                "  frame.MarkDeparture : Unit\n"
                "  frame.Publish {} retire [spent value] at py.Yield.Retire\n"
            )
            self.assertIn(target, text)
            return text.replace(target, replacement, 1)

        prog_o2 = _load_rop_program({"suspend.rop": inject_post_yield_take})
        msgs_o2 = [str(d) for d in prog_o2.diagnostics]
        self.assertTrue(
            any("YieldEvent" in m or "O2" in m for m in msgs_o2),
            msgs_o2,
        )

        # Rule O3: non-observed ForIter arm with Frame-taking runs_python step
        # omitting frame.ForIterLateExit before retiring pair must fail.
        def drop_late_exit(text):
            target = (
                "^Exhausted(%ev: O):\n"
                "  frame.ForIterLateExit %thread, %frame, %site, %a0, %ev ->\n"
                "      ok ^Exit,\n"
                "      cold moved ^ExitMoved,\n"
                "      cold err ^ExitEventFailed\n"
                "^Exit:\n"
                "  frame.Publish {} retire [spent pair] at py.ForIter.Exhausted\n"
            )
            replacement = (
                "^Exhausted(%ev: O):\n"
                "  own.Close %ev\n"
                "  frame.Publish {} retire [spent pair] at py.ForIter.Exhausted\n"
            )
            self.assertIn(target, text)
            return text.replace(target, replacement, 1)

        prog_o3 = _load_rop_program({"iteration.rop": drop_late_exit})
        msgs_o3 = [str(d) for d in prog_o3.diagnostics]
        self.assertTrue(
            any("ForIterLateExit" in m or "O3" in m for m in msgs_o3),
            msgs_o3,
        )


class TestOpSchemaCallHomesAndMaybeArgs(unittest.TestCase):
    """Verify call_homes protocol coverage, maybe_args metadata, and removal of manual lists."""

    @classmethod
    def setUpClass(cls):
        _, cls.rjo, _, _, _ = _load_rop_modules()
        cls.program = _load_rop_program()
        cls.entries, cls.calls, cls.refused = cls.rjo.table(cls.program)
        cls.by_name = {e.name: e for e in cls.entries}

    def test_maybe_args_and_present_requires_metadata(self):
        # val.Present accepts Maybe<B> (bit 0 set); val.IsObject / val.IsUncounted require Present.
        self.assertEqual(self.by_name["val.Present"].maybe_args, 0x1)
        for opname in ("val.IsObject", "val.IsUncounted"):
            e = self.by_name[opname]
            with self.subTest(op=opname):
                self.assertEqual(e.maybe_args, 0)
                req_facts = [fact for fact, _, _ in e.requires]
                self.assertIn(self.rjo.Fact.PRESENT, req_facts)

    def test_call_homes_protocol_coverage_and_no_manual_trace_lists(self):
        CH = self.rjo.CallHomes
        expected = {
            "call.Native": CH.BORROW,
            "call.NativeEx": CH.BORROW,
            "call.NativeExDirect": CH.BORROW_RETIRE_ERROR,
            "call.ResidualPython": CH.TRANSFER,
            "call.ResidualPythonEx": CH.TRANSFER,
            "call.ResidualInit": CH.TRANSFER_INIT,
            "call.PushInit": CH.PUSH_INIT,
            "call.PushPython": CH.TRANSFER,
            "call.PushPlan": CH.TRANSFER,
            "call.NewGenerator": CH.TRANSFER,
            "call.PlanGenerator": CH.TRANSFER,
            "call.BuiltinO": CH.BORROW,
            "call.BuiltinValues": CH.BORROW,
            "call.ClassValues": CH.BORROW,
            "call.DescriptorValues": CH.BORROW,
        }
        ch_text = GEN_OPS_CH.read_text()
        for name, want in expected.items():
            e = self.by_name[name]
            with self.subTest(op=name):
                self.assertIs(e.call_homes, want)
                oid = self.rjo.op_id(name)
                m = re.search(rf"\[{oid}\] = \{{[^\n]+", ch_text)
                self.assertIsNotNone(m, oid)
                self.assertIn(f"JIT_HOMES_{want.name}", m.group(0))

        # Witnessed NativeTarget requirement on call.Native & call.NativeExDirect.
        for name in ("call.Native", "call.NativeExDirect"):
            e = self.by_name[name]
            self.assertGreaterEqual(len(e.witnessed), 1, name)

        # Manual residual-call opcode lists must be deleted from jit_trace_pass.h.
        pass_h = TRACE_PASS_H.read_text()
        self.assertNotIn("_PyTracePass_IsResidualPythonCall", pass_h)
        self.assertNotIn("_PyTracePass_TransfersCallArgs", pass_h)


@unittest.skipUnless(HAS_TRACE, "tracing JIT verifier not available")
class TestPresentVerifierAndCheckedFold(unittest.TestCase):
    """Verify debug IR verifier rule P1 and domain-checked constant folding."""

    def _verify(self, ins, snaps=(), kernel=True):
        return capi.trace_verify(ins, list(snaps), kernel)

    def test_p1a_rejects_null_word_on_non_maybe_ops(self):
        for op in ("val.IsObject", "val.AsObject", "val.IsUncounted"):
            ins = [
                I("core.Const", imm=0, rep="word", own="uncounted"),
                I(op, 0),
                I("trace.Return"),
            ]
            with self.subTest(op=op):
                msg = self._verify(ins, kernel=True)
                self.assertIsNotNone(msg)
                self.assertIn("NULL", msg)

    def test_p1b_rejects_present_guard_after_object_test(self):
        snaps = [dict(word=0)]
        ins = [
            I("core.Frame"),
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),
            I("val.IsObject", 1),
            I("val.Present", 1),
            I("core.Guard", 3, snap=0),
            I("trace.Exit", snap=0),
        ]
        msg = self._verify(ins, snaps=snaps, kernel=False)
        self.assertIsNotNone(msg)
        self.assertIn("val.Present", msg)

    def test_p1c_requires_dominating_present_in_trace_and_accepts_canonical_forms(self):
        snaps = [dict(word=0)]
        for op in ("val.IsObject", "val.IsUncounted"):
            bad = [
                I("core.Frame"),
                I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),
                I(op, 1),
                I("trace.Exit", snap=0),
            ]
            with self.subTest(bad_op=op):
                msg = self._verify(bad, snaps=snaps, kernel=False)
                self.assertIsNotNone(msg)

        # Canonical guarded Present + IsObject must pass.
        good_guard = [
            I("core.Frame"),
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),
            I("val.Present", 1),
            I("core.Guard", 2, snap=0),
            I("val.IsObject", 1),
            I("trace.Exit", snap=0),
        ]
        self.assertIsNone(self._verify(good_guard, snaps=snaps, kernel=False))

        # Canonical branchless IsNullOrUncounted normalization must pass.
        good_norm = [
            I("core.Frame"),
            I("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),
            I("val.Present", 1),
            I("core.Const", imm=0, rep="bool"),
            I("arith.Eq", 2, 3),
            I("arith.Or", 1, 4, rep="word"),
            I("val.IsUncounted", 5),
            I("trace.Exit", snap=0),
        ]
        self.assertIsNone(self._verify(good_norm, snaps=snaps, kernel=False))

    def test_checked_fold_const_rejects_out_of_domain_constants(self):
        # val.ScaleInt on an out-of-range int64 (> 51-bit signed int) must NOT
        # fold to a silently wrapped value.
        huge = 1 << 60
        ins = [
            I("core.Const", imm=huge, rep="i64"),
            I("val.ScaleInt", 0),
            I("trace.Result", 1, imm=0),
            I("trace.Return"),
        ]
        self.assertIsNone(self._verify(ins, kernel=True))
        out = capi.trace_optimize(ins, [], capi.TRACE_PASS_ALL, True)
        self.assertIsNone(out["verify_after"], out)
        ops = [d["op"] for d in out["instructions"]]
        self.assertIn("val.ScaleInt", ops)


class TestBehavioralParity(unittest.TestCase):
    """End-to-end runtime parity for enumerate, residual calls, and Method-JIT uncounted/Present paths."""

    def test_enumerate_counted_and_uncounted_parity(self):
        deleted = []

        class Obj:
            __slots__ = ("k",)

            def __init__(self, k):
                self.k = k

            def __del__(self):
                deleted.append(self.k)

        def run_enum(seq, drop=False):
            total = 0
            for idx, item in enumerate(seq):
                if drop:
                    seq[idx] = None
                    item = None
                elif isinstance(item, int):
                    total += idx * 3 + item
                else:
                    total += idx + item.k
            return total

        # Warm up on uncounted ints (triggers no_pair_recycling witness path), then run on counted objects.
        for _ in range(80):
            self.assertEqual(run_enum([1, 2, 3, 4, 5, 6, 7, 8]), 120)

        objs = [Obj(i) for i in range(6)]
        self.assertEqual(run_enum(objs), sum(i + i for i in range(6)))
        deleted.clear()
        run_enum(objs, drop=True)
        self.assertEqual(deleted, [0, 1, 2, 3, 4, 5])

    def test_residual_call_init_generic_and_callex_parity(self):
        events = []

        class Arg:
            __slots__ = ("v",)

            def __init__(self, v):
                self.v = v

            def __del__(self):
                events.append(("del", self.v))

        class Box:
            def __init__(self, a, b):
                self.val = a.v + b

        def py_fn(a, b):
            return a.v * 10 + b

        def call_loop(targets, n):
            acc = 0
            for i in range(n):
                fn = targets[i % len(targets)]
                res = fn(Arg(i), 1)
                acc += res.val if isinstance(res, Box) else res
            return acc

        def callex_loop(targets, n):
            acc = 0
            for i in range(n):
                fn = targets[i % len(targets)]
                args = (i, 2)
                acc += fn(*args)
            return acc

        for _ in range(40):
            events.clear()
            got = call_loop([Box, py_fn], 20)
            want = sum((i + 1) if i % 2 == 0 else (i * 10 + 1) for i in range(20))
            self.assertEqual(got, want)
            self.assertEqual(len(events), 20)

        def add_py(x, y):
            return x + y

        for _ in range(40):
            got = callex_loop([pow, add_py, min, max], 24)
            want = sum(
                [pow, add_py, min, max][i % 4](i, 2) for i in range(24)
            )
            self.assertEqual(got, want)

    def test_method_alloc_generators_and_present_guards(self):
        # 1. alloc.c: list/dict literals with mortal GC objects vs uncounted ints
        def make_containers(n, use_gc):
            out = []
            for i in range(n):
                v = [i] if use_gc else i
                lst = [v, i + 1]
                dct = {"a": v, "b": i}
                out.append((lst, dct))
            return out

        for _ in range(30):
            res_int = make_containers(10, False)
            res_gc = make_containers(10, True)
            self.assertEqual(res_int[-1][0], [9, 10])
            self.assertEqual(res_gc[-1][1]["a"], [9])
        gc.collect()

        # 2. generators.c: yield/return with counted & uncounted values + empty slots
        def gen_counted(n, ret_obj):
            x = [n]
            for i in range(n):
                yield i + len(x)
            if ret_obj:
                return [n, n + 1]
            return n * 2

        for _ in range(50):
            g1 = gen_counted(8, False)
            vals = []
            try:
                while True:
                    vals.append(next(g1))
            except StopIteration as e:
                self.assertEqual(e.value, 16)
            self.assertEqual(vals, [1, 2, 3, 4, 5, 6, 7, 8])

            g2 = gen_counted(4, True)
            try:
                while True:
                    next(g2)
            except StopIteration as e:
                self.assertEqual(e.value, [4, 5])

        # 3. expand/dom_transfer/licm: present-object guard on conditionally unbound local
        def maybe_unbound(n, delete_mid):
            class Holder:
                __slots__ = ("v",)
                def __init__(self, v):
                    self.v = v

            h = Holder(1)
            acc = 0
            for i in range(n):
                if delete_mid and i == n // 2:
                    del h
                acc += h.v
            return acc

        for _ in range(60):
            self.assertEqual(maybe_unbound(10, False), 10)
        with self.assertRaises(UnboundLocalError):
            maybe_unbound(10, True)

    def test_residual_init_compiles_and_executes_on_trace(self):
        # Verify call.ResidualInit passes Trace IR verification (thread.Load
        # datastack guard placed before BeforeCall's trace.Flush) and executes
        # cleanly via _PyRop_CallResidualInit with current_frame published.
        import os
        import subprocess
        import sys

        script = """
import sys
log = []

class D:
    __slots__ = ("n",)
    def __init__(self, n):
        self.n = n
    def __del__(self):
        fr = sys._getframe(1)
        if fr.f_code.co_name == "__init__":
            fr.f_locals["stage"] = 77
        log.append(fr.f_code.co_name)

class Target:
    def __init__(self, x, y=1):
        for _ in range(2):
            pass
        stage = 1
        x = 0
        self.v = stage + y

def drive(n):
    acc = 0
    for i in range(n):
        t = Target(D(i), 8)
        acc += t.v
    return acc

for _ in range(4):
    log.clear()
    res = drive(450)
print(res, len(log), log[0], log[-1])
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "always"
        proc = subprocess.run(
            [sys.executable, "-X", "trace_dump=passes", "-c", script],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("38250 450 __init__ __init__", proc.stdout)
        combined = proc.stdout + proc.stderr
        self.assertIn("call.ResidualInit", combined)
        self.assertIn("thread.Load Thread.datastack_top", combined)
        self.assertNotIn("domain mismatch", combined)
        self.assertNotIn("with no trace.Flush before it", combined)


if __name__ == "__main__":
    unittest.main()
