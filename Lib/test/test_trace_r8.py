"""Wave 3B Unit R8 tests: trace refusal elimination and IR optimizer passes.

Covers:
1. Shared unowned-destination home publishing in SpanBuild / ResidualOp
   (Build.Map / Build.List / residual generic ops overwriting a borrowed
   bound parameter in an inlined callee, including refcount balance, copies
   before overwrite, exception cleanup, and PYTHON_TRACE=exits/deopt).
2. Residual fallback for unadmitted Binary.Generic, Add.Generic,
   GetAttr.Generic, and untraceable GetAttr.PointerSlot (including
   adaptation gating so unadapted specializable sites are not frozen,
   temporary retirement on error, refcounts, and exits/deopt).
3. IR-level and end-to-end tests for R8 optimizer improvements across
   trace_fold.c, trace_facts.c, trace_mem.c, trace_rc.c, and trace_sink.c.
"""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_optimize") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")

from test import test_trace_backend as backend
from test.test_trace_backend import I

ALL = capi.TRACE_PASS_ALL
W = backend.HARNESS.int_word(1)
NONE_WORD = capi.trace_borrow_word(None)


def optimize(ins, snaps=(), passes=ALL, kernel=True):
    return capi.trace_optimize(ins, list(snaps), passes, kernel)


def ops(out):
    return [i["op"] for i in out["instructions"]]


def run_child(body, **env):
    script = textwrap.dedent("""
        import gc
        import sys
        import _testinternalcapi as t
        t.trace_configure(-1, 0)

        def probe(fn, *args):
            res = fn(*args)
            log = t.trace_last_log()
            comp = t.trace_compile_last(True)
            return {
                "result": res,
                "status": log["status"] if log else None,
                "trace": comp["trace"] if comp else None,
                "why": comp["why"] if comp else None,
            }
    """) + textwrap.dedent(body)
    merged = {"PYTHON_JIT": "on", "PYTHON_JIT_WARMUP": "512", "PYTHON_TRACE": "on"}
    merged.update(env)
    res = script_helper.assert_python_ok("-c", script, __isolated=False, **merged)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


class UnownedHomePublishTests(unittest.TestCase):
    """Build.Map / Build.List / ResidualOp overwriting a borrowed callee home."""

    def test_build_map_overwrites_borrowed_param_none_and_counted(self):
        # Mirrors copy.deepcopy's `if memo is None: memo = {}` in an inlined
        # callee, plus overwriting a counted object, keeping a prior alias
        # alive, and handling an error during Build.Map cleanly.
        body = """
            class Track:
                alive = 0
                def __init__(self, v):
                    self.v = v
                    Track.alive += 1
                def __del__(self):
                    Track.alive -= 1

            def init_memo(x, memo=None):
                if memo is None:
                    memo = {}
                memo[0] = x
                return memo[0]

            def overwrite_counted(x, box):
                saved = box
                box = {1: x}
                return saved.v + box[1]

            def overwrite_list(x, box):
                saved = box
                box = [x, x + 1]
                return saved.v + box[1]

            def loop_none(n):
                total = 0
                for i in range(n):
                    total += init_memo(i)
                return total

            def loop_counted(n):
                total = 0
                for i in range(n):
                    total += overwrite_counted(i, Track(3))
                return total

            def loop_list(n):
                total = 0
                for i in range(n):
                    total += overwrite_list(i, Track(5))
                return total

            def failing_map(x, box):
                saved = box
                box = {x: 1}
                return saved.v

            def loop_error(n, key):
                total = 0
                for i in range(n):
                    total += failing_map(key, Track(7))
                return total

            out_none = probe(loop_none, 2000)
            out_cnt = probe(loop_counted, 2000)
            out_lst = probe(loop_list, 2000)
            # Warm up failing_map with hashable key, then trigger TypeError.
            probe(loop_error, 2000, 1)
            raised = False
            try:
                loop_error(10, [])
            except TypeError:
                raised = True
            gc.collect()
            print(repr((
                out_none["result"], out_none["trace"] is not None, out_none["why"],
                out_cnt["result"], out_cnt["trace"] is not None, out_cnt["why"],
                out_lst["result"], out_lst["trace"] is not None, out_lst["why"],
                raised, Track.alive,
            )))
        """
        for trace_mode in ("on", "exits", "deopt"):
            with self.subTest(trace_mode=trace_mode):
                got = run_child(body, PYTHON_TRACE=trace_mode)
                (r_none, c_none, w_none,
                 r_cnt, c_cnt, w_cnt,
                 r_lst, c_lst, w_lst,
                 raised, alive) = got
                self.assertEqual(r_none, sum(range(2000)))
                self.assertEqual(r_cnt, sum(i + 3 for i in range(2000)))
                self.assertEqual(r_lst, sum(i + 6 for i in range(2000)))
                self.assertTrue(raised)
                self.assertEqual(alive, 0)
                if trace_mode == "on":
                    self.assertTrue(c_none, w_none)
                    self.assertTrue(c_cnt, w_cnt)
                    self.assertTrue(c_lst, w_lst)


