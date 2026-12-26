"""Tests for Iter 48B pass contracts, V49 structural + summary honesty,
pass-registry validation, 56-byte op-legality bitsets, and Trace RC
owned_slots_build work accounting / skip_home_keepers isolation.
"""

import os
import re
import subprocess
import sys
import textwrap
import unittest
from pathlib import Path

from test import test_tools
from test.support import cpython_only, import_helper

try:
    import _testinternalcapi as capi
except ImportError:
    capi = None

ROOT = Path(test_tools.basepath)
PIPELINE_H = ROOT / "Python" / "jit" / "core" / "api" / "jit_pipeline.h"
METHOD_OPT_H = ROOT / "Python" / "jit" / "method" / "opt.h"
METHOD_PASS_C = ROOT / "Python" / "jit" / "method" / "passes" / "pass.c"
METHOD_RC_C = ROOT / "Python" / "jit" / "method" / "passes" / "rc.c"
METHOD_FORITER_C = ROOT / "Python" / "jit" / "method" / "passes" / "foriter_idx.c"
METHOD_FWD_SLOTS_C = ROOT / "Python" / "jit" / "method" / "passes" / "fwd_slots.c"
IR_VERIFY_C = ROOT / "Python" / "jit" / "ir" / "verify.c"
TRACE_PASS_C = ROOT / "Python" / "jit" / "trace" / "passes" / "pass.c"
TRACE_RC_C = ROOT / "Python" / "jit" / "trace" / "passes" / "rc.c"

SUMMARY_RE = re.compile(
    r"\[method-jit\] (?P<name>\S+)(?: \([^)]*\))? .*?effort=(?P<effort>\w+)"
)


def _run_py(src, *, jit="on", trace="off", extra_args=(), timeout=30):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


