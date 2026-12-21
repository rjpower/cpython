#!/usr/bin/env python3
"""Unit tests for pyjit/tools/run_stdlib_sweep.py."""

from __future__ import annotations

import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import run_stdlib_sweep as sweep  # noqa: E402


class PartitionCasesTests(unittest.TestCase):
    def test_empty_and_single_shard(self):
        self.assertEqual(sweep.partition_cases_into_shards([], 4), [])
        cases = ["test.test_x.A.test_1", "test.test_x.A.test_2"]
        self.assertEqual(sweep.partition_cases_into_shards(cases, 1), [cases])

    def test_deduplicates_preserving_order(self):
        cases = [
            "test.test_a.Cls.test_1",
            "test.test_a.Cls.test_1",
            "test.test_a.Cls.test_2",
        ]
        shards = sweep.partition_cases_into_shards(cases, 2)
        flat = [c for s in shards for c in s]
        self.assertEqual(sorted(flat), ["test.test_a.Cls.test_1", "test.test_a.Cls.test_2"])
        self.assertEqual(len(flat), 2)

    def test_bare_doctest_ids_stay_grouped_with_matching_prefix(self):
        # Mirrors real test_json --list-cases output where bare 'json' triggers
        # libregrtest regex fallback matching 'json.encoder.JSONEncoder.encode'.
        cases = [
            "json",
            "json.encoder.JSONEncoder.encode",
            "json",
            "json.encoder.JSONEncoder.encode",
            "test.test_json.test_decode.TestCDecode.test_a",
            "test.test_json.test_decode.TestCDecode.test_b",
            "test.test_json.test_dump.TestCDump.test_c",
            "test.test_json.test_dump.TestCDump.test_d",
            "test.test_json.test_tool.TestTool.test_e",
            "test.test_json.test_tool.TestTool.test_f",
        ]
        shards = sweep.partition_cases_into_shards(cases, 3)
        self.assertEqual(len(shards), 3)
        # Bare 'json' and 'json.encoder.JSONEncoder.encode' MUST be in the same shard.
        bare_shards = [i for i, s in enumerate(shards) if "json" in s]
        self.assertEqual(len(bare_shards), 1)
        self.assertIn("json.encoder.JSONEncoder.encode", shards[bare_shards[0]])
        # No case is dropped or duplicated across shards.
        flat = [c for s in shards for c in s]
        self.assertEqual(len(flat), len(set(flat)))
        self.assertEqual(set(flat), set(cases))

    def test_oversized_single_class_splits_evenly(self):
        # Mirrors test_audit (34 cases in one class AuditTest).
        cases = [f"test.test_audit.AuditTest.test_{i:02d}" for i in range(34)]
        shards = sweep.partition_cases_into_shards(cases, 4)
        self.assertEqual(len(shards), 4)
        sizes = [len(s) for s in shards]
        self.assertLessEqual(max(sizes) - min(sizes), 1)
        self.assertEqual(sum(sizes), 34)
        self.assertEqual(len({c for s in shards for c in s}), 34)

    def test_multi_class_balances_across_shards(self):
        cases = (
            [f"test.test_tarfile.ReadTest.test_{i}" for i in range(20)]
            + [f"test.test_tarfile.WriteTest.test_{i}" for i in range(15)]
            + [f"test.test_tarfile.CommandLineTest.test_{i}" for i in range(8)]
            + [f"test.test_tarfile.LzmaTest.test_{i}" for i in range(7)]
        )
        shards = sweep.partition_cases_into_shards(cases, 4)
        self.assertEqual(len(shards), 4)
        self.assertEqual(sum(len(s) for s in shards), 50)
        self.assertLessEqual(max(len(s) for s in shards) - min(len(s) for s in shards), 1)
        # Every shard gets an even slice of slow CommandLineTest (2 per shard).
        cli_counts = [
            sum(1 for c in s if ".CommandLineTest." in c)
            for s in shards
        ]
        self.assertEqual(cli_counts, [2, 2, 2, 2])


