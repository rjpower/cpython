"""Iter 61C regression, performance recovery, and structural contract tests.

Covers all 4 benchmark-agnostic structural fixes from Track 61C:
1. THP / compile-time accounting & stale re-divert / repair policy hygiene:
   - No synchronous MADV_COLLAPSE in linux.c (keep non-blocking MADV_HUGEPAGE).
   - THP_MIN_PAGES == 64 for hot-only chunks; _PyJitMemory_SealNs() excluded
     from Method-JIT compile_ns accounting.
   - _PyJit_MarkWordChanged() preserves accumulated jit_heat on already-stale
     units and sets _PyJIT_STALE_REASON_DIVERT, which cost_aware_recompile_threshold
     treats as a repair.
2. Universal Call/CallKw publish-after-close parity, sound StoreElim
   restoration, and entry global identity guard gating:
   - Call and CallKw retire spent args (reverse order) and spent callable
     before loading/displacing old dst, verified statically by rop_check.py.
   - StoreElim folds Call/CallKw into locals directly while preserving exact
     teardown order across all modes (globals, cells, @property/__getattr__,
     CallKw, Call.Init, dying temp args).
   - mj_emit_entry_global_identity_guards() skips cold-branch-only globals
     while keeping entry hoists for loop/unconditional globals.
3. Trace-JIT enumerate_iter_is_unescaped_temp() pure inlined call support:
   - Pure inlined helper calls inside enumerate() loops drop all Enumerate.result
     and Tuple.hash sync ops from the trace loop while keeping monkey-patched /
     escaped enumerate() iterators 100% sound.
4. Method-JIT mj_blk_erase_ins() ir_dirty = 1 hygiene across method passes.
"""

import pathlib
import re
import textwrap
import unittest

from test._pyjit_worker import WorkerPool
from test.support import script_helper
from test.test_jit._support import AVAILABLE

REPO_ROOT = pathlib.Path(__file__).resolve().parents[3]
_WORKERS = WorkerPool()


def tearDownModule():
    _WORKERS.close_all()


def _load_rop_check():
    from test import test_tools
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
    return rop_check


def _run_mode(source, xopt, env):
    worker_env = dict(env or {})
    if xopt.startswith("jit="):
        worker_env["PYTHON_JIT"] = xopt.split("=", 1)[1]
    worker = _WORKERS.get(worker_env, extra_args=("-X", xopt))
    lines, _ = worker.run(textwrap.dedent(source))
    return "\n".join(lines) + ("\n" if lines else "")


def _check_all_modes(testcase, source, modes=None):
    expected = _run_mode(source, "jit=off", {"PYTHON_TRACE": "off"})
    if modes is None:
        modes = (
            ("jit=on", {"PYTHON_TRACE": "on"}),
            ("jit=always", {"PYTHON_TRACE": "off"}),
            ("jit=always", {"PYTHON_TRACE": "on"}),
            ("jit=on", {"PYTHON_TRACE": "always"}),
            ("jit=on", {"PYTHON_TRACE": "exits"}),
            ("jit=on", {"PYTHON_TRACE": "deopt"}),
        )
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = _run_mode(source, xopt, env)
            testcase.assertEqual(got, expected)
    return expected