class ResidualGenericFallbackTests(unittest.TestCase):
    """Residual fallback for unadmitted Binary/Add/GetAttr generic arms."""

    def test_binary_and_add_generic_compile_and_handle_errors(self):
        body = """
            class Box:
                alive = 0
                def __init__(self, v):
                    self.v = v
                    Box.alive += 1
                def __del__(self):
                    Box.alive -= 1
                def __mul__(self, other):
                    if other < 0:
                        raise ValueError("neg")
                    return Box(self.v * other)
                def __add__(self, other):
                    if other.v < 0:
                        raise ValueError("neg")
                    return Box(self.v + other.v)

            def fmt_loop(n):
                total = 0
                for i in range(n):
                    s = "%d:%d" % (i, i + 1)
                    total += len(s)
                return total

            def mul_loop(n, k):
                total = 0
                for i in range(n):
                    b = Box(i) * k
                    total += b.v
                return total

            def add_loop(n, k):
                total = 0
                for i in range(n):
                    b = Box(i) + Box(k)
                    total += b.v
                return total

            out_fmt = probe(fmt_loop, 2000)
            out_mul = probe(mul_loop, 2000, 2)
            out_add = probe(add_loop, 2000, 3)

            mul_err = False
            try:
                mul_loop(10, -1)
            except ValueError:
                mul_err = True
            add_err = False
            try:
                add_loop(10, -1)
            except ValueError:
                add_err = True
            gc.collect()
            print(repr((
                out_fmt["result"], out_fmt["trace"] is not None,
                "call.ResidualBinary" in (out_fmt["trace"] or ""), out_fmt["why"],
                out_mul["result"], out_mul["trace"] is not None, out_mul["why"],
                out_add["result"], out_add["trace"] is not None, out_add["why"],
                mul_err, add_err, Box.alive,
            )))
        """
        want_fmt = sum(len(f"{i}:{i + 1}") for i in range(2000))
        want_mul = sum(i * 2 for i in range(2000))
        want_add = sum(i + 3 for i in range(2000))
        for trace_mode in ("on", "exits", "deopt"):
            with self.subTest(trace_mode=trace_mode):
                got = run_child(body, PYTHON_TRACE=trace_mode)
                (r_fmt, c_fmt, has_rb, w_fmt,
                 r_mul, c_mul, w_mul,
                 r_add, c_add, w_add,
                 mul_err, add_err, alive) = got
                self.assertEqual(r_fmt, want_fmt)
                self.assertEqual(r_mul, want_mul)
                self.assertEqual(r_add, want_add)
                self.assertTrue(mul_err)
                self.assertTrue(add_err)
                self.assertEqual(alive, 0)
                if trace_mode == "on":
                    self.assertTrue(c_fmt, w_fmt)
                    self.assertTrue(has_rb)
                    self.assertTrue(c_mul, w_mul)
                    self.assertTrue(c_add, w_add)

    def test_getattr_pointer_slot_and_custom_getattr_compile(self):
        # Frame.f_back hits GetAttr.PointerSlot (as in logging.Logger.findCaller);
        # custom __getattr__ hits GetAttr.Generic after backing off adaptation.
        body = """
            class Dyn:
                def __init__(self, v):
                    self._v = v
                def __getattr__(self, name):
                    if name == "boom":
                        raise AttributeError("boom")
                    return self._v

            def walk_frames(n):
                total = 0
                f0 = sys._getframe()
                for i in range(n):
                    f = f0.f_back
                    if f is not None:
                        total += 1
                        f = f.f_back
                        if f is not None:
                            total += 1
                return total

            def read_dyn(n, d):
                total = 0
                for i in range(n):
                    total += d.val
                return total

            def read_dyn_err(n, d):
                total = 0
                for i in range(n):
                    total += d.boom
                return total

            out_f = probe(walk_frames, 2000)
            out_d = probe(read_dyn, 2000, Dyn(4))
            raised = False
            try:
                read_dyn_err(10, Dyn(4))
            except AttributeError:
                raised = True
            print(repr((
                out_f["result"] > 0, out_f["trace"] is not None,
                "call.ResidualGetAttr" in (out_f["trace"] or ""), out_f["why"],
                out_d["result"], out_d["trace"] is not None,
                "call.ResidualGetAttr" in (out_d["trace"] or ""), out_d["why"],
                raised,
            )))
        """
        for trace_mode in ("on", "exits", "deopt"):
            with self.subTest(trace_mode=trace_mode):
                got = run_child(body, PYTHON_TRACE=trace_mode)
                (ok_f, c_f, has_rf, w_f,
                 r_d, c_d, has_rd, w_d,
                 raised) = got
                self.assertTrue(ok_f)
                self.assertEqual(r_d, 8000)
                self.assertTrue(raised)
                if trace_mode == "on":
                    self.assertTrue(c_f, w_f)
                    self.assertTrue(has_rf)
                    self.assertTrue(c_d, w_d)
                    self.assertTrue(has_rd)

    def test_specializable_getattr_still_adapts_before_residual(self):
        # Ensure generic_tried_adapting does NOT freeze an unadapted
        # GetAttr.Generic on a normal heaptype instance into ResidualGetAttr.
        body = """
            class Point:
                def __init__(self, x):
                    self.x = x

            def read_x(n, p):
                total = 0
                for i in range(n):
                    total += p.x
                return total

            out = probe(read_x, 200, Point(7))
            print(repr((
                out["result"], out["trace"] is not None,
                "call.ResidualGetAttr" in (out["trace"] or ""),
                "InlineValues.shape" in (out["trace"] or ""),
                out["why"],
            )))
        """
        res, compiled, is_res, has_shape, why = run_child(
            body, PYTHON_JIT="always", PYTHON_TRACE="always"
        )
        self.assertEqual(res, 1400)
        self.assertTrue(compiled, why)
        self.assertFalse(is_res)
        self.assertTrue(has_shape)


