#!/usr/bin/env python3
"""Unified containerized real-world benchmark runner for PyJIT vs local CPython `main`.

Defaults to comparing PyJIT 3.16 against our exact local CPython `main` git
commit built inside `pyjit-cpython-bolt:latest` with the same Clang 21 +
Full-LTO + PGO + BOLT 21 (-hugify) + mimalloc toolchain. Preserves legacy
`--upstream-mode cpython315` for historical reference runs.

Executes benchmarks sequentially on a pinned quiet CPU core (`--cpuset-cpus=15`)
with minimal-privilege Docker flags, supporting full interleaved runs as well as
split `--upstream-only` / `--pyjit-only` execution for version-keyed caching.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

BENCH_ROOT = Path(__file__).resolve().parent
DEFAULT_UPSTREAM_REPO = Path("/home/power/code/cpython")
DEFAULT_PYJIT_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix"
)
DEFAULT_WHEELHOUSE = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-wheelhouse"
)
DEFAULT_ARROW_CPP_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-work-pyarrow2/container/arrow-cpp-23.0.1-s3-substrait-prefix"
)

ALL_BENCHMARKS = [
    "api_json_validation",
    "orm_sqlite_analytics",
    "template_doc_render",
    "etl_parquet_pipeline",
    "ml_tabular_workflow",
    "nlp_text_protobuf",
    "graph_config_policy",
    "async_greenlet_broker",
]

FORTRAN_BENCHMARKS = {"ml_tabular_workflow"}

SINGLE_THREAD_ENV = {
    "OPENBLAS_NUM_THREADS": "1",
    "OMP_NUM_THREADS": "1",
    "MKL_NUM_THREADS": "1",
    "BLIS_NUM_THREADS": "1",
    "VECLIB_MAXIMUM_THREADS": "1",
    "NUMEXPR_NUM_THREADS": "1",
    "RAYON_NUM_THREADS": "1",
    "POLARS_MAX_THREADS": "1",
    "ARROW_NUM_THREADS": "1",
    "ARROW_IO_THREADS": "1",
}


def upstream_mode_key(upstream_mode: str) -> str:
    return "upstream_main" if upstream_mode == "main" else "cpython_315"


def modes_for(upstream_mode: str) -> list[tuple[str, str, dict[str, str]]]:
    return [
        (upstream_mode_key(upstream_mode), "/opt/upstream-venv/bin/python", {}),
        ("pyjit_trace_on", "/opt/pyjit-venv/bin/python", {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"}),
        ("pyjit_trace_off", "/opt/pyjit-venv/bin/python", {"PYTHON_JIT": "on", "PYTHON_TRACE": "off"}),
    ]


def git_rev_parse(repo: Path, ref: str = "HEAD", short: int | None = None) -> str:
    cmd = ["git", "-C", str(repo), "rev-parse"]
    if short is not None:
        cmd.append(f"--short={short}")
    cmd.append(ref)
    return subprocess.check_output(cmd, text=True, timeout=15).strip()


def docker_image_exists(image_ref: str) -> bool:
    res = subprocess.run(
        ["docker", "image", "inspect", image_ref],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        timeout=15,
    )
    return res.returncode == 0


def run_cmd(cmd: list[str], timeout: int = 1800, capture: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        check=True,
        timeout=timeout,
        text=True,
        capture_output=capture,
    )


def build_upstream_main_image(
    upstream_repo: Path,
    *,
    full_sha: str,
    short_sha: str,
    build_jobs: int = 8,
    force: bool = False,
) -> str:
    image_ref = f"pyjit-upstream-main:{short_sha}"
    if not force and docker_image_exists(image_ref):
        print(f"[build] Reusing cached {image_ref}", flush=True)
        run_cmd(["docker", "tag", image_ref, "pyjit-upstream-main:latest"], timeout=30)
        return image_ref

    print(f"[build] Archiving local main@{short_sha} from {upstream_repo} ...", flush=True)
    with tempfile.TemporaryDirectory(prefix=f"pyjit-upstream-main-{short_sha}-") as tmpdir:
        tarball = Path(tmpdir) / "cpython-main.tar.gz"
        run_cmd(
            [
                "git", "-C", str(upstream_repo),
                "archive", "--format=tar.gz", "--prefix=cpython-main/",
                full_sha, "-o", str(tarball),
            ],
            timeout=120,
        )
        print(
            f"[build] Building {image_ref} (Clang 21 + Full-LTO + PGO + BOLT -hugify, jobs={build_jobs}) ...",
            flush=True,
        )
        run_cmd(
            [
                "docker", "build",
                "-f", str(BENCH_ROOT / "Dockerfile.upstream-main"),
                "--build-arg", f"UPSTREAM_GIT_SHA={full_sha}",
                "--build-arg", f"UPSTREAM_GIT_SHORT={short_sha}",
                "--build-arg", f"BUILD_JOBS={build_jobs}",
                "-t", image_ref,
                "-t", "pyjit-upstream-main:latest",
                tmpdir,
            ],
            timeout=3600,
        )
    return image_ref


def build_base_images(
    upstream_mode: str,
    *,
    upstream_repo: Path,
    full_sha: str,
    short_sha: str,
    compile_jobs: int = 8,
    force_upstream: bool = False,
) -> tuple[str, str]:
    if upstream_mode == "main":
        upstream_img = build_upstream_main_image(
            upstream_repo,
            full_sha=full_sha,
            short_sha=short_sha,
            build_jobs=compile_jobs,
            force=force_upstream,
        )
        base_tag = f"pyjit-bench-base-main:{short_sha}"
        fortran_tag = f"pyjit-bench-fortran-main:{short_sha}"
        print(f"[build] Building {base_tag} ...", flush=True)
        run_cmd(
            [
                "docker", "build",
                "-f", str(BENCH_ROOT / "Dockerfile.bench-base-main"),
                "--build-arg", f"UPSTREAM_MAIN_IMAGE={upstream_img}",
                "-t", base_tag,
                "-t", "pyjit-bench-base-main:latest",
                str(BENCH_ROOT),
            ],
            timeout=600,
        )
        print(f"[build] Building {fortran_tag} ...", flush=True)
        run_cmd(
            [
                "docker", "build",
                "-f", str(BENCH_ROOT / "Dockerfile.bench-fortran-main"),
                "--build-arg", f"BENCH_BASE_MAIN_IMAGE={base_tag}",
                "-t", fortran_tag,
                "-t", "pyjit-bench-fortran-main:latest",
                str(BENCH_ROOT),
            ],
            timeout=600,
        )
        return base_tag, fortran_tag

    print("[build] Building legacy pyjit-bench-base:latest (CPython 3.15.1) ...", flush=True)
    run_cmd(
        [
            "docker", "build",
            "-f", str(BENCH_ROOT / "Dockerfile.bench-base"),
            "-t", "pyjit-bench-base:latest",
            str(BENCH_ROOT),
        ],
        timeout=300,
    )
    print("[build] Building legacy pyjit-bench-fortran:latest (CPython 3.15.1) ...", flush=True)
    run_cmd(
        [
            "docker", "build",
            "-f", str(BENCH_ROOT / "Dockerfile.bench-fortran"),
            "-t", "pyjit-bench-fortran:latest",
            str(BENCH_ROOT),
        ],
        timeout=300,
    )
    return "pyjit-bench-base:latest", "pyjit-bench-fortran:latest"


def build_one_benchmark(
    name: str,
    pyjit_prefix: Path,
    wheelhouse: Path,
    *,
    upstream_mode: str,
    image_tag: str,
    base_image: str,
    fortran_image: str,
    arrow_cpp_prefix: Path | None = None,
) -> tuple[str, float]:
    t0 = time.monotonic()
    bdir = BENCH_ROOT / name
    parent_img = fortran_image if name in FORTRAN_BENCHMARKS else base_image
    if upstream_mode == "main":
        upstream_py = "/opt/upstream-main/bin/python3.16"
        upstream_pref = "system"
    else:
        upstream_py = "3.15.1"
        upstream_pref = "only-managed"

    cmd = [
        "docker", "build",
        "--build-context", f"wheelhouse={wheelhouse}",
        "--build-context", f"pyjit={pyjit_prefix}",
        "--build-arg", f"BENCH_BASE_IMAGE={parent_img}",
        "--build-arg", f"UPSTREAM_PYTHON={upstream_py}",
        "--build-arg", f"UPSTREAM_VENV_PREF={upstream_pref}",
        "--build-arg", f"PYJIT_PREFIX={pyjit_prefix}",
    ]
    if name == "etl_parquet_pipeline":
        if arrow_cpp_prefix is None or not arrow_cpp_prefix.is_dir():
            raise RuntimeError(
                f"Arrow C++ prefix not found at {arrow_cpp_prefix}; pass --arrow-cpp-prefix"
            )
        cmd.extend(["--build-context", f"arrow_cpp={arrow_cpp_prefix}"])

    full_tag = f"pyjit-bench-{name}:{image_tag}"
    cmd.extend(["-t", full_tag])
    if upstream_mode == "main" and image_tag != "main":
        cmd.extend(["-t", f"pyjit-bench-{name}:main"])
    cmd.append(str(bdir))

    res = subprocess.run(cmd, text=True, capture_output=True, timeout=1800)
    if res.returncode != 0:
        raise RuntimeError(
            f"docker build failed for {name} ({full_tag}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return name, time.monotonic() - t0


def build_all(
    benchmarks: list[str],
    pyjit_prefix: Path,
    wheelhouse: Path,
    jobs: int,
    *,
    upstream_mode: str,
    upstream_repo: Path,
    full_sha: str,
    short_sha: str,
    image_tag: str,
    compile_jobs: int = 8,
    force_upstream: bool = False,
    arrow_cpp_prefix: Path | None = None,
) -> None:
    base_img, fortran_img = build_base_images(
        upstream_mode,
        upstream_repo=upstream_repo,
        full_sha=full_sha,
        short_sha=short_sha,
        compile_jobs=compile_jobs,
        force_upstream=force_upstream,
    )
    print(f"[build] Building {len(benchmarks)} benchmark images (tag={image_tag}, jobs={jobs}) ...", flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        futs = {
            ex.submit(
                build_one_benchmark,
                name,
                pyjit_prefix,
                wheelhouse,
                upstream_mode=upstream_mode,
                image_tag=image_tag,
                base_image=base_img,
                fortran_image=fortran_img,
                arrow_cpp_prefix=arrow_cpp_prefix,
            ): name
            for name in benchmarks
        }
        for fut in concurrent.futures.as_completed(futs):
            name, dt = fut.result()
            print(f"  [ok] pyjit-bench-{name}:{image_tag} built in {dt:.1f}s", flush=True)


def run_container_once(
    name: str,
    image_tag: str,
    entrypoint: str,
    env_vars: dict[str, str],
    pyjit_prefix: Path,
    wheelhouse: Path,
    cpu: str,
    extra_args: list[str],
    timeout: int = 120,
) -> dict:
    uid = os.getuid()
    gid = os.getgid()
    merged_env = {**SINGLE_THREAD_ENV, **env_vars}
    cmd = [
        "docker", "run", "--rm",
        "--user", f"{uid}:{gid}",
        "--cap-drop=ALL",
        "--security-opt=no-new-privileges:true",
        f"--cpuset-cpus={cpu}",
        "-v", f"{pyjit_prefix}:{pyjit_prefix}:ro",
        "-v", f"{wheelhouse}:/wheelhouse:ro",
        "-e", "PYTHONHASHSEED=0",
    ]
    for k, v in merged_env.items():
        cmd.extend(["-e", f"{k}={v}"])
    cmd.extend([
        "--entrypoint", entrypoint,
        f"pyjit-bench-{name}:{image_tag}",
        "/bench/bench.py",
        *extra_args,
    ])
    res = subprocess.run(cmd, text=True, capture_output=True, timeout=timeout)
    if res.returncode != 0:
        raise RuntimeError(
            f"Container run failed for {name} ({entrypoint} {env_vars}):\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    lines = [ln.strip() for ln in res.stdout.splitlines() if ln.strip()]
    if not lines:
        raise RuntimeError(f"Empty output from {name}: stderr={res.stderr}")
    return json.loads(lines[-1])


def geomean(vals: list[float]) -> float:
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def main() -> None:
    parser = argparse.ArgumentParser(description="Run PyJIT containerized real-world benchmarks")
    parser.add_argument(
        "--upstream-mode",
        choices=("main", "cpython315"),
        default="main",
        help="Upstream baseline: local CPython `main` BOLT (default) or legacy official 3.15.1",
    )
    parser.add_argument("--upstream-repo", type=Path, default=DEFAULT_UPSTREAM_REPO)
    parser.add_argument("--image-tag", default=None, help="Override Docker image tag (default: main-<sha> or latest)")
    parser.add_argument("--compile-jobs", type=int, default=8, help="Parallel make jobs when building local main")
    parser.add_argument("--force-rebuild-upstream", action="store_true", help="Rebuild pyjit-upstream-main even if cached")
    parser.add_argument("--pyjit-prefix", type=Path, default=DEFAULT_PYJIT_PREFIX)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--arrow-cpp-prefix", type=Path, default=DEFAULT_ARROW_CPP_PREFIX)
    parser.add_argument("--cpu", default="15", help="Pinned CPU for --cpuset-cpus (default: 15)")
    parser.add_argument("--repeats", type=int, default=3, help="Interleaved container repeats")
    parser.add_argument("--build-jobs", type=int, default=4)
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--build-only", action="store_true")
    role_grp = parser.add_mutually_exclusive_group()
    role_grp.add_argument("--upstream-only", action="store_true", help="Run only upstream baseline mode")
    role_grp.add_argument("--pyjit-only", action="store_true", help="Run only PyJIT (TRACE=on and TRACE=off) modes")
    parser.add_argument("--only", nargs="*", choices=ALL_BENCHMARKS, default=None)
    parser.add_argument("--quick", action="store_true", help="1 warmup, 2 iters, 1 repeat smoke test")
    parser.add_argument("--output", type=Path, default=None, help="Save JSON report to path")
    args = parser.parse_args()

    benchmarks = args.only if args.only else list(ALL_BENCHMARKS)
    pyjit_prefix = args.pyjit_prefix.resolve()
    wheelhouse = args.wheelhouse.resolve()
    arrow_cpp_prefix = args.arrow_cpp_prefix.resolve() if args.arrow_cpp_prefix else None
    upstream_repo = args.upstream_repo.resolve()

    if args.upstream_mode == "main":
        full_sha = git_rev_parse(upstream_repo, "HEAD")
        short_sha = git_rev_parse(upstream_repo, "HEAD", short=11)
        image_tag = args.image_tag or f"main-{short_sha}"
        baseline_label = f"local CPython 3.16 main-bolt ({short_sha})"
        col_label = f"Main {short_sha[:7]}"
    else:
        full_sha = "3.15.1"
        short_sha = "3.15.1"
        image_tag = args.image_tag or "latest"
        baseline_label = "official CPython 3.15.1 BOLT"
        col_label = "CPy 3.15"

    if not args.skip_build:
        build_all(
            benchmarks,
            pyjit_prefix,
            wheelhouse,
            jobs=args.build_jobs,
            upstream_mode=args.upstream_mode,
            upstream_repo=upstream_repo,
            full_sha=full_sha,
            short_sha=short_sha,
            image_tag=image_tag,
            compile_jobs=args.compile_jobs,
            force_upstream=args.force_rebuild_upstream,
            arrow_cpp_prefix=arrow_cpp_prefix,
        )
    if args.build_only:
        return

    all_modes = modes_for(args.upstream_mode)
    up_key = upstream_mode_key(args.upstream_mode)
    if args.upstream_only:
        active_modes = [all_modes[0]]
    elif args.pyjit_only:
        active_modes = all_modes[1:]
    else:
        active_modes = list(all_modes)

    extra_args = ["--warmup", "1", "--iters", "2"] if args.quick else ["--warmup", "2", "--iters", "3"]
    repeats = 1 if args.quick else args.repeats

    all_runs: dict[str, dict[str, list[dict]]] = {
        b: {m[0]: [] for m in active_modes} for b in benchmarks
    }

    print(
        f"\n[bench] Running {len(benchmarks)} benchmarks sequentially on CPU {args.cpu} "
        f"(tag={image_tag}, baseline={baseline_label}, "
        f"{repeats} repeats x {len(active_modes)} modes)...",
        flush=True,
    )

    for b in benchmarks:
        print(f"\n=== Benchmark: {b} ===", flush=True)
        expected_digest: str | None = None
        for rep in range(repeats):
            for mode_name, entry, env_vars in active_modes:
                rec = run_container_once(
                    name=b,
                    image_tag=image_tag,
                    entrypoint=entry,
                    env_vars=env_vars,
                    pyjit_prefix=pyjit_prefix,
                    wheelhouse=wheelhouse,
                    cpu=args.cpu,
                    extra_args=extra_args,
                )
                d = rec["digest"]
                if expected_digest is None:
                    expected_digest = d
                elif d != expected_digest:
                    raise RuntimeError(
                        f"DIGEST MISMATCH on {b} ({mode_name} rep {rep}): "
                        f"{d} != {expected_digest}"
                    )
                all_runs[b][mode_name].append(rec)
                print(
                    f"  rep {rep + 1}/{repeats} {mode_name:16s}: "
                    f"median={rec['median_s']:.4f}s  "
                    f"({rec['ops_per_sec']:9.1f} {rec['ops_unit']})  "
                    f"rss={rec['rss_mb']:6.1f}MB  digest={d[:12]}",
                    flush=True,
                )

    common_meta = {
        "suite": "real8",
        "cpu": args.cpu,
        "repeats": repeats,
        "image_tag": image_tag,
        "upstream_mode": args.upstream_mode,
        "upstream_mode_key": up_key,
        "upstream_git_sha": full_sha,
        "upstream_short_sha": short_sha,
        "baseline_label": baseline_label,
        "pyjit_prefix": str(pyjit_prefix),
        "wheelhouse": str(wheelhouse),
    }

    if args.upstream_only:
        print("\n" + "=" * 95)
        print(f"{'Benchmark':24s} | {col_label:>11s} | {'RSS':>8s} | {'Digest':>64s}")
        print("-" * 95)
        summary_rows = []
        for b in benchmarks:
            cpy_runs = all_runs[b][up_key]
            cpy_med = statistics.median(r["median_s"] for r in cpy_runs)
            cpy_rss = statistics.median(r["rss_mb"] for r in cpy_runs)
            cpy_ops = statistics.median(r["ops_per_sec"] for r in cpy_runs)
            d = cpy_runs[0]["digest"]
            stages = {
                sk: {
                    "baseline_s": round(statistics.median(r["stage_medians_s"][sk] for r in cpy_runs), 6),
                    f"{up_key}_s": round(statistics.median(r["stage_medians_s"][sk] for r in cpy_runs), 6),
                }
                for sk in cpy_runs[0].get("stage_medians_s", {}).keys()
            }
            summary_rows.append({
                "benchmark": b,
                "digest": d,
                "ops_unit": cpy_runs[0]["ops_unit"],
                "baseline_median_s": round(cpy_med, 6),
                "baseline_ops_s": round(cpy_ops, 2),
                "baseline_rss_mb": round(cpy_rss, 2),
                f"{up_key}_median_s": round(cpy_med, 6),
                f"{up_key}_ops_s": round(cpy_ops, 2),
                f"{up_key}_rss_mb": round(cpy_rss, 2),
                "stages": stages,
            })
            print(f"{b:24s} | {cpy_med:10.4f}s | {cpy_rss:6.1f}MB | {d}")
        print("=" * 95)
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(
                json.dumps({**common_meta, "role": "upstream", "summary": summary_rows, "raw_runs": all_runs}, indent=2) + "\n",
                encoding="utf-8",
            )
            print(f"\n[saved] Detailed JSON written to {args.output}")
        return

    if args.pyjit_only:
        summary_rows = []
        print("\n" + "=" * 100)
        print(f"{'Benchmark':24s} | {'PyJIT+Tr':>9s} | {'PyJIT-Tr':>9s} | {'RSS(+Tr)':>8s} | {'Digest':>16s}")
        print("-" * 100)
        for b in benchmarks:
            jit_on_runs = all_runs[b]["pyjit_trace_on"]
            jit_off_runs = all_runs[b]["pyjit_trace_off"]
            jit_on_med = statistics.median(r["median_s"] for r in jit_on_runs)
            jit_off_med = statistics.median(r["median_s"] for r in jit_off_runs)
            jit_on_rss = statistics.median(r["rss_mb"] for r in jit_on_runs)
            jit_off_rss = statistics.median(r["rss_mb"] for r in jit_off_runs)
            stages = {
                sk: {
                    "pyjit_trace_on_s": round(statistics.median(r["stage_medians_s"][sk] for r in jit_on_runs), 6),
                    "pyjit_trace_off_s": round(statistics.median(r["stage_medians_s"][sk] for r in jit_off_runs), 6),
                }
                for sk in jit_on_runs[0].get("stage_medians_s", {}).keys()
            }
            summary_rows.append({
                "benchmark": b,
                "digest": jit_on_runs[0]["digest"],
                "digest_match": True,
                "ops_unit": jit_on_runs[0]["ops_unit"],
                "pyjit_trace_on_median_s": round(jit_on_med, 6),
                "pyjit_trace_off_median_s": round(jit_off_med, 6),
                "pyjit_trace_on_ops_s": round(statistics.median(r["ops_per_sec"] for r in jit_on_runs), 2),
                "pyjit_trace_off_ops_s": round(statistics.median(r["ops_per_sec"] for r in jit_off_runs), 2),
                "pyjit_trace_on_rss_mb": round(jit_on_rss, 2),
                "pyjit_trace_off_rss_mb": round(jit_off_rss, 2),
                "stages": stages,
            })
            print(f"{b:24s} | {jit_on_med:8.4f}s | {jit_off_med:8.4f}s | {jit_on_rss:6.1f}MB | {jit_on_runs[0]['digest'][:16]}")
        print("=" * 100)
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(
                json.dumps({**common_meta, "role": "pyjit", "summary": summary_rows, "raw_runs": all_runs}, indent=2) + "\n",
                encoding="utf-8",
            )
            print(f"\n[saved] Detailed JSON written to {args.output}")
        return

    # Full head-to-head summary
    summary_rows = []
    speedups_trace_on = []
    speedups_trace_off = []

    print("\n" + "=" * 112)
    print(
        f"{'Benchmark':24s} | {col_label:>11s} | {'PyJIT+Tr':>9s} | {'Speedup':>8s} | "
        f"{'PyJIT-Tr':>9s} | {'Spd(-Tr)':>8s} | {'RSS (Base/JIT)':>15s} | {'Digest':>6s}"
    )
    print("-" * 112)

    for b in benchmarks:
        cpy_runs = all_runs[b][up_key]
        jit_on_runs = all_runs[b]["pyjit_trace_on"]
        jit_off_runs = all_runs[b]["pyjit_trace_off"]

        cpy_med = statistics.median(r["median_s"] for r in cpy_runs)
        jit_on_med = statistics.median(r["median_s"] for r in jit_on_runs)
        jit_off_med = statistics.median(r["median_s"] for r in jit_off_runs)

        spd_on = cpy_med / jit_on_med
        spd_off = cpy_med / jit_off_med
        speedups_trace_on.append(spd_on)
        speedups_trace_off.append(spd_off)

        cpy_rss = statistics.median(r["rss_mb"] for r in cpy_runs)
        jit_rss = statistics.median(r["rss_mb"] for r in jit_on_runs)

        stages: dict[str, dict[str, float]] = {}
        stage_keys = list(cpy_runs[0].get("stage_medians_s", {}).keys())
        for sk in stage_keys:
            c_s = statistics.median(r["stage_medians_s"][sk] for r in cpy_runs)
            j_on_s = statistics.median(r["stage_medians_s"][sk] for r in jit_on_runs)
            j_off_s = statistics.median(r["stage_medians_s"][sk] for r in jit_off_runs)
            stages[sk] = {
                "baseline_s": round(c_s, 6),
                f"{up_key}_s": round(c_s, 6),
                "pyjit_trace_on_s": round(j_on_s, 6),
                "pyjit_trace_off_s": round(j_off_s, 6),
                "speedup_trace_on": round(c_s / j_on_s, 3) if j_on_s > 0 else 0.0,
                "speedup_trace_off": round(c_s / j_off_s, 3) if j_off_s > 0 else 0.0,
            }

        row = {
            "benchmark": b,
            "digest": cpy_runs[0]["digest"],
            "digest_match": True,
            "ops_unit": cpy_runs[0]["ops_unit"],
            "baseline_median_s": round(cpy_med, 6),
            f"{up_key}_median_s": round(cpy_med, 6),
            "pyjit_trace_on_median_s": round(jit_on_med, 6),
            "pyjit_trace_off_median_s": round(jit_off_med, 6),
            "speedup_trace_on": round(spd_on, 4),
            "speedup_trace_off": round(spd_off, 4),
            "baseline_ops_s": round(statistics.median(r["ops_per_sec"] for r in cpy_runs), 2),
            f"{up_key}_ops_s": round(statistics.median(r["ops_per_sec"] for r in cpy_runs), 2),
            "pyjit_trace_on_ops_s": round(statistics.median(r["ops_per_sec"] for r in jit_on_runs), 2),
            "baseline_rss_mb": round(cpy_rss, 2),
            f"{up_key}_rss_mb": round(cpy_rss, 2),
            "pyjit_trace_on_rss_mb": round(jit_rss, 2),
            "pyjit_trace_off_rss_mb": round(statistics.median(r["rss_mb"] for r in jit_off_runs), 2),
            "stages": stages,
        }
        summary_rows.append(row)

        print(
            f"{b:24s} | {cpy_med:10.4f}s | {jit_on_med:8.4f}s | {spd_on:7.2f}x | "
            f"{jit_off_med:8.4f}s | {spd_off:7.2f}x | {cpy_rss:6.1f}/{jit_rss:6.1f}MB | {'OK':>6s}"
        )

    gm_on = geomean(speedups_trace_on)
    gm_off = geomean(speedups_trace_off)
    print("-" * 112)
    print(
        f"{'GEOMEAN':24s} | {'':11s} | {'':9s} | {gm_on:7.2f}x | "
        f"{'':9s} | {gm_off:7.2f}x | {'':15s} | {'8/8 OK' if len(benchmarks)==8 else 'OK':>6s}"
    )
    print("=" * 112)

    payload = {
        **common_meta,
        "role": "combined",
        "geomean_speedup_trace_on": round(gm_on, 4),
        "geomean_speedup_trace_off": round(gm_off, 4),
        "summary": summary_rows,
        "raw_runs": all_runs,
    }
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\n[saved] Detailed JSON written to {args.output}")


if __name__ == "__main__":
    main()
