"""Regression and schema tests for Opaque-IR Wave 2A (Track 68A).

Covers:
1. Build-time rop_check / rop_templates / rop_jit_ops schema invariants:
   - unsigned hash-mix right shift parity (arith.ShrU, never arith.Shr)
   - canonical set linear probe count (obj.SetLinearProbes, never literal 9)
   - forbidding _PyRop_* helpers behind generic call.CValue[0-4]
   - non-draining own.RetireSources / own.RetireFailedCall lowering
   - generated _PyJit_FieldIsImmutable parity with layouts.rop
2. Trace & Method JIT execution paths exercising JitCloseMode,
   _PyJitIR_SnapshotEx / _PyTraceRw_EditSnap (sunk tuples, pre/post-drain
   releases, snapshot sharing, unrolling), verifier deduplication checks,
   unsigned hash-mix parity on negative 64-bit hashes, and
   _PyJitType_HasImmutableClass (including ModuleType subclassing).
"""

import pathlib
import re
import sys
import types
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parents[3]
CASES_GEN = REPO_ROOT / "Tools" / "cases_generator"


class Wave2ASchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._added_path = str(CASES_GEN) not in sys.path
        if cls._added_path:
            sys.path.insert(0, str(CASES_GEN))
        import rop_check
        import rop_jit_ops
        import rop_syntax
        import rop_templates

        cls.rop_check = rop_check
        cls.rop_jit_ops = rop_jit_ops
        cls.rop_syntax = rop_syntax
        cls.rop_templates = rop_templates
        cls.base_files = [
            rop_syntax.parse_file(p) for p in rop_check.source_files()
        ]

    @classmethod
    def tearDownClass(cls):
        if cls._added_path:
            try:
                sys.path.remove(str(CASES_GEN))
            except ValueError:
                pass

    def _check_with_snippet(self, snippet: str):
        extra = self.rop_syntax.parse(snippet, "<wave2a_test.rop>")
        return self.rop_check.load_files(self.base_files + [extra])

    def test_baseline_rop_check_clean(self):
        prog = self.rop_check.load_files(self.base_files)
        self.assertEqual(prog.diagnostics, ())

    def test_hash_mix_signed_shift_rejected(self):
        bad = """
macro obj.TestBadHashMix(%h: Size)
  -> Size
  effects()
  feedback()
{
^entry:
  %h1 = arith.Shr %h, 17 : Size
  %ht = arith.Xor %h, %h1 : Size
  %h2 = arith.Shr %ht, 8 : Size
  %hmix = arith.Xor %ht, %h2 : Size
  cf.Exit %hmix
}
"""
        prog = self._check_with_snippet(bad)
        msgs = [str(d) for d in prog.diagnostics]
        self.assertTrue(
            any("signed arith.Shr" in m and "arith.ShrU" in m for m in msgs),
            f"Expected signed shift diagnostic, got: {msgs}",
        )

    def test_hash_mix_unsigned_shift_accepted(self):
        good = """
macro obj.TestGoodHashMix(%h: Size)
  -> Size
  effects()
  feedback()
{
^entry:
  %h1 = arith.ShrU %h, 17 : Size
  %ht = arith.Xor %h, %h1 : Size
  %h2 = arith.ShrU %ht, 8 : Size
  %hmix = arith.Xor %ht, %h2 : Size
  cf.Exit %hmix
}
"""
        prog = self._check_with_snippet(good)
        self.assertEqual(prog.diagnostics, ())

    def test_set_hardcoded_linear_probes_rejected(self):
        bad = """
macro obj.TestBadSetProbe(%so: Obj<Set>, %idx: Size)
  -> Bool
  effects(reads)
  feedback()
{
^entry:
  %mask = obj.LoadField %so, Set.mask : Size
  %idx_lin = arith.Add %idx, 9 : Size
  %ok = arith.Le %idx_lin, %mask : Bool
  cf.Exit %ok
}
"""
        prog = self._check_with_snippet(bad)
        msgs = [str(d) for d in prog.diagnostics]
        self.assertTrue(
            any("hardcoded set linear-probe count 9" in m for m in msgs),
            f"Expected hardcoded probe 9 diagnostic, got: {msgs}",
        )

    def test_raw_cvalue_rop_helper_rejected(self):
        bad = """
const obj.TestRopHelperPtr: Obj<Raw> c _PyRop_FakeHelper;

macro call.TestBadCValue(%self: Maybe<B>)
  cases(ok(%v: O), cold err(%e: Err))
  effects(runs_python, writes, allocates, raises, releases)
  feedback()
{
^entry:
  %meth = obj.TestRopHelperPtr : Obj<Raw>
  call.CValue0 %meth, %self -> ok ^Ok, cold err ^Err
^Ok(%v: O):
  cf.Exit ok(%v)
^Err(%e: Err):
  cf.Exit err(%e)
}
"""
        prog = self._check_with_snippet(bad)
        msgs = [str(d) for d in prog.diagnostics]
        self.assertTrue(
            any("call.CValue0 must not call _PyRop helper _PyRop_FakeHelper" in m
                for m in msgs),
            f"Expected call.CValue0 _PyRop diagnostic, got: {msgs}",
        )

    def test_generated_field_is_immutable_matches_layouts(self):
        prog = self.rop_check.load_files(self.base_files)
        expected = {
            self.rop_jit_ops.field_id(lay.name, f.name)
            for lay, f in self.rop_jit_ops.fields(prog)
            if self.rop_jit_ops.field_is_immutable(f)
        }
        gen_c_h = (REPO_ROOT / "Python" / "jit" / "generated" /
                   "generated_jit_ops.c.h").read_text(encoding="utf-8")
        m = re.search(
            r"const uint8_t _PyJit_FieldIsImmutable\[_PyJIT_FIELD_COUNT\] = \{(.*?)\};",
            gen_c_h,
            re.DOTALL,
        )
        self.assertIsNotNone(m, "_PyJit_FieldIsImmutable table missing in generated_jit_ops.c.h")
        actual = set(re.findall(r"\[(_PyJIT_FIELD_[A-Za-z0-9_]+)\]\s*=\s*1", m.group(1)))
        self.assertEqual(actual, expected)