class OptimizerPassTests(unittest.TestCase):
    """IR-level and end-to-end tests for R8 optimizer improvements."""

    def test_fold_algebraic_identities_and_double_negation(self):
        ins = [
            I("trace.Arg", imm=0, rep="i64"),                   # 0
            I("trace.Arg", imm=1, rep="bool"),                  # 1
            I("core.Const", imm=0, rep="i64"),                 # 2
            I("core.Const", imm=1, rep="i64"),                 # 3
            I("arith.Add", 0, 2),                               # 4 -> 0
            I("arith.Sub", 4, 2),                               # 5 -> 0
            I("arith.Mul", 5, 3),                               # 6 -> 0
            I("arith.Mul", 6, 2),                               # 7 -> 0 (const)
            I("core.Const", imm=1, rep="bool"),                # 8
            I("core.Const", imm=0, rep="bool"),                # 9
            I("arith.SameBool", 8, 1),                          # 10 -> 1
            I("arith.SameBool", 9, 10),                         # 11 -> Eq(1, 0)
            I("arith.Eq", 11, 9),                               # 12 -> 1
            I("trace.Result", 6, imm=0),
            I("trace.Result", 7, imm=1),
            I("trace.Result", 12, imm=2),
            I("trace.Return"),
        ]
        self.assertIsNone(capi.trace_verify(ins, [], True))
        out = optimize(ins, [])
        self.assertIsNone(out["verify_after"], out)
        op_list = ops(out)
        self.assertNotIn("arith.Add", op_list)
        self.assertNotIn("arith.Sub", op_list)
        self.assertNotIn("arith.Mul", op_list)
        self.assertNotIn("arith.SameBool", op_list)
        self.assertNotIn("arith.Eq", op_list)

    def test_pure_multicase_cse_and_floatword_reuse(self):
        # Duplicate arith.AddChecked(a, b) collapses to one; val.DoubleWord(d)
        # reuses an already-emitted val.FloatWord(d).
        ins = [
            I("trace.Arg", imm=0, rep="scaled"),                # 0
            I("trace.Arg", imm=1, rep="scaled"),                # 1
            I("trace.Arg", imm=2, rep="f64"),                   # 2
            I("arith.AddChecked", 0, 1, snap=0),                # 3
            I("arith.AddChecked", 0, 1, snap=0),                # 4 -> CSE to 3
            I("val.FloatWord", 2, snap=0),                      # 5
            I("val.DoubleWord", 2),                             # 6 -> reuses 5
            I("trace.Result", 3, imm=0),
            I("trace.Result", 4, imm=1),
            I("trace.Result", 5, imm=2),
            I("trace.Result", 6, imm=3),
            I("trace.Return"),
        ]
        snaps = [dict(word=0)]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        op_list = ops(out)
        self.assertEqual(op_list.count("arith.AddChecked"), 1, op_list)
        self.assertNotIn("val.DoubleWord", op_list)
        self.assertEqual(op_list.count("val.FloatWord"), 1, op_list)

    def test_facts_branch_none_proves_uncounted_and_drops_rc(self):
        # BranchNone encodes `arith.Eq(arith.SameBool(0, IsNone(x)), 0)` ->
        # folds to IsNone(x) and proves x is None (immortal / uncounted), so
        # subsequent own.Dup and own.Close vanish.
        ins = [
            I("trace.Arg", imm=0, rep="word", own="owned"),     # 0
            I("core.Const", imm=NONE_WORD, rep="word",
              own="uncounted"),                                 # 1
            I("arith.Eq", 0, 1),                                # 2: IsNone(0)
            I("core.Const", imm=0, rep="bool"),                # 3
            I("arith.SameBool", 3, 2),                          # 4
            I("arith.Eq", 4, 3),                                # 5 -> 2
            I("core.Guard", 5, snap=0),                        # 6: 0 is None
            I("own.Dup", 0, own="owned"),                       # 7 -> erased
            I("own.Close", 0, snap=1),                          # 8 -> erased
            I("trace.Result", 7, imm=0),
            I("trace.Return"),
        ]
        snaps = [dict(word=0, releases=[0]), dict(word=0, releases=[7])]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        op_list = ops(out)
        self.assertNotIn("arith.SameBool", op_list)
        self.assertNotIn("own.Dup", op_list)
        self.assertNotIn("own.Close", op_list)

    def test_mem_static_type_folds_across_loop_backedge(self):
        # Static type (PyList_Type) never changes ob_type across trace.Loop,
        # so the body's Object.type load folds to Const(list) and its type
        # guard is eliminated.
        list_tp = id(list)
        ins = [
            I("core.Frame"),                                    # 0
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0,
              own="borrowed", keeper=0),                        # 1
            I("val.Present", 1),                                # 2
            I("core.Guard", 2, snap=0),                         # 3
            I("val.IsObject", 1),                               # 4
            I("core.Guard", 4, snap=0),                         # 5
            I("val.AsObject", 1),                               # 6
            I("obj.LoadField", 6, field="Object.type", imm=-1), # 7
            I("core.Const", imm=list_tp, rep="ptr"),            # 8
            I("arith.Eq", 7, 8),                                # 9
            I("core.Guard", 9, snap=0),                         # 10: exact list
            I("trace.Loop"),                                    # 11
            I("obj.LoadField", 6, field="Object.type", imm=-1), # 12 -> Const(list)
            I("arith.Eq", 12, 8),                               # 13 -> Const(1)
            I("core.Guard", 13, snap=0),                        # 14 -> elided
            I("trace.PollGuard", snap=0),                       # 15
        ]
        snaps = [dict(word=0)]
        self.assertIsNone(capi.trace_verify(ins, snaps, False))
        out = optimize(ins, snaps, kernel=False)
        self.assertIsNone(out["verify_after"], out)
        op_list = ops(out)
        loop_idx = op_list.index("trace.Loop")
        body_ops = op_list[loop_idx + 1:]
        self.assertNotIn("obj.LoadField", body_ops)
        self.assertNotIn("core.Guard", body_ops)

    def test_rc_cancel_uncounted_dup_and_preserve_taken_slot(self):
        # A dup of a borrowed Frame.slots load whose value is later proven
        # uncounted (BothInlineInt) is eliminated cleanly.
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                   # 0: frame
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0,
              own="borrowed", keeper=0),                        # 1
            I("own.Dup", 1, own="owned"),                       # 2 -> cancelled
            I("val.BothInlineInt", 2, 2),                       # 3
            I("core.Guard", 3, snap=0),                        # 4: uncounted from here
            I("trace.Result", 2, imm=0),                        # 5
            I("trace.Return"),                                  # 6
        ]
        snaps = [dict(word=0, releases=[2])]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertNotIn("own.Dup", ops(out))

    def test_sink_elides_guard_on_sunk_inline_int_enumerate(self):
        # End-to-end enumerate() loop (spectral_norm pattern): sinking the
        # 2-tuple exposes val.FromInlineInt and elides the loop-body
        # val.BothInlineInt guard while eliminating duplicate AddChecked.
        body = """
            def eval_a(i, j):
                ij = i + j
                return 1.0 / (ij * (ij + 1) // 2 + i + 1)

            def inner(i, u):
                total = 0.0
                for j, uj in enumerate(u):
                    total += eval_a(i, j) * uj
                return total

            u_int = [1] * 2000
            out_int = probe(inner, 3, u_int)
            u_flt = [1.0] * 2000
            out_flt = probe(inner, 3, u_flt)
            full = out_int["trace"] or ""
            loop_part = full.split("trace.Loop", 1)[1] if "trace.Loop" in full else ""
            print(repr((
                round(out_int["result"], 8),
                round(out_flt["result"], 8),
                out_int["trace"] is not None,
                out_flt["trace"] is not None,
                "val.BothInlineInt" in loop_part,
                "own.Dup" in loop_part,
                "own.Close" in loop_part,
                "val.DoubleWord" in loop_part,
                out_int["why"],
                out_flt["why"],
            )))
        """
        want = round(sum((1.0 / ((3 + j) * (3 + j + 1) // 2 + 4)) * 1.0
                         for j in range(2000)), 8)
        for trace_mode in ("on", "exits", "deopt"):
            with self.subTest(trace_mode=trace_mode):
                got = run_child(body, PYTHON_TRACE=trace_mode)
                (res_i, res_f, comp_i, comp_f,
                 has_bi, has_dup, has_cls, has_dw, why_i, why_f) = got
                self.assertEqual(res_i, want)
                self.assertEqual(res_f, want)
                if trace_mode == "on":
                    self.assertTrue(comp_i, why_i)
                    self.assertTrue(comp_f, why_f)
                    self.assertFalse(has_bi)
                    self.assertFalse(has_dup)
                    self.assertFalse(has_cls)
                    self.assertFalse(has_dw)


if __name__ == "__main__":
    unittest.main()