class SelectionAndConfigTests(unittest.TestCase):
    def test_is_pyjit_test_excludes_upstream_iter(self):
        self.assertTrue(sweep.is_pyjit_test("test_method_jit"))
        self.assertTrue(sweep.is_pyjit_test("test_trace_backend"))
        self.assertTrue(sweep.is_pyjit_test("test.test_trace_backend.test_kernel"))
        self.assertTrue(sweep.is_pyjit_test("test_iter46d_mon_index_agen"))
        self.assertTrue(sweep.is_pyjit_test("test_arch_p2a_unified_fence"))
        self.assertTrue(sweep.is_pyjit_test("test_pyvalue_api"))
        self.assertTrue(sweep.is_pyjit_test("test_ir_bind_plan"))
        self.assertTrue(sweep.is_pyjit_test("test_jit"))
        self.assertTrue(sweep.is_pyjit_test("test_rop_generator"))
        self.assertTrue(sweep.is_pyjit_test("test_register_construct"))
        # Upstream stdlib tests must NOT be misclassified as PyJIT-owned.
        self.assertFalse(sweep.is_pyjit_test("test_iter"))
        self.assertFalse(sweep.is_pyjit_test("test_itertools"))
        self.assertFalse(sweep.is_pyjit_test("test_pdb"))
        self.assertFalse(sweep.is_pyjit_test("test_json"))

    def test_profile_fast_includes_pyjit_and_critical_stdlib(self):
        all_tests = [
            "test_trace_backend",
            "test_method_jit",
            "test_iter46a_compile_effort",
            "test_pdb",
            "test_json",
            "test_tkinter",
            "test_iter",
        ]
        fast = sweep.select_tests_for_profile(all_tests, "fast")
        self.assertIn("test_trace_backend", fast)
        self.assertIn("test_method_jit", fast)
        self.assertIn("test_iter46a_compile_effort", fast)
        self.assertIn("test_pdb", fast)
        self.assertIn("test_json", fast)
        self.assertNotIn("test_tkinter", fast)
        self.assertNotIn("test_iter", fast)

    def test_resolve_shard_plan_modes_and_overrides(self):
        selected = ["test_pdb", "test_tarfile", "test_compileall", "test_ast"]
        off_plan = sweep.resolve_shard_plan("off", selected, None, None, False, jobs=8)
        self.assertEqual(set(off_plan), {"test_pdb", "test_tarfile"})
        always_plan = sweep.resolve_shard_plan("always", selected, None, None, False, jobs=8)
        self.assertEqual(set(always_plan), {"test_pdb", "test_tarfile", "test_compileall"})

        # Delta override (+add, -remove)
        delta = sweep.resolve_shard_plan("off", selected, "+test_ast,-test_tarfile", 3, False, jobs=8)
        self.assertEqual(delta, {"test_pdb": 3, "test_ast": 3})

        # Explicit list with per-module counts
        explicit = sweep.resolve_shard_plan("always", selected, "test_pdb:5,test_ast:2", None, False, jobs=8)
        self.assertEqual(explicit, {"test_pdb": 5, "test_ast": 2})

        # --no-shard disables sharding
        self.assertEqual(
            sweep.resolve_shard_plan("always", selected, None, None, True, jobs=8),
            {},
        )

    def test_build_mode_env(self):
        base = {"PATH": "/usr/bin", "PYTHON_TRACE": "always", "PYTHONMALLOC": "malloc"}
        off_env = sweep.build_mode_env("off", malloc_debug=True, base_env=base)
        self.assertEqual(off_env["PYTHON_JIT"], "off")
        self.assertEqual(off_env["PYTHON_TRACE"], "off")
        self.assertEqual(off_env["PYTHONMALLOC"], "debug")

        on_env = sweep.build_mode_env("on", malloc_debug=False, base_env=base)
        self.assertEqual(on_env["PYTHON_JIT"], "on")
        self.assertEqual(on_env["PYTHON_TRACE"], "on")
        self.assertNotIn("PYTHONMALLOC", on_env)

        always_env = sweep.build_mode_env("always", malloc_debug=True, base_env=base)
        self.assertEqual(always_env["PYTHON_JIT"], "always")
        self.assertNotIn("PYTHON_TRACE", always_env)
        self.assertEqual(always_env["PYTHONMALLOC"], "debug")

    def test_scoped_command_always_uses_run_scoped(self):
        cmd = sweep.scoped_command(300, ["/bin/python", "-m", "test", "test_ast"])
        self.assertEqual(cmd[0], str(sweep.RUN_SCOPED_SH))
        self.assertEqual(cmd[1], "300")
        self.assertEqual(cmd[2:], ["/bin/python", "-m", "test", "test_ast"])