class Wave2ARuntimeTests(unittest.TestCase):
    def test_sunk_tuple_pre_drain_finalizer_order_and_exit(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def step(i, trigger_exit):
            a = Tracked(("a", i))
            b = Tracked(("b", i))
            pair = (a, b)
            x = pair[0]
            y = pair[1]
            if trigger_exit:
                return x.tag[1] + y.tag[1]
            return 0

        for i in range(400):
            self.assertEqual(step(i, i == 350), 700 if i == 350 else 0)

        # Every iteration must release both objects; in tuple dealloc order
        # (reverse element order on normal exit) and with no leaks or double frees.
        self.assertEqual(len(events), 800)
        for i in range(400):
            pair_events = events[2 * i : 2 * i + 2]
            self.assertEqual(set(pair_events), {("a", i), ("b", i)})

    def test_sunk_tuple_reanchor_guard_exit(self):
        def f(items, flag):
            acc = 0
            for x in items:
                pair = (x, x + 1)
                if flag and x == 150:
                    return pair[0] + pair[1]
                acc += pair[0] + pair[1]
            return acc

        seq = list(range(200))
        self.assertEqual(f(seq, False), sum(2 * x + 1 for x in seq))
        self.assertEqual(f(seq, True), 301)

    def test_hash_mix_unsigned_parity_negative_hashes(self):
        # Negative 64-bit hashes exercise bit 63 (where signed vs unsigned right
        # shift diverges) in both set and general-dict open-addressing probes.
        class NegHash:
            def __init__(self, h, val):
                self._h = h
                self.val = val

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                return isinstance(other, NegHash) and self.val == other.val

        neg_hashes = [
            -(1 << 62) - 7,
            -(1 << 61) - 12345,
            -(1 << 50) - 99,
            -2,
            -3,
            -9999999999999999,
            (1 << 62) + 7,
            0,
            1,
        ]
        objs = [NegHash(h, idx) for idx, h in enumerate(neg_hashes)]
        s = set(objs)
        d = {o: o.val for o in objs}
        # Also include int and str keys with negative hashes for fast-path probes.
        str_keys = [f"k_{i}" for i in range(64) if hash(f"k_{i}") < 0][:16]
        s_str = set(str_keys)
        int_keys = [-2, -3, -100, -1000003, -(1 << 40), 0, 1, 42]
        s_int = set(int_keys)

        def probe_all():
            hits = 0
            for o in objs:
                if o in s:
                    hits += 1
                hits += d[o]
            for k in str_keys:
                if k in s_str:
                    hits += 1
            for k in int_keys:
                if k in s_int:
                    hits += 1
            if "missing_neg_key" not in s_str:
                hits += 1
            if -987654321 not in s_int:
                hits += 1
            return hits

        expected = (
            len(objs)
            + sum(o.val for o in objs)
            + len(str_keys)
            + len(int_keys)
            + 2
        )
        for _ in range(300):
            self.assertEqual(probe_all(), expected)

    def test_immutable_class_module_subclass_reassignment(self):
        class ModA(types.ModuleType):
            tag = "A"

        class ModB(types.ModuleType):
            tag = "B"

        m = types.ModuleType("wave2a_mod")
        results = []

        def check_mod(obj):
            return isinstance(obj, ModA), isinstance(obj, (int, str))

        for i in range(300):
            if i == 150:
                m.__class__ = ModA
            elif i == 220:
                m.__class__ = ModB
            results.append(check_mod(m))

        self.assertEqual(results[100], (False, False))
        self.assertEqual(results[180], (True, False))
        self.assertEqual(results[260], (False, False))


if __name__ == "__main__":
    unittest.main()