class TestDomSplitAndV49Honesty(unittest.TestCase):
    """Split MJ_AN_DOM structural vs summary bits, V49 honesty checks, and
    required vs optional analyses across COMPACT, NORMAL, and FULL efforts."""

    def test_dom_validity_bits_split_and_elide_rc_post_honesty(self):
        opt_text = METHOD_OPT_H.read_text()
        for sym in (
            "MJ_AN_DOM_STRUCT",
            "MJ_AN_DOM_IDOM",
            "MJ_AN_DOM_SUMMARY",
            "MJ_AN_DOM_FULL",
            "MJ_AN_DOM_ALL",
            "MJPassStage",
        ):
            self.assertIn(sym, opt_text)

        # elide_rc_post must consume driver-provided MJ_AN_DOM_FULL instead of
        # silently running a hidden local _PyMethodOpt_DomBuild().
        rc_text = METHOD_RC_C.read_text()
        m = re.search(
            r"int\s+_PyMethodPass_ElideRcPost\s*\([^)]*\)\s*\{(.*?)\n\}",
            rc_text,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        elide_rc_post_body = m.group(1)
        self.assertNotIn("_PyMethodOpt_DomBuild", elide_rc_post_body)
        self.assertIn("MJ_AN_DOM_FULL", elide_rc_post_body)

        # foriter_idx and fwd_slots consume structural reachability only.
        self.assertIn("MJ_AN_DOM_STRUCT", METHOD_FORITER_C.read_text())
        self.assertIn("MJ_AN_DOM_STRUCT", METHOD_FWD_SLOTS_C.read_text())

        # V49 mj_verify_dom_honesty verifies both structural and summary arrays.
        pass_text = METHOD_PASS_C.read_text()
        for sym in (
            "mj_verify_dom_honesty",
            "MJ_AN_DOM_SUMMARY",
            "blk_writes_slot",
            "blk_may_mutate_heap",
            "loop_writes_slot",
            "loop_may_mutate_heap",
            "cold_rejoin_safe",
            "cold_kill_slots",
            "cold_kill_heap",
            "_PyJitPass_CheckPreservation",
        ):
            self.assertIn(sym, pass_text)

    @cpython_only
    def test_v49_structural_and_summary_honesty_across_all_efforts(self):
        if capi is None or not hasattr(capi, "jit_stats"):
            self.skipTest("method JIT is compiled out")

        # Exercise FULL (hot loops with ForIter, PEA, fwd_slots dead stores,
        # cold-rejoin guards, and elide_rc_post), NORMAL (medium branchy), and
        # COMPACT (large loop-free branchy with zero dom builds).
        src = """
        def foriter_and_fwd_slots_full(items, table, n):
            total = 0
            for _ in range(n):
                s = 0
                for x in items:
                    tmp = x + 1
                    tmp = x + 2  # dead store eliminated by fwd_slots
                    pair = (tmp, x)
                    if x == 3:
                        s += table.get(x, 0) + pair[0]
                    else:
                        s += pair[0] + pair[1]
                for k, v in table.items():
                    s += k + v
                total += s
            return total

        def make_branchy(name, narms):
            lines = [f"def {name}(x, d):"]
            lines.append("    acc = 0")
            for k in range(narms):
                lines.append(f"    if x == {k}:")
                lines.append(f"        v = d.get('k', {k})")
                lines.append(f"        v = v + {k + 1}")
                lines.append(f"        acc += v")
            lines.append("    return acc + x")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[name]

        medium_normal = make_branchy("medium_normal", 8)
        giant_compact = make_branchy("giant_compact", 22)

        items = [1, 2, 3, 4, 5, 6]
        table = {1: 10, 3: 30, 5: 50}
        d = {"k": 7}
        r_full = foriter_and_fwd_slots_full(items, table, 500)
        r_norm = 0
        for i in range(20000):
            r_norm += medium_normal(i % 8, d)
        r_comp = 0
        for i in range(40000):
            r_comp += giant_compact(i % 22, d)
        print(repr((r_full, r_norm, r_comp)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)

        p_on = _run_py(src, jit="on", extra_args=("-X", "method_dump=summary"))
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout, p_off.stdout)

        efforts = {}
        for line in p_on.stderr.splitlines():
            m = SUMMARY_RE.search(line)
            if m:
                efforts[m.group("name")] = m.group("effort")

        self.assertEqual(efforts.get("foriter_and_fwd_slots_full"), "full", p_on.stderr)
        self.assertEqual(efforts.get("medium_normal"), "normal", p_on.stderr)
        self.assertEqual(efforts.get("giant_compact"), "compact", p_on.stderr)

    def test_fwd_slots_followed_by_elide_rc_post_with_finalizer_and_cold_rejoin(self):
        """Ensure fwd_slots invalidating MJ_AN_DOM_SUMMARY triggers fresh
        summary rebuild for elide_rc_post without stale loop/cold effects."""
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def hot(n, trigger_cold):
            acc = 0
            for i in range(n):
                box = Tracked(i)
                x = i + 1
                x = i + 2  # overwritten dead store for fwd_slots
                if i == trigger_cold:
                    # Cold-ish branch rejoining loop body
                    acc += box.tag + len(str(x))
                else:
                    acc += box.tag + x
                box = None
            return acc

        for _ in range(10):
            events.clear()
            got = hot(40, 17)
            expected = sum(
                i + (len(str(i + 2)) if i == 17 else (i + 2))
                for i in range(40)
            )
            self.assertEqual(got, expected)
            self.assertEqual(events, list(range(40)))


class TestPassRegistryValidation(unittest.TestCase):
    """Static pass-registry and pipeline-ordering validation across Method and Trace."""

    def test_pipeline_header_defines_registry_validator_and_optional_requires(self):
        text = PIPELINE_H.read_text()
        for sym in (
            "optional_requires;",
            "stage;",
            "_PyJitPassMeta_AllConsumed",
            "_PyJIT_ORDER_BEFORE_IF_BOTH",
            "_PyJIT_ORDER_MUST_BE_FIRST",
            "_PyJIT_ORDER_MUST_BE_LAST",
            "_PyJIT_ORDER_REQUIRES_PASS",
            "_PyJitPassRegistrySpec",
            "_PyJitPassRegistry_ValidateRows",
            "_PyJitPassRegistry_ValidateOrder",
            "_PyJitPassRegistry_ValidateMask",
            "_PyJitPassRegistry_AssertValid",
        ):
            self.assertIn(sym, text)

    def test_method_pass_table_contracts_and_compact_zero_dom(self):
        text = METHOD_PASS_C.read_text()
        self.assertIn("mj_validate_pass_registry_once", text)
        self.assertIn("_PyJitPassRegistry_AssertValid(&spec, compact_prof.pass_mask, MJ_AN_DOM_ALL)", text)

        m = re.search(
            r"static const MJPassDesc mj_passes\[\]\s*=\s*\{(.*?)\n\};",
            text,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        row_re = re.compile(
            r'\{\{"([^"]+)",\s*([^,]+),\s*([^,]+),\s*([^,]+),\s*([^,]+),\s*([^,]+),\s*([^}]+)\}',
            re.DOTALL,
        )
        rows = row_re.findall(m.group(1))
        self.assertEqual(len(rows), 15)

        names = [r[0] for r in rows]
        self.assertEqual(len(names), len(set(names)), "duplicate Method pass names")
        self.assertEqual(names[0], "thread_cfg")

        stage_order = {
            "MJ_STAGE_CFG_NORMALIZE": 0,
            "MJ_STAGE_EARLY_OPT": 1,
            "MJ_STAGE_DOM_LOOP_OPT": 2,
            "MJ_STAGE_SCALAR_LOWER": 3,
            "MJ_STAGE_LATE_CLEANUP": 4,
        }
        prev_stage = -1
        seen_bits = set()
        by_name = {}
        for name, bit, flags, req, pres, opt, stage in rows:
            bit = bit.strip()
            flags = flags.strip()
            req = req.strip()
            pres = pres.strip()
            opt = opt.strip()
            stage = stage.strip()
            by_name[name] = (bit, flags, req, pres, opt, stage)
            st_val = stage_order[stage]
            self.assertGreaterEqual(st_val, prev_stage, f"stage regression at {name}")
            prev_stage = st_val
            if "_PyJIT_PASS_F_REQUIRED" in flags:
                self.assertEqual(bit, "0", name)
            else:
                self.assertNotEqual(bit, "0", name)
                if bit != "MJ_PASS_STAGE2":
                    self.assertNotIn(bit, seen_bits, f"duplicate bit {bit}")
                seen_bits.add(bit)
            if "_PyJIT_PASS_F_MODIFIES_CFG" in flags:
                self.assertEqual(pres, "0", f"{name}: MODIFIES_CFG cannot preserve analyses")

        # elide_rc_post must explicitly require MJ_AN_DOM_FULL; foriter_idx &
        # fwd_slots must preserve structural+idom ONLY (not MJ_AN_DOM_SUMMARY).
        self.assertEqual(by_name["elide_rc_post"][2], "MJ_AN_DOM_FULL")
        for p in ("foriter_idx", "fwd_slots"):
            self.assertEqual(by_name[p][2], "0")
            self.assertIn("MJ_AN_DOM_STRUCT", by_name[p][3])
            self.assertIn("MJ_AN_DOM_IDOM", by_name[p][3])
            self.assertNotIn("MJ_AN_DOM_SUMMARY", by_name[p][3])
            self.assertEqual(by_name[p][4], "MJ_AN_DOM_STRUCT")

        # COMPACT mask must never enable a pass with MJ_AN_DOM_* in requires.
        compact_bits = {
            "0",
            "MJ_PASS_FOLD_TPL",
            "MJ_PASS_ELIDE_RC",
            "MJ_PASS_LOWER_TUP",
            "MJ_PASS_FWD_SLOTS",
            "MJ_PASS_LATE_CLEANUP",
        }
        for name, (bit, _flags, req, _pres, _opt, _stage) in by_name.items():
            if bit in compact_bits:
                self.assertEqual(req, "0", f"COMPACT pass {name} requires {req}")

    def test_trace_pass_table_contracts_and_stage_ordering(self):
        text = TRACE_PASS_C.read_text()
        self.assertIn("trace_validate_pass_registry_once", text)
        self.assertIn("_PyJitPassMeta_AllConsumed", text)
        self.assertIn("skip_home_keepers == 0", text)

        if capi is None or not hasattr(capi, "trace_passes"):
            return
        passes = capi.trace_passes()
        names = [p[0] for p in passes]
        self.assertEqual(len(names), len(set(names)))
        # Emit-time rules strictly precede whole-trace passes; compact precedes verify last.
        seen_trace = False
        for name, bit, form, _cost, _ in passes:
            if form == "trace":
                seen_trace = True
            else:
                self.assertFalse(seen_trace, f"rules pass {name} appeared after trace pass")
        idx = {name: i for i, name in enumerate(names)}
        self.assertLess(idx["sink"], idx["refcount"])
        self.assertLess(idx["refcount"], idx["dce"])
        self.assertLess(idx["nan"], idx["share"])
        self.assertLess(idx["share"], idx["unroll"])
        self.assertEqual(names[-2:], ["compact", "verify"])


class TestOpLegalityBitsetVerifier(unittest.TestCase):
    """56-byte (7 x uint64_t) op-legality bitset debug verifier support."""

    def test_verify_c_defines_56_byte_static_bitset(self):
        text = IR_VERIFY_C.read_text()
        for sym in (
            "JIT_OP_BITSET_WORDS ((unsigned)_PyJIT_OP_WORDS)",
            "static_assert(sizeof(JitOpBitset) == JIT_OP_BITSET_WORDS * sizeof(uint64_t)",
            "static_assert(_PyJIT_OP_COUNT <= JIT_OP_BITSET_WORDS * 64u",
            "jit_legal_op_sets",
            "jit_op_bitset_test",
            "jit_op_bitset_is_subset",
            "jit_op_legality_bitset",
        ):
            self.assertIn(sym, text)

    def test_bitset_verifier_enforces_mode_legality_across_all_words(self):
        if capi is None or not hasattr(capi, "trace_verify"):
            self.skipTest("_testinternalcapi.trace_verify not available")

        def I(op, *args, **kw):
            return dict(op=op, args=args, **kw)

        # Method-only ops rejected in trace and kernel modes.
        for ins in (
            [I("tpl.Load", rep="i64", imm=0), I("trace.Return")],
            [I("core.Const", rep="i64", imm=1),
             I("tpl.Store", 0, imm=0),
             I("trace.Return")],
        ):
            self.assertIn("only allowed in a method-JIT block",
                          capi.trace_verify(ins, [], True) or "")
            self.assertIn("only allowed in a method-JIT block",
                          capi.trace_verify(ins, [], False) or "")

        # Kernel test-only ops rejected in frame trace mode.
        for op in ("trace.Arg", "test.Dishonest"):
            ins = [I("core.Frame"), I(op, rep="i64", imm=0), I("trace.Exit", snap=0)] \
                if op == "trace.Arg" else [I("core.Frame"), I(op), I("trace.Exit", snap=0)]
            msg = capi.trace_verify(ins, [dict(word=0)], False)
            self.assertIsNotNone(msg)
            self.assertIn("test-only", msg)

        # Frame-requiring ops rejected in kernel mode.
        for op in ("core.Frame", "core.Thread"):
            msg = capi.trace_verify([I(op), I("trace.Return")], [], True)
            self.assertIsNotNone(msg)
            self.assertIn("needs a frame", msg)

        # Valid kernel exercising low-index ops (word 0) and high-index ops
        # (word 6, e.g. obj.AllocTuple near op 447).
        valid_kernel = [
            I("core.Const", imm=0, rep="size"),
            I("obj.AllocTuple", 0, imm=0, snap=0, own="owned"),
            I("own.Close", 1, snap=0),
            I("trace.Return"),
        ]
        self.assertIsNone(capi.trace_verify(valid_kernel, [dict(word=0)], True))


class TestTraceRcWorkAccountingAndSkipHomeKeepers(unittest.TestCase):
    """Trace RC owned_slots_build work accounting and skip_home_keepers=1 contract."""

    def test_trace_rc_uses_counted_forins_and_enforces_skip_home_keepers(self):
        text = TRACE_RC_C.read_text()
        self.assertIn("is_owned_frame_slot_load", text)
        self.assertIn("assert(writes->skip_home_keepers == 1);", text)
        self.assertIn("assert(writes_rc.skip_home_keepers == 1);", text)
        self.assertIn("assert(!_PyTracePass_HasAnalysis(p, _PyTRACE_AN_WRITES));", text)

        m = re.search(
            r"static int\s+owned_slots_build\s*\([^)]*\)\s*\{(.*?)\n\}",
            text,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        body = m.group(1)
        self.assertEqual(body.count("_PyTracePass_ForIns(p, k)"), 3)
        self.assertNotIn("for (uint32_t k = 0;", body)

    def test_owned_slots_build_work_accounting_and_scaling(self):
        if capi is None or not hasattr(capi, "trace_pass_work") or capi.jit_memory_info() is None:
            self.skipTest("tracing JIT not available")
        from test.test_trace_backend import I

        def make_frame_loads(n, n_owned):
            ins = [I("core.Frame")]
            for i in range(n):
                if i < n_owned:
                    ins.append(I("frame.LoadSlot", 0, field="Frame.slots", imm=i,
                                 rep="word", own="owned"))
                else:
                    ins.append(I("frame.LoadSlot", 0, field="Frame.slots", imm=i,
                                 rep="word", own="borrowed", keeper=0))
            ins.append(I("trace.Exit", snap=0))
            return ins, [dict(word=0)], False

        # Flipping a single Frame.slots load from borrowed to owned transitions
        # owned_slots_build() from count==0 (1 walk) to count==1 (2 walks),
        # adding a full (n + 2)-step _PyTracePass_ForIns fill pass.
        n = 128
        ins0, snaps0, kern0 = make_frame_loads(n, 0)
        ins1, snaps1, kern1 = make_frame_loads(n, 1)
        w_zero = capi.trace_pass_work(ins0, snaps0, "refcount", kern0)
        w_one = capi.trace_pass_work(ins1, snaps1, "refcount", kern1)
        self.assertGreater(w_one, w_zero + n - 10,
                           f"expected fill-pass steps accounted: one={w_one}, zero={w_zero}")

        # Verify linear / nlogn scaling across 64 -> 256 -> 1024.
        works = []
        for sz in (64, 256, 1024):
            ins, snaps, kern = make_frame_loads(sz, sz)
            works.append(capi.trace_pass_work(ins, snaps, "refcount", kern))
        for a, b in zip(works, works[1:]):
            self.assertLessEqual(b / a, 6.0, f"superlinear growth in refcount: {works}")

    def test_trace_rc_skip_home_keepers_and_owned_slot_soundness(self):
        """Exercise trace RC cancellation across flushes and slot overwrites."""
        def hot_loop(n, xs):
            acc = 0
            for i in range(n):
                v = xs[i % len(xs)]
                # Call / flush between borrow uses while local slots stay live
                acc += len(v)
                acc += len(v)
            return acc

        xs = ["alpha", "beta", "gamma", "delta"]
        expected = sum(2 * len(xs[i % 4]) for i in range(80))
        for _ in range(10):
            self.assertEqual(hot_loop(80, xs), expected)


if __name__ == "__main__":
    unittest.main()