class ParserAndBaselineTests(unittest.TestCase):
    def test_parse_duration_text(self):
        self.assertAlmostEqual(sweep.parse_duration_text("45.3 sec"), 45.3)
        self.assertAlmostEqual(sweep.parse_duration_text("2 min 6 sec"), 126.0)
        self.assertAlmostEqual(sweep.parse_duration_text("3 min"), 180.0)
        self.assertAlmostEqual(sweep.parse_duration_text("1 hour 2 min 5 sec"), 3725.0)

    def test_parse_regrtest_output_tracks_running_and_timeouts(self):
        sample = "\n".join([
            "0:01:00 load avg: 4.0 mem: 300 MiB [1/3] test_fast passed",
            "0:02:00 load avg: 4.0 mem: 300 MiB [2/3/1] test_tools failed (2 failures) (36.9 sec) -- running (1): test_pdb (3 min 5 sec)",
            "Timeout (0:03:00)!",
            "Thread 0x00007f (most recent call first):",
            "0:03:05 load avg: 4.0 mem: 300 MiB [3/3/2] test_pdb worker non-zero exit code (Exit code 1)",
        ])
        parsed = sweep.parse_regrtest_output(sample)
        self.assertEqual(parsed["test_fast"].status, "passed")
        self.assertEqual(parsed["test_tools"].status, "failed")
        self.assertAlmostEqual(parsed["test_tools"].duration_s, 36.9)
        self.assertEqual(parsed["test_pdb"].status, "timed_out")
        self.assertTrue(parsed["test_pdb"].timed_out)
        self.assertAlmostEqual(parsed["test_pdb"].duration_s, 185.0)

    def test_known_baseline_classification(self):
        records = {
            "test.test_gdb.test_pretty_print": sweep.TestRecord("test.test_gdb.test_pretty_print", "failed", 10.0),
            "test_embed": sweep.TestRecord("test_embed", "failed", 5.0),
            "test_tools": sweep.TestRecord("test_tools", "failed", 36.0),
            "test_sys": sweep.TestRecord("test_sys", "failed", 120.0),
            "test_ast": sweep.TestRecord("test_ast", "passed", 2.0),
        }
        summary = sweep.summarize_mode_records(
            mode="always",
            records=records,
            wall_s=120.0,
            sharded_phase_s=40.0,
            main_phase_s=80.0,
            malloc_debug=True,
            orphans=[],
            sharded_modules=["test_pdb"],
            prioritized_modules=["test_sys"],
        )
        known_names = [x["test"] for x in summary["known_baseline_failures"]]
        self.assertEqual(
            known_names,
            ["test.test_gdb.test_pretty_print", "test_embed", "test_tools"],
        )
        self.assertEqual(summary["unexpected_failures"], ["test_sys"])

        # Without malloc_debug, test_embed is NOT excused as a malloc-debug baseline.
        summary_no_md = sweep.summarize_mode_records(
            mode="always",
            records=records,
            wall_s=120.0,
            sharded_phase_s=40.0,
            main_phase_s=80.0,
            malloc_debug=False,
            orphans=[],
            sharded_modules=[],
            prioritized_modules=[],
        )
        self.assertIn("test_embed", summary_no_md["unexpected_failures"])

    def test_check_orphan_processes(self):
        ps_sample = "\n".join([
            "  100     1 /sbin/init",
            "  200     1 /tmp/build/python -m test.regrtest --worker-json",
            "  201   200 /tmp/build/python -c pass",
            "  202     1 /usr/bin/python3 -c from multiprocessing.resource_tracker import main",
        ])
        orphans = sweep.check_orphan_processes(Path("/tmp/build/python"), ps_output=ps_sample)
        pids = [o["pid"] for o in orphans]
        self.assertEqual(pids, [200, 202])

    def test_aggregate_shard_results(self):
        r0 = sweep.ShardResult("test_pdb", 0, 2, 50, "passed", 0, 20.0, 100.0, 120.0, False)
        r1 = sweep.ShardResult("test_pdb", 1, 2, 50, "passed", 0, 25.0, 100.0, 125.0, False)
        agg = sweep.aggregate_shard_results("test_pdb", [r1, r0])
        self.assertEqual(agg.status, "passed")
        self.assertAlmostEqual(agg.duration_s, 25.0)
        self.assertTrue(agg.sharded)
        self.assertEqual(len(agg.shards), 2)
        self.assertIn("speedup=1.80x", agg.detail)

    def test_dry_run_writes_json_report(self):
        with tempfile.TemporaryDirectory() as td:
            out_json = Path(td) / "report.json"
            fake_py = Path(sys.executable)
            with mock.patch.object(
                sweep,
                "discover_all_tests",
                return_value=["test_pdb", "test_tarfile", "test_sys", "test_ast"],
            ):
                rc = sweep.main([
                    "--python", str(fake_py),
                    "--modes", "off,always",
                    "--jobs", "4",
                    "--dry-run",
                    "--json-out", str(out_json),
                ])
            self.assertEqual(rc, 0)
            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data["profile"], "full")
            self.assertIn("off", data["modes"])
            self.assertIn("always", data["modes"])
            self.assertEqual(data["modes"]["always"]["shard_plan"], {"test_pdb": 4, "test_tarfile": 4})
            self.assertEqual(data["modes"]["always"]["prioritized"], ["test_sys"])


if __name__ == "__main__":
    unittest.main()