class TestFix1ThpSealAndDivertPolicy(unittest.TestCase):
    """Static & behavioral checks for Fix 1 (THP, seal accounting, divert policy)."""

    def test_no_synchronous_madv_collapse_and_hot_only_thp_contract(self):
        linux_c = (REPO_ROOT / "Python/jit/core/platform/linux.c").read_text()
        m_thp = re.search(
            r"_PyJitOs_PromoteThp\([^)]*\)\s*\{(.*?)\n\}",
            linux_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m_thp)
        # Strip C comments before checking that MADV_COLLAPSE is never invoked.
        thp_code = re.sub(r"/\*.*?\*/|//[^\n]*", "", m_thp.group(1), flags=re.DOTALL)
        self.assertNotIn("MADV_COLLAPSE", thp_code)
        self.assertIn("MADV_HUGEPAGE", thp_code)

        memory_c = (REPO_ROOT / "Python/jit/core/memory.c").read_text()
        self.assertRegex(memory_c, r"#define\s+THP_MIN_PAGES\s+64\b")
        self.assertIn("_PyJitMemory_SealNs", memory_c)
        # chunk_try_promote only promotes hot-only chunks (cold_pages == 0).
        m = re.search(
            r"chunk_try_promote\(size_t c\)\s*\{(.*?)\n\}",
            memory_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        self.assertIn("chunk->cold_pages != 0", m.group(1))
        self.assertIn("chunk->hot_pages < THP_MIN_PAGES", m.group(1))

        method_jit_c = (REPO_ROOT / "Python/jit/method/jit.c").read_text()
        self.assertIn("_PyJitMemory_SealNs()", method_jit_c)

    def test_stale_redivert_preserves_heat_and_divert_is_repair_contract(self):
        core_jit_c = (REPO_ROOT / "Python/jit/core/jit.c").read_text()
        m = re.search(
            r"if\s*\(diverted && !diverted_gate\)\s*\{(.*?)return;\s*\}",
            core_jit_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        body = m.group(1)
        self.assertIn("(unit->invalid & _PyJIT_STALE) == 0", body)
        self.assertIn("_PyJIT_STALE_REASON_DIVERT", body)

        policy_c = (REPO_ROOT / "Python/jit/core/policy.c").read_text()
        m2 = re.search(
            r"int\s+is_repair\s*=\s*\((.*?)\);",
            policy_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m2)
        self.assertIn("_PyJIT_STALE_REASON_DIVERT", m2.group(1))
        self.assertIn("unit->stale_nongated", m2.group(1))

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_foriter_divert_and_recompile_behavioral(self):
        source = textwrap.dedent("""\
            import _testinternalcapi

            def solver(seq1, seq2, k):
                acc = 0
                if k == 1: acc += 1
                if k == 2: acc += 2
                for x in seq1:
                    acc += x
                for y in seq2:
                    acc += y
                return acc

            for _ in range(120):
                assert solver(range(20), range(20), 0) == 380
            for _ in range(30):
                assert solver([1, 2, 3], range(20), 0) == 196
            for _ in range(60):
                assert solver([1, 2, 3], [4, 5, 6], 0) == 21
            print("OK")
        """)
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "OK")


class TestFix2CallPublishParityStoreElimAndGlobalGate(unittest.TestCase):
    """Call/CallKw publish-after-close parity, StoreElim, and entry global gate."""

    def test_rop_check_includes_call_and_callkw_and_matches_c_whitelist(self):
        rop_check = _load_rop_check()
        self.assertIn("Call", rop_check.PUBLISH_RETIRE_PARITY_FAMILIES)
        self.assertIn("CallKw", rop_check.PUBLISH_RETIRE_PARITY_FAMILIES)
        self.assertIn("Call_Generic", rop_check.STORE_ELIM_RETIRE_SAFE_OPCODES)
        self.assertIn("CallKw_Generic", rop_check.STORE_ELIM_RETIRE_SAFE_OPCODES)

        program = rop_check.load(rop_check.source_files())
        self.assertEqual(program.diagnostics, ())

        passes_c = (REPO_ROOT / "Python/regcfg/passes.c").read_text()
        m = re.search(
            r"store_elim_inputs_safe\([^)]*\)\s*\{\s*if\s*\((.*?)\)\s*\{",
            passes_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m)
        c_opcodes = frozenset(re.findall(r"ROP_OP_([A-Za-z0-9_]+)", m.group(1)))
        self.assertEqual(c_opcodes, rop_check.STORE_ELIM_RETIRE_SAFE_OPCODES)

    def test_rop_check_rejects_call_missing_spent_retire_parity(self):
        from test.test_rop_generator._support import edited_diagnostics

        # Dropping spent args from a Call arm's publish retire list must be
        # flagged by rop_check.py (either publish-retire parity or retire check).
        old = (
            "frame.Publish {dst = %z} "
            "retire [spent args, spent fn, old dst] at py.Call.Done"
        )
        new = (
            "frame.Publish {dst = %z} "
            "retire [spent fn, old dst] at py.Call.Done"
        )
        msgs = edited_diagnostics("calls.rop", old, new)
        self.assertTrue(msgs, "expected rop_check diagnostic when dropping spent args")

    def test_store_elim_folds_call_and_callkw_in_regir(self):
        # Verify in jit=off (optimized RegIR upfront) that Call & CallKw fold
        # directly into locals with zero trailing LocalWrite.Store.
        source = textwrap.dedent("""\
            import _testinternalcapi, math

            class Vec:
                def __init__(self, x):
                    self.x = x
                def add(self, o):
                    return Vec(self.x + o.x)
                def scale(self, k=2):
                    return Vec(self.x * k)

            def kernel(a, b):
                c = a.add(b)
                d = c.scale(k=3)
                s = math.sqrt(d.x)
                return s

            ir = _testinternalcapi.get_ir(kernel.__code__)
            stores = [row for row in ir if row[0] == "LocalWrite.Store"]
            print(len(stores))
        """)
        out = _run_mode(source, "jit=off", {"PYTHON_TRACE": "off"})
        self.assertEqual(out.strip(), "0")

    def test_call_and_callkw_teardown_order_all_modes(self):
        # Verifies exact upstream teardown order (args in reverse -> fn -> old dst)
        # and that dying args/callables observe the OLD value of dst while old dst
        # observes the NEW value of dst across Call, CallKw, method, builtin,
        # global self-rebind, @property/__getattr__, and Call.Init!
        source = textwrap.dedent("""\
            import sys

            events = []

            class Displaced:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    f = sys._getframe(1)
                    events.append(("old", self.tag, f.f_locals.get("x")))

            class DyingArg:
                def __init__(self, tag):
                    self.tag = tag
                def __len__(self):
                    return 7
                def __del__(self):
                    f = sys._getframe(1)
                    v = f.f_locals.get("x")
                    events.append(("arg", self.tag, type(v).__name__, getattr(v, "tag", v)))

            class DyingCallable:
                def __init__(self, tag, rebind_global=False):
                    self.tag = tag
                    self.rebind_global = rebind_global
                def __call__(self, *args, **kw):
                    if self.rebind_global:
                        globals()["gfn"] = None
                    return ("res", self.tag, len(args), sorted(kw.keys()))
                def __del__(self):
                    f = sys._getframe(1)
                    v = f.f_locals.get("x")
                    events.append(("fn", self.tag, type(v).__name__, getattr(v, "tag", v)))

            class PropHost:
                @property
                def fn(self):
                    return DyingCallable("prop")

            class GetAttrHost:
                def __getattr__(self, name):
                    return DyingCallable("getattr_" + name)

            class TargetObj:
                def __init__(self, a, b):
                    self.pair = (a.tag, b.tag)

            gfn = None

            def run_global_self_rebind():
                global gfn
                x = Displaced("g0")
                gfn = DyingCallable("gfn", rebind_global=True)
                x = gfn(DyingArg("ga1"), DyingArg("ga2"))
                return x

            def run_prop_and_kw(host):
                x = Displaced("p0")
                x = host.fn(DyingArg("pa1"), k=DyingArg("pk1"))
                return x

            def run_getattr(host):
                x = Displaced("a0")
                x = host.boom(DyingArg("aa1"))
                return x

            def run_builtin_len():
                x = Displaced("b0")
                x = len(DyingArg("ba1"))
                return x

            def run_init_flip(cls):
                x = Displaced("i0")
                x = cls(DyingArg("ia1"), DyingArg("ia2"))
                return x.pair

            for it in range(60):
                events.clear()
                r1 = run_global_self_rebind()
                assert r1 == ("res", "gfn", 2, [])
                assert events == [
                    ("arg", "ga2", "Displaced", "g0"),
                    ("arg", "ga1", "Displaced", "g0"),
                    ("fn", "gfn", "Displaced", "g0"),
                    ("old", "g0", ("res", "gfn", 2, [])),
                ], f"global mismatch at {it}: {events}"

                events.clear()
                r2 = run_prop_and_kw(PropHost())
                assert r2 == ("res", "prop", 1, ["k"])
                assert events == [
                    ("arg", "pk1", "Displaced", "p0"),
                    ("arg", "pa1", "Displaced", "p0"),
                    ("fn", "prop", "Displaced", "p0"),
                    ("old", "p0", ("res", "prop", 1, ["k"])),
                ], f"prop kw mismatch at {it}: {events}"

                events.clear()
                r3 = run_getattr(GetAttrHost())
                assert r3 == ("res", "getattr_boom", 1, [])
                assert events == [
                    ("arg", "aa1", "Displaced", "a0"),
                    ("fn", "getattr_boom", "Displaced", "a0"),
                    ("old", "a0", ("res", "getattr_boom", 1, [])),
                ], f"getattr mismatch at {it}: {events}"

                events.clear()
                r4 = run_builtin_len()
                assert r4 == 7
                assert events == [
                    ("arg", "ba1", "Displaced", "b0"),
                    ("old", "b0", 7),
                ], f"builtin mismatch at {it}: {events}"

                events.clear()
                cls = TargetObj if it < 30 else (lambda a, b: type("P", (), {"pair": (a.tag, b.tag)})())
                r5 = run_init_flip(cls)
                assert r5 == ("ia1", "ia2")
                assert events[:2] == [
                    ("arg", "ia2", "Displaced", "i0"),
                    ("arg", "ia1", "Displaced", "i0"),
                ], f"init mismatch at {it}: {events}"
                assert events[-1][0] == "old" and events[-1][1] == "i0"

            print("ALL_OK")
        """)
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "ALL_OK")

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_entry_global_identity_guard_gated_for_cold_branch(self):
        # Cold-branch-only global (like Sphere.intersect's 10% math.sqrt) must
        # NOT hoist a Function.globals guard into entry word 2; a loop global
        # MUST still hoist it.
        script = textwrap.dedent("""\
            import math

            def cold_branch_global(x):
                if x > 0.0:
                    return math.sqrt(x)
                return -1.0

            def loop_global(xs):
                acc = 0.0
                for x in xs:
                    acc += math.sqrt(x)
                return acc

            # Warm cold_branch_global predominantly on the fast miss path,
            # with a few hits so math.sqrt specializes as GlobalRead.Module.
            for i in range(25000):
                cold_branch_global(4.0 if i < 20 else -1.0)
            xs = [1.0, 4.0, 9.0, 16.0]
            for _ in range(5000):
                loop_global(xs)
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", script,
            __isolated=False,
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_JIT_DUMP="cold_branch_global",
        )
        cold_dump = res.err.decode()
        self.assertIn("cold_branch_global", cold_dump)
        # Entry block (first block after === IR) should NOT load Function.globals
        entry_sec = cold_dump.split("B0")[1].split("B1")[0] if "B0" in cold_dump else ""
        # Check the whole first two blocks (w0/w1/w2) before the first branch:
        # specifically, no hoisted entry guard block with [entry] or w2 Function.globals.
        # In expand.c, hoisted entry global guard is inserted before w2 with
        # `obj.LoadField` on `Function.globals` followed by `arith.Eq`.
        w2_block = ""
        for blk in cold_dump.split("\nB"):
            if "w2 " in blk.splitlines()[0] or "entry" in blk.splitlines()[0]:
                w2_block += blk
        self.assertNotIn("Function.globals", w2_block, cold_dump)

        res2 = script_helper.assert_python_ok(
            "-X", "method_dump=ir", "-c", script,
            __isolated=False,
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_JIT_DUMP="loop_global",
        )
        loop_dump = res2.err.decode()
        self.assertIn("loop_global", loop_dump)
        self.assertIn("Function.globals", loop_dump)


class TestFix3TraceEnumeratePureInlinedCall(unittest.TestCase):
    """Trace-JIT enumerate_iter_is_unescaped_temp() with pure inlined calls."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_spectral_norm_style_loop_drops_enumerate_result_sync(self):
        script = textwrap.dedent("""\
            def eval_A(i, j):
                ij = i + j
                return 1.0 / ((ij * (ij + 1) >> 1) + i + 1)

            def part_A_times_u(i, u):
                s = 0.0
                for j, u_j in enumerate(u):
                    s += eval_A(i, j) * u_j
                return s

            u = [1.0] * 120
            total = 0.0
            for i in range(40):
                total += part_A_times_u(i, u)
            assert total > 0.0
        """)
        res = script_helper.assert_python_ok(
            "-X", "jit=on", "-X", "trace=always", "-X", "trace_dump=full",
            "-c", script,
        )
        dump = res.out.decode() + res.err.decode()
        self.assertIn("part_A_times_u", dump)
        fn_idx = dump.index("part_A_times_u")
        after_fn = dump[fn_idx:]
        self.assertIn("trace.Loop", after_fn)
        # Pre-loop must prove unescaped enumerate with obj.PairIdle, and the
        # loop body after trace.Loop must have ZERO Enumerate.result / Tuple.hash
        # sync instructions!
        loop_idx = after_fn.index("trace.Loop")
        pre_loop = after_fn[:loop_idx]
        post_loop = after_fn[loop_idx:]
        # Stop at next trace header if another trace was dumped afterward.
        next_trace = post_loop.find("pytrace-log")
        if next_trace != -1:
            post_loop = post_loop[:next_trace]
        self.assertIn("obj.PairIdle", pre_loop)
        self.assertNotIn("Enumerate.result", post_loop)
        self.assertNotIn("Tuple.hash", post_loop)

    def test_enumerate_pure_call_and_escaped_enumerate_soundness_all_modes(self):
        # Verifies both: (a) pure inlined call inside enumerate produces exact
        # results, and (b) monkey-patched/escaped enumerate + tuple hash reset
        # remain 100% sound across all modes.
        source = textwrap.dedent("""\
            import builtins

            def eval_A(i, j):
                ij = i + j
                return 1.0 / (ij * (ij + 1) / 2 + i + 1)

            def part_A_times_u(i, u):
                s = 0.0
                for j, u_j in enumerate(u):
                    s += eval_A(i, j) * u_j
                return s

            u = [1.0 + 0.1 * k for k in range(40)]
            got1 = round(sum(part_A_times_u(i, u) for i in range(15)), 10)

            # Escaped enumerate iterator via monkey-patched builtin + hash check
            saved = []
            orig_enum = builtins.enumerate

            def escaping_enum(seq):
                it = orig_enum(seq)
                saved.append(it)
                return it

            def run_escaped(xs):
                seen_hashes = []
                for idx, val in enumerate(xs):
                    pair = (idx, val)
                    seen_hashes.append(hash(pair))
                return seen_hashes

            # First warm up with real enumerate, then swap to escaping_enum
            h0 = run_escaped([10, 20, 30, 40])
            for _ in range(30):
                assert run_escaped([10, 20, 30, 40]) == h0
            builtins.enumerate = escaping_enum
            try:
                h1 = run_escaped([10, 20, 30, 40])
                assert h1 == h0
                assert len(saved) == 1
            finally:
                builtins.enumerate = orig_enum

            # Also verify hash invalidation on reused en_result tuple when
            # enumerate iterator itself is observed externally.
            def run_shared_it(xs):
                it = enumerate(xs)
                hashes = []
                for pair in it:
                    hashes.append(hash(pair))
                return hashes

            expected_h = [hash((0, "a")), hash((1, "b")), hash((2, "c")), hash((3, "d"))]
            for _ in range(40):
                assert run_shared_it(["a", "b", "c", "d"]) == expected_h

            print(got1, len(h1))
        """)
        out = _check_all_modes(self, source)
        self.assertTrue(out.strip().endswith(" 4"))


class TestFix4MjBlkEraseInsHygiene(unittest.TestCase):
    """Pit-of-success _PyMethodCfg_BeginRewrite() wires mj_block_rw_ops mark_dirty."""

    def test_mj_blk_erase_ins_helper_and_pass_callers(self):
        cfg_c = (REPO_ROOT / "Python/jit/method/passes/cfg.c").read_text()
        m = re.search(
            r"_PyMethodCfg_BeginRewrite\(MJMethod \*m,\s*JitBlockId bid,\s*JitRwMode mode\)\s*\{(.*?)\n\}",
            cfg_c,
            re.DOTALL,
        )
        self.assertIsNotNone(m, "_PyMethodCfg_BeginRewrite helper missing from passes/cfg.c")
        self.assertIn("&mj_block_rw_ops", m.group(1))
        self.assertIn("b->ir_dirty = 1", cfg_c)
        self.assertNotIn("mj_erase_ins(", cfg_c)

        for rel in (
            "Python/jit/method/passes/fwd_slots.c",
            "Python/jit/method/passes/late_cleanup.c",
            "Python/jit/method/passes/mask_fusion.c",
            "Python/jit/method/passes/retire_inline.c",
            "Python/jit/method/passes/sink_copies.c",
        ):
            src = (REPO_ROOT / rel).read_text()
            self.assertIn("_PyJitRw_Erase(", src, f"{rel} should use _PyJitRw_Erase")
            self.assertNotIn("mj_erase_ins(", src, f"{rel} still calls raw mj_erase_ins")
            self.assertNotIn("_PyMethodCfg_EraseIns(", src, f"{rel} still calls removed _PyMethodCfg_EraseIns")


if __name__ == "__main__":
    unittest.main()
