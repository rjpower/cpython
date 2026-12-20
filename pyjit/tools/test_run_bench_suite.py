#!/usr/bin/env python3
"""Unit and integration tests for pyjit/tools/run_bench_suite.py and local-main Docker plumbing."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parents[1]
BENCH_PORTS_DIR = REPO_ROOT / "pyjit" / "ports" / "benchmarks"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import run_bench_suite as rbs  # noqa: E402


VALID_DIGEST_A = "a" * 64
VALID_DIGEST_B = "b" * 64


def _sample_pyperf_json() -> dict:
    return {
        "version": "1.0",
        "metadata": {"performance_version": "1.14.0", "perf_version": "2.10.0"},
        "benchmarks": [
            {
                "metadata": {"name": "nbody"},
                "runs": [{"values": [0.100, 0.102, 0.098]}],
            },
            {
                "metadata": {"name": "spectral_norm"},
                "runs": [{"values": [0.200, 0.204, 0.196]}],
            },
        ],
    }


def _sample_apps16_json(scale: float = 1.0) -> dict:
    return {
        "build": "/fake/build",
        "mode": "off",
        "cpu": 15,
        "results": {
            "django_template": {"id": "django_template", "median": 0.050 * scale},
            "mako": {"id": "mako", "median": 0.040 * scale},
        },
    }


def _sample_real8_upstream(digest: str = VALID_DIGEST_A) -> dict:
    return {
        "suite": "real8",
        "role": "upstream",
        "upstream_mode": "main",
        "summary": [
            {
                "benchmark": "api_json_validation",
                "digest": digest,
                "ops_unit": "req/s",
                "baseline_median_s": 2.0,
                "upstream_main_median_s": 2.0,
                "baseline_ops_s": 7500.0,
                "baseline_rss_mb": 180.0,
                "stages": {"python_rules": {"baseline_s": 1.2, "upstream_main_s": 1.2}},
            }
        ],
        "raw_runs": {"api_json_validation": {"upstream_main": [{"digest": digest, "median_s": 2.0}]}},
    }


def _sample_real8_pyjit(digest: str = VALID_DIGEST_A) -> dict:
    return {
        "suite": "real8",
        "role": "pyjit",
        "upstream_mode": "main",
        "summary": [
            {
                "benchmark": "api_json_validation",
                "digest": digest,
                "digest_match": True,
                "ops_unit": "req/s",
                "pyjit_trace_on_median_s": 1.25,
                "pyjit_trace_off_median_s": 1.30,
                "pyjit_trace_on_ops_s": 12000.0,
                "pyjit_trace_on_rss_mb": 210.0,
                "pyjit_trace_off_rss_mb": 208.0,
                "stages": {"python_rules": {"pyjit_trace_on_s": 0.6, "pyjit_trace_off_s": 0.62}},
            }
        ],
        "raw_runs": {
            "api_json_validation": {
                "pyjit_trace_on": [{"digest": digest, "median_s": 1.25}],
                "pyjit_trace_off": [{"digest": digest, "median_s": 1.30}],
            }
        },
    }


class TestCacheKeyAndFingerprints(unittest.TestCase):
    def test_cache_key_stability_and_sensitivity(self) -> None:
        base = dict(
            suite="real8",
            role="upstream",
            git_sha="3a440b6569500000000000000000000000000000",
            build_fingerprint="bfp-1",
            suite_script_sha256="script-1",
            cpu_pin="15",
            suite_params={"repeats": 3},
        )
        k1, s1 = rbs.compute_cache_key(**base)
        k2, s2 = rbs.compute_cache_key(**base)
        self.assertEqual(k1, k2)
        self.assertEqual(s1, k1[:12])
        self.assertEqual(len(k1), 64)

        # Changing any single dimension must invalidate the cache key
        for field_name, alt_val in [
            ("suite", "showcase"),
            ("role", "pyjit"),
            ("git_sha", "45b8fd13da600000000000000000000000000000"),
            ("build_fingerprint", "bfp-2"),
            ("suite_script_sha256", "script-2"),
            ("cpu_pin", "7"),
            ("suite_params", {"repeats": 5}),
        ]:
            mod = dict(base)
            mod[field_name] = alt_val
            km, _ = rbs.compute_cache_key(**mod)
            self.assertNotEqual(k1, km, f"Cache key did not change when mutating {field_name}")

    def test_config_args_canonicalization_ignores_ephemeral_paths(self) -> None:
        args_a = (
            "'--prefix=/tmp/prefix-a' 'CC=clang-21' 'CXX=clang++-21' "
            "'LDFLAGS=-fuse-ld=lld-21' '--enable-optimizations' '--with-lto=full' "
            "'--enable-bolt' '--with-mimalloc' '--with-tail-call-interp' "
            "'LIBMPDEC_CFLAGS=-I/some/path/a' 'BOLT_APPLY_FLAGS=-reorder-blocks=ext-tsp -hugify'"
        )
        args_b = (
            "'--prefix=/opt/upstream-main' 'CC=clang-21' 'CXX=clang++-21' "
            "'LDFLAGS=-fuse-ld=lld-21' '--enable-optimizations' '--with-lto=full' "
            "'--enable-bolt' '--with-mimalloc' '--with-tail-call-interp' "
            "'LIBMPDEC_CFLAGS=-I/different/path/b' 'BOLT_APPLY_FLAGS=-reorder-blocks=ext-tsp -hugify'"
        )
        args_c = args_b.replace("--with-lto=full", "--with-lto=thin")
        ca = rbs.canonicalize_config_args(args_a, "upstream")
        cb = rbs.canonicalize_config_args(args_b, "upstream")
        cc = rbs.canonicalize_config_args(args_c, "upstream")
        self.assertEqual(ca, cb)
        self.assertNotEqual(ca, cc)
        self.assertTrue(ca["bolt_hugify"])

    def test_suite_script_fingerprint_detects_script_edit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ho = Path(td)
            run_py = ho / "run.py"
            run_py.write_text("print('v1')\n", encoding="utf-8")
            h1, _ = rbs.compute_suite_script_fingerprint("apps16", ho_dir=ho)
            run_py.write_text("print('v2')\n", encoding="utf-8")
            h2, _ = rbs.compute_suite_script_fingerprint("apps16", ho_dir=ho)
            self.assertNotEqual(h1, h2)


class TestAtomicCacheAndValidation(unittest.TestCase):
    def test_atomic_commit_lookup_and_corruption_detection(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache_dir = root / "cache"
            src = root / "src_results.json"
            src.write_text(json.dumps(_sample_real8_upstream(VALID_DIGEST_A)), encoding="utf-8")

            cap_src = root / "cap_src"
            cap_src.mkdir()
            (cap_src / "asm_index.json").write_text(json.dumps({"schema_version": 2, "total": 1}), encoding="utf-8")

            key = "f" * 64
            edir = rbs.cache_entry_dir(cache_dir, "real8", "upstream", "3a440b65695", key[:12])
            prov = {"cache_key": key, "key12": key[:12], "suite": "real8", "role": "upstream"}

            committed = rbs.atomic_commit_cache_entry(
                entry_dir=edir,
                results_src=src,
                provenance=prov,
                suite="real8",
                capture_src=cap_src,
            )
            self.assertEqual(committed["output_digests"], {"api_json_validation": VALID_DIGEST_A})
            self.assertEqual(committed["capture_status"], "captured")
            self.assertTrue((edir / "capture" / "asm_index.json").is_file())

            # Zero leftover staging directories
            siblings = [p.name for p in edir.parent.iterdir()]
            self.assertEqual(siblings, [edir.name])

            # Valid cache hit
            hit, loaded_prov, reason = rbs.lookup_cache_entry(edir, key)
            self.assertTrue(hit)
            self.assertEqual(reason, "ok")
            self.assertEqual(loaded_prov["results_sha256"], rbs.sha256_file(edir / "results.json"))

            # Wrong key -> MISS
            hit_wrong, _, reason_wrong = rbs.lookup_cache_entry(edir, "0" * 64)
            self.assertFalse(hit_wrong)
            self.assertEqual(reason_wrong, "cache_key_mismatch")

            # Tampered results.json -> MISS
            (edir / "results.json").write_text(json.dumps(_sample_real8_upstream(VALID_DIGEST_B)), encoding="utf-8")
            hit_corrupt, _, reason_corrupt = rbs.lookup_cache_entry(edir, key)
            self.assertFalse(hit_corrupt)
            self.assertEqual(reason_corrupt, "results_sha256_mismatch")

            # Force overwrite atomically replaces corrupted entry without leaving .tmp/.old dirs
            src2 = root / "src_results2.json"
            src2.write_text(json.dumps(_sample_real8_upstream(VALID_DIGEST_B)), encoding="utf-8")
            rbs.atomic_commit_cache_entry(entry_dir=edir, results_src=src2, provenance=prov, suite="real8")
            hit2, prov2, _ = rbs.lookup_cache_entry(edir, key)
            self.assertTrue(hit2)
            self.assertEqual(prov2["output_digests"]["api_json_validation"], VALID_DIGEST_B)
            self.assertEqual([p.name for p in edir.parent.iterdir()], [edir.name])

    def test_invalid_digest_rejected(self) -> None:
        bad = _sample_real8_upstream("not-a-sha256")
        with self.assertRaises(ValueError):
            rbs.validate_suite_results("real8", bad)

    def test_cross_role_digest_verification(self) -> None:
        u_prov = {"git_sha": "a" * 40, "short_sha": "aaaaaaaaaaa", "cache_key": "1" * 64}
        p_prov = {"git_sha": "b" * 40, "short_sha": "bbbbbbbbbbb", "cache_key": "2" * 64}

        merged = rbs.merge_suite_comparison(
            "real8",
            _sample_real8_upstream(VALID_DIGEST_A),
            _sample_real8_pyjit(VALID_DIGEST_A),
            u_prov,
            p_prov,
        )
        self.assertEqual(merged["digests_verified"], "1/1")
        self.assertAlmostEqual(merged["geomean_speedup_trace_on"], 2.0 / 1.25, places=4)
        self.assertAlmostEqual(merged["summary"][0]["stages"]["python_rules"]["speedup_trace_on"], 2.0, places=3)

        with self.assertRaises(RuntimeError) as ctx:
            rbs.merge_suite_comparison(
                "real8",
                _sample_real8_upstream(VALID_DIGEST_A),
                _sample_real8_pyjit(VALID_DIGEST_B),
                u_prov,
                p_prov,
            )
        self.assertIn("CROSS-ROLE DIGEST MISMATCH", str(ctx.exception))


class TestEndToEndCacheWorkflow(unittest.TestCase):
    def _make_fake_env(self, root: Path) -> dict[str, Path]:
        cache_dir = root / "cache"
        ho_dir = root / "ho"
        ho_dir.mkdir()
        (ho_dir / "run.py").write_text("# fake ho runner\n", encoding="utf-8")
        seed_dir = root / "seed"
        seed_dir.mkdir()
        (seed_dir / "iter30_pyperformance_main_bolt.json").write_text(
            json.dumps(_sample_pyperf_json()), encoding="utf-8"
        )
        (seed_dir / "iter20_16_main_bolt.json").write_text(
            json.dumps(_sample_apps16_json(1.0)), encoding="utf-8"
        )
        out_dir = root / "out"
        return {"cache_dir": cache_dir, "ho_dir": ho_dir, "seed_dir": seed_dir, "out_dir": out_dir}

    def test_seed_existing_then_hit_and_miss_on_sha_change(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env = self._make_fake_env(root)
            up_sha = "3a440b6569500000000000000000000000000001"
            pj_sha_v1 = "45b8fd13da600000000000000000000000000001"
            pj_sha_v2 = "9999999999900000000000000000000000000002"

            current_pj_sha = {"val": pj_sha_v1}
            run_calls: list[tuple[str, str]] = []
            cap_calls: list[str] = []

            def fake_git_info(repo: Path) -> dict:
                if "upstream" in str(repo):
                    return {"repo": str(repo), "git_sha": up_sha, "short_sha": up_sha[:11], "branch": "main", "dirty": False}
                sha = current_pj_sha["val"]
                return {"repo": str(repo), "git_sha": sha, "short_sha": sha[:11], "branch": "weaver/python-jit", "dirty": False}

            def fake_probe(py_bin: Path) -> dict:
                if "upstream" in str(py_bin):
                    return {
                        "exists": True,
                        "path": str(py_bin),
                        "binary_sha": up_sha[:11],
                        "sys_git": ["CPython", "heads/main", up_sha[:11]],
                        "sys_version": "3.16.0a1+dev",
                        "config_args": "'CC=clang-21' '--enable-optimizations' '--with-lto=full' '--enable-bolt' '--with-mimalloc' '--with-tail-call-interp'",
                    }
                sha = current_pj_sha["val"]
                return {
                    "exists": True,
                    "path": str(py_bin),
                    "binary_sha": sha[:11],
                    "sys_git": ["CPython", "weaver/python-jit", sha[:11]],
                    "sys_version": "3.16.0a1+dev",
                    "config_args": "'CC=clang-21' '--enable-optimizations' '--with-lto=full' '--enable-bolt' '--with-mimalloc' '--with-shapes'",
                }

            def fake_run_apps16(*, role: str, out_json: Path, **_kw) -> None:
                run_calls.append(("apps16", role))
                scale = 0.5 if role == "pyjit" else 1.0
                out_json.write_text(json.dumps(_sample_apps16_json(scale)), encoding="utf-8")

            def fake_capture(*, suite: str, out_capture_dir: Path, **_kw) -> None:
                cap_calls.append(suite)
                out_capture_dir.mkdir(parents=True, exist_ok=True)
                (out_capture_dir / "asm_index.json").write_text(json.dumps({"schema_version": 2, "total": 2}), encoding="utf-8")

            common_argv = [
                "--upstream-repo", str(root / "upstream-repo"),
                "--target-repo", str(root / "target-repo"),
                "--upstream-bin", str(root / "upstream-bin"),
                "--target-bin", str(root / "target-bin"),
                "--ho-dir", str(env["ho_dir"]),
                "--cache-dir", str(env["cache_dir"]),
                "--seed-dir", str(env["seed_dir"]),
                "--output-dir", str(env["out_dir"]),
                "--cpu", "15",
            ]

            with (
                mock.patch.object(rbs, "git_info", side_effect=fake_git_info),
                mock.patch.object(rbs, "probe_python_binary", side_effect=fake_probe),
                mock.patch.object(rbs, "docker_image_exists", return_value=False),
                mock.patch.object(rbs, "run_apps16_suite", side_effect=fake_run_apps16),
                mock.patch.object(rbs, "run_v4_capture", side_effect=fake_capture),
            ):
                # 1. Seed frozen local-main baselines (pyperformance + apps16 only)
                rc = rbs.main([*common_argv, "--seed-existing"])
                self.assertEqual(rc, 0)

                # Dry-run across all 4 suites: upstream pyperformance + apps16 HIT, real8 + showcase MISS!
                plan_path = root / "plan.json"
                rc = rbs.main([*common_argv, "--suites", "all", "--dry-run", "--plan-json", str(plan_path)])
                self.assertEqual(rc, 0)
                plan_data = json.loads(plan_path.read_text(encoding="utf-8"))
                status_map = {(t["suite"], t["role"]): t["cache_status"] for t in plan_data["tasks"]}
                self.assertEqual(status_map[("pyperformance", "upstream")], "HIT")
                self.assertEqual(status_map[("apps16", "upstream")], "HIT")
                self.assertEqual(status_map[("real8", "upstream")], "MISS")
                self.assertEqual(status_map[("showcase", "upstream")], "MISS")

                # 2. Execute apps16 (both roles) with --capture-asm:
                # upstream is CACHE HIT (skipped!), pyjit is CACHE MISS (runs + captures!)
                rc = rbs.main([*common_argv, "--suites", "apps16", "--capture-asm"])
                self.assertEqual(rc, 0)
                self.assertEqual(run_calls, [("apps16", "pyjit")])
                self.assertEqual(cap_calls, ["apps16"])
                cmp_file = env["out_dir"] / "comparison_apps16.json"
                self.assertTrue(cmp_file.is_file())
                cmp_data = json.loads(cmp_file.read_text(encoding="utf-8"))
                self.assertAlmostEqual(cmp_data["geomean"], 2.0, places=4)

                # 3. Second run with same SHAs: BOTH roles are CACHE HIT -> zero runners invoked!
                run_calls.clear()
                cap_calls.clear()
                rc = rbs.main([*common_argv, "--suites", "apps16", "--capture-asm"])
                self.assertEqual(rc, 0)
                self.assertEqual(run_calls, [])
                self.assertEqual(cap_calls, [])

                # 4. Advance PyJIT SHA -> upstream STILL HIT, pyjit MISS -> reruns pyjit + capture!
                current_pj_sha["val"] = pj_sha_v2
                rc = rbs.main([*common_argv, "--suites", "apps16", "--capture-asm"])
                self.assertEqual(rc, 0)
                self.assertEqual(run_calls, [("apps16", "pyjit")])
                self.assertEqual(cap_calls, ["apps16"])

                # 5. Edit apps16 harness script -> BOTH roles become CACHE MISS!
                (env["ho_dir"] / "run.py").write_text("# modified harness v2\n", encoding="utf-8")
                run_calls.clear()
                rc = rbs.main([*common_argv, "--suites", "apps16"])
                self.assertEqual(rc, 0)
                self.assertEqual(run_calls, [("apps16", "upstream"), ("apps16", "pyjit")])


class TestRealWorkspaceDryRunAndDockerfiles(unittest.TestCase):
    def test_real_workspace_dry_run_all_four_suites(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            plan_path = Path(td) / "real_plan.json"
            cache_dir = Path(td) / "ephemeral_cache"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "run_bench_suite.py"),
                    "--suites", "all",
                    "--cache-dir", str(cache_dir),
                    "--capture-asm",
                    "--dry-run",
                    "--plan-json", str(plan_path),
                ],
                text=True,
                capture_output=True,
                timeout=30,
                check=True,
            )
            self.assertIn("DRY-RUN PLAN", proc.stdout)
            plan = json.loads(plan_path.read_text(encoding="utf-8"))
            self.assertEqual(len(plan["tasks"]), 8)
            self.assertFalse(cache_dir.exists(), "--dry-run must never create cache directory")
            suites_seen = {t["suite"] for t in plan["tasks"]}
            self.assertEqual(suites_seen, set(rbs.ALL_SUITES))

    def test_local_main_dockerfiles_and_runners_valid(self) -> None:
        for df_name in (
            "Dockerfile.upstream-main",
            "Dockerfile.bench-base-main",
            "Dockerfile.bench-fortran-main",
        ):
            p = BENCH_PORTS_DIR / df_name
            self.assertTrue(p.is_file(), f"Missing {p}")
            text = p.read_text(encoding="utf-8")
            self.assertIn("FROM ", text)
            self.assertIn("/opt/upstream-main", text)

        for b in rbs.REAL8_BENCHMARKS:
            df = BENCH_PORTS_DIR / b / "Dockerfile"
            text = df.read_text(encoding="utf-8")
            self.assertIn("ARG BENCH_BASE_IMAGE=", text, f"{df} missing BENCH_BASE_IMAGE")
            self.assertIn("ARG UPSTREAM_PYTHON=/opt/upstream-main/bin/python3.16", text, f"{df} missing UPSTREAM_PYTHON")
            self.assertIn("ARG UPSTREAM_VENV_PREF=system", text, f"{df} missing UPSTREAM_VENV_PREF")

        for script in (
            BENCH_PORTS_DIR / "run_benchmarks.py",
            BENCH_PORTS_DIR / "jit_showcase" / "run_showcase.py",
            TOOLS_DIR / "run_bench_suite.py",
        ):
            res = subprocess.run(
                [sys.executable, str(script), "--help"],
                text=True,
                capture_output=True,
                timeout=15,
                check=True,
            )
            self.assertTrue(res.stdout.strip())


class TestAbiIsolationAndCoverageFailClosed(unittest.TestCase):
    def test_build_pyperformance_env_isolates_pip_cache_and_inherits_pip_vars(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache_dir = root / "bench-cache"
            wh = root / "wheelhouse"
            wh.mkdir()

            pj_env, pj_inherit = rbs.build_pyperformance_env(
                role="pyjit",
                soabi="boilvalrc3-316-x86_64-linux-gnu",
                cache_dir=cache_dir,
                wheelhouse=wh,
                base_env={"PATH": "/usr/bin", "HOME": "/tmp", "PYTHONPATH": "/stale"},
            )
            up_env, up_inherit = rbs.build_pyperformance_env(
                role="upstream",
                soabi="cpython-316-x86_64-linux-gnu",
                cache_dir=cache_dir,
                wheelhouse=wh,
                base_env={"PATH": "/usr/bin", "HOME": "/tmp", "PYTHONPATH": "/stale"},
            )

            self.assertNotIn("PYTHONPATH", pj_env)
            self.assertEqual(pj_env["PIP_CACHE_DIR"], str(cache_dir / "pip-cache" / "boilvalrc3-316-x86_64-linux-gnu"))
            self.assertEqual(up_env["PIP_CACHE_DIR"], str(cache_dir / "pip-cache" / "cpython-316-x86_64-linux-gnu"))
            self.assertNotEqual(pj_env["PIP_CACHE_DIR"], up_env["PIP_CACHE_DIR"])
            self.assertEqual(pj_env["PIP_NO_CACHE_DIR"], "1")
            self.assertEqual(up_env["PIP_NO_CACHE_DIR"], "1")
            self.assertEqual(pj_env["COVERAGE_TEST_TRACER"], "c")
            self.assertEqual(pj_env["PIP_FIND_LINKS"], str(wh))
            self.assertNotIn("PIP_FIND_LINKS", up_env)

            # Critical: pyperformance strips env vars absent from --inherit-environ!
            for var in ("PIP_CACHE_DIR", "PIP_NO_CACHE_DIR", "PIP_FIND_LINKS", "COVERAGE_TEST_TRACER"):
                self.assertIn(var, pj_inherit)
            for var in ("PIP_CACHE_DIR", "PIP_NO_CACHE_DIR", "COVERAGE_TEST_TRACER"):
                self.assertIn(var, up_inherit)
            self.assertNotIn("PIP_FIND_LINKS", up_inherit)

    def test_verify_coverage_ctracer_pass_and_fail_closed_cases(self) -> None:
        fake_py = Path("/fake/venv/bin/python")
        good_payload = {
            "version": "7.3.2",
            "tracer_file": "/fake/venv/lib/python3.16/site-packages/coverage/tracer.boilvalrc3-316-x86_64-linux-gnu.so",
            "ctracer": "<class 'coverage.CTracer'>",
            "has_ctracer": True,
            "ext_suffix": ".boilvalrc3-316-x86_64-linux-gnu.so",
            "soabi": "boilvalrc3-316-x86_64-linux-gnu",
        }
        with mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess(
                args=[str(fake_py)], returncode=0, stdout=json.dumps(good_payload) + "\n", stderr=""
            ),
        ):
            info = rbs.verify_coverage_ctracer(fake_py, expected_ext_suffix=".boilvalrc3-316-x86_64-linux-gnu.so")
            self.assertEqual(info["version"], "7.3.2")
            self.assertTrue(info["has_ctracer"])

        # Case 1: import coverage.tracer fails (ModuleNotFoundError / COVERAGE_TEST_TRACER=c exit)
        with mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess(
                args=[str(fake_py)], returncode=1, stdout="", stderr="ModuleNotFoundError: No module named 'coverage.tracer'"
            ),
        ):
            with self.assertRaises(RuntimeError) as ctx:
                rbs.verify_coverage_ctracer(fake_py, expected_ext_suffix=".boilvalrc3-316-x86_64-linux-gnu.so")
            self.assertIn("PyTracer fallback is forbidden", str(ctx.exception))

        # Case 2: CTracer is None / HAS_CTRACER=False
        pytracer_payload = dict(good_payload, ctracer=None, has_ctracer=False)
        with mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess(
                args=[str(fake_py)], returncode=0, stdout=json.dumps(pytracer_payload) + "\n", stderr=""
            ),
        ):
            with self.assertRaises(RuntimeError) as ctx:
                rbs.verify_coverage_ctracer(fake_py, expected_ext_suffix=".boilvalrc3-316-x86_64-linux-gnu.so")
            self.assertIn("CTracer is None", str(ctx.exception))

        # Case 3: Stock CPython .so suffix loaded instead of PyJIT EXT_SUFFIX
        wrong_abi_payload = dict(
            good_payload,
            tracer_file="/fake/venv/lib/python3.16/site-packages/coverage/tracer.cpython-316-x86_64-linux-gnu.so",
        )
        with mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess(
                args=[str(fake_py)], returncode=0, stdout=json.dumps(wrong_abi_payload) + "\n", stderr=""
            ),
        ):
            with self.assertRaises(RuntimeError) as ctx:
                rbs.verify_coverage_ctracer(fake_py, expected_ext_suffix=".boilvalrc3-316-x86_64-linux-gnu.so")
            self.assertIn("does not match expected EXT_SUFFIX", str(ctx.exception))

    def test_run_pyperformance_suite_invokes_fail_closed_coverage_check(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            wh = root / "wheelhouse"
            wh.mkdir()
            cache_dir = root / "cache"
            venv_root = cache_dir / "_pyperf_venvs" / "pyjit-abc"
            out_json = root / "results.json"
            log_path = root / "run.log"

            seen_ensure: list[dict] = []
            seen_cmds: list[tuple[list[str], dict[str, str]]] = []

            def fake_list(*_args, **_kwargs):
                return subprocess.CompletedProcess(args=["pyperformance", "list"], returncode=0, stdout="- coverage\n- nbody\n", stderr="")

            def fake_ensure(**kwargs):
                seen_ensure.append(kwargs)
                return {"version": "7.3.2", "tracer_file": "/v/tracer.boilvalrc3-316-x86_64-linux-gnu.so", "has_ctracer": True}

            def fake_run_scoped(cmd, **kwargs):
                seen_cmds.append((cmd, kwargs.get("env") or {}))
                out_json.write_text(json.dumps(_sample_pyperf_json()), encoding="utf-8")
                return subprocess.CompletedProcess(args=cmd, returncode=0)

            with (
                mock.patch.object(subprocess, "run", side_effect=fake_list),
                mock.patch.object(
                    rbs,
                    "probe_python_binary",
                    return_value={
                        "exists": True,
                        "soabi": "boilvalrc3-316-x86_64-linux-gnu",
                        "ext_suffix": ".boilvalrc3-316-x86_64-linux-gnu.so",
                    },
                ),
                mock.patch.object(rbs, "ensure_pyperformance_coverage_ctracer", side_effect=fake_ensure),
                mock.patch.object(rbs, "run_scoped_cmd", side_effect=fake_run_scoped),
            ):
                rbs.run_pyperformance_suite(
                    role="pyjit",
                    python_bin=Path("/fake/tj95-bolt/python"),
                    cpu="15",
                    batch_size=10,
                    per_bench_timeout=60,
                    wheelhouse=wh,
                    venv_root=venv_root,
                    out_json=out_json,
                    log_path=log_path,
                    cache_dir=cache_dir,
                )

            self.assertEqual(len(seen_ensure), 1)
            self.assertEqual(seen_ensure[0]["ext_suffix"], ".boilvalrc3-316-x86_64-linux-gnu.so")
            self.assertEqual(len(seen_cmds), 1)
            cmd, env = seen_cmds[0]
            inherit_idx = cmd.index("--inherit-environ")
            inherited = set(cmd[inherit_idx + 1].split(","))
            self.assertTrue({"PIP_CACHE_DIR", "PIP_NO_CACHE_DIR", "PIP_FIND_LINKS", "COVERAGE_TEST_TRACER"}.issubset(inherited))
            self.assertEqual(env["PIP_FIND_LINKS"], str(wh))
            self.assertTrue(env["PIP_CACHE_DIR"].endswith("/pip-cache/boilvalrc3-316-x86_64-linux-gnu"))

    def test_build_ports_coverage_732_recipe_and_abi_isolated_caches(self) -> None:
        ports_dir = REPO_ROOT / "pyjit" / "ports"
        if str(ports_dir) not in sys.path:
            sys.path.insert(0, str(ports_dir))
        import build_ports as bp

        recipes = bp.load_recipes()
        self.assertIn("coverage", recipes)
        self.assertIn("coverage-7.3.2", recipes)
        _, cov_old = recipes["coverage-7.3.2"]
        _, cov_new = recipes["coverage"]
        self.assertEqual(cov_old["port"]["version"], "7.3.2")
        self.assertEqual(bp.recipe_dist_name(cov_old), "coverage")
        self.assertEqual(bp.recipe_dist_name(cov_new), "coverage")
        self.assertTrue(cov_old["build"].get("compat_header"))
        self.assertEqual(cov_old["build"].get("patches"), [])

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            env_a = bp.abi_isolated_cache_env({}, work_dir=work, soabi="boilvalrc3-316-x86_64-linux-gnu")
            env_b = bp.abi_isolated_cache_env({}, work_dir=work, soabi="cpython-316-x86_64-linux-gnu")
            self.assertNotEqual(env_a["PIP_CACHE_DIR"], env_b["PIP_CACHE_DIR"])
            self.assertNotEqual(env_a["UV_CACHE_DIR"], env_b["UV_CACHE_DIR"])
            self.assertTrue(Path(env_a["PIP_CACHE_DIR"]).is_dir())
            self.assertTrue(Path(env_a["UV_CACHE_DIR"]).is_dir())


if __name__ == "__main__":
    unittest.main()
