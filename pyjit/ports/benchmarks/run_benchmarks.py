#!/usr/bin/env python3
"""Unified containerized real-world benchmark runner for PyJIT vs Upstream CPython 3.15.1.

Builds minimal-privilege benchmark containers (reusing `pyjit-ports-base:latest`
and `pyjit-ports-fortran:latest`) and executes all benchmarks sequentially on a
pinned quiet CPU core (`--cpuset-cpus=15`) with interleaved repeats, enforcing
byte-identical SHA-256 output digests across Upstream CPython 3.15.1 and PyJIT.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path

BENCH_ROOT = Path(__file__).resolve().parent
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

MODES = [
    ("cpython_315", "/opt/upstream-venv/bin/python", {}),
    ("pyjit_trace_on", "/opt/pyjit-venv/bin/python", {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"}),
    ("pyjit_trace_off", "/opt/pyjit-venv/bin/python", {"PYTHON_JIT": "on", "PYTHON_TRACE": "off"}),
]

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


def run_cmd(cmd: list[str], timeout: int = 600, capture: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        check=True,
        timeout=timeout,
        text=True,
        capture_output=capture,
    )


def build_base_images() -> None:
    print("[build] Building pyjit-bench-base:latest ...", flush=True)
    run_cmd(
        [
            "docker", "build",
            "-f", str(BENCH_ROOT / "Dockerfile.bench-base"),
            "-t", "pyjit-bench-base:latest",
            str(BENCH_ROOT),
        ],
        timeout=300,
    )
    print("[build] Building pyjit-bench-fortran:latest ...", flush=True)
    run_cmd(
        [
            "docker", "build",
            "-f", str(BENCH_ROOT / "Dockerfile.bench-fortran"),
            "-t", "pyjit-bench-fortran:latest",
            str(BENCH_ROOT),
        ],
        timeout=300,
    )


def build_one_benchmark(
    name: str,
    pyjit_prefix: Path,
    wheelhouse: Path,
    arrow_cpp_prefix: Path | None = None,
) -> tuple[str, float]:
    t0 = time.monotonic()
    bdir = BENCH_ROOT / name
    cmd = [
        "docker", "build",
        "--build-context", f"wheelhouse={wheelhouse}",
        "--build-context", f"pyjit={pyjit_prefix}",
        "--build-arg", f"PYJIT_PREFIX={pyjit_prefix}",
    ]
    if name == "etl_parquet_pipeline":
        if arrow_cpp_prefix is None or not arrow_cpp_prefix.is_dir():
            raise RuntimeError(
                f"Arrow C++ prefix not found at {arrow_cpp_prefix}; pass --arrow-cpp-prefix"
            )
        cmd.extend(["--build-context", f"arrow_cpp={arrow_cpp_prefix}"])
    cmd.extend([
        "-t", f"pyjit-bench-{name}:latest",
        str(bdir),
    ])
    res = subprocess.run(cmd, text=True, capture_output=True, timeout=900)
    if res.returncode != 0:
        raise RuntimeError(
            f"docker build failed for {name}:\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return name, time.monotonic() - t0


def build_all(
    benchmarks: list[str],
    pyjit_prefix: Path,
    wheelhouse: Path,
    jobs: int,
    arrow_cpp_prefix: Path | None = None,
) -> None:
    build_base_images()
    print(f"[build] Building {len(benchmarks)} benchmark images (jobs={jobs}) ...", flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        futs = {
            ex.submit(build_one_benchmark, name, pyjit_prefix, wheelhouse, arrow_cpp_prefix): name
            for name in benchmarks
        }
        for fut in concurrent.futures.as_completed(futs):
            name, dt = fut.result()
            print(f"  [ok] pyjit-bench-{name}:latest built in {dt:.1f}s", flush=True)


def run_container_once(
    name: str,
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
        f"pyjit-bench-{name}:latest",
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
    parser.add_argument("--pyjit-prefix", type=Path, default=DEFAULT_PYJIT_PREFIX)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--arrow-cpp-prefix", type=Path, default=DEFAULT_ARROW_CPP_PREFIX)
    parser.add_argument("--cpu", default="15", help="Pinned CPU for --cpuset-cpus (default: 15)")
    parser.add_argument("--repeats", type=int, default=3, help="Interleaved container repeats")
    parser.add_argument("--build-jobs", type=int, default=4)
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--upstream-only", action="store_true", help="Run only Upstream CPython 3.15.1 mode")
    parser.add_argument("--only", nargs="*", choices=ALL_BENCHMARKS, default=None)
    parser.add_argument("--quick", action="store_true", help="1 warmup, 2 iters, 1 repeat smoke test")
    parser.add_argument("--output", type=Path, default=None, help="Save JSON report to path")
    args = parser.parse_args()

    benchmarks = args.only if args.only else list(ALL_BENCHMARKS)
    pyjit_prefix = args.pyjit_prefix.resolve()
    wheelhouse = args.wheelhouse.resolve()
    arrow_cpp_prefix = args.arrow_cpp_prefix.resolve() if args.arrow_cpp_prefix else None

    if not args.skip_build:
        build_all(
            benchmarks,
            pyjit_prefix,
            wheelhouse,
            jobs=args.build_jobs,
            arrow_cpp_prefix=arrow_cpp_prefix,
        )
    if args.build_only:
        return

    active_modes = [MODES[0]] if args.upstream_only else list(MODES)
    extra_args = ["--warmup", "1", "--iters", "2"] if args.quick else ["--warmup", "2", "--iters", "3"]
    repeats = 1 if args.quick else args.repeats

    all_runs: dict[str, dict[str, list[dict]]] = {
        b: {m[0]: [] for m in active_modes} for b in benchmarks
    }

    print(
        f"\n[bench] Running {len(benchmarks)} benchmarks sequentially on CPU {args.cpu} "
        f"({repeats} interleaved repeats x {len(active_modes)} modes)...",
        flush=True,
    )

    for b in benchmarks:
        print(f"\n=== Benchmark: {b} ===", flush=True)
        expected_digest: str | None = None
        for rep in range(repeats):
            for mode_name, entry, env_vars in active_modes:
                rec = run_container_once(
                    name=b,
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

    if args.upstream_only:
        print("\n" + "=" * 95)
        print(f"{'Benchmark':24s} | {'CPy 3.15':>9s} | {'RSS':>8s} | {'Digest':>64s}")
        print("-" * 95)
        summary_rows = []
        for b in benchmarks:
            cpy_runs = all_runs[b]["cpython_315"]
            cpy_med = statistics.median(r["median_s"] for r in cpy_runs)
            cpy_rss = statistics.median(r["rss_mb"] for r in cpy_runs)
            d = cpy_runs[0]["digest"]
            summary_rows.append({
                "benchmark": b,
                "digest": d,
                "cpython_315_median_s": round(cpy_med, 6),
                "cpython_315_rss_mb": round(cpy_rss, 2),
            })
            print(f"{b:24s} | {cpy_med:8.4f}s | {cpy_rss:6.1f}MB | {d}")
        print("=" * 95)
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(
                json.dumps({"cpu": args.cpu, "repeats": repeats, "summary": summary_rows, "raw_runs": all_runs}, indent=2) + "\n",
                encoding="utf-8",
            )
            print(f"\n[saved] Detailed JSON written to {args.output}")
        return

    # Summarize results
    summary_rows = []
    speedups_trace_on = []
    speedups_trace_off = []

    print("\n" + "=" * 110)
    print(
        f"{'Benchmark':24s} | {'CPy 3.15':>9s} | {'PyJIT+Tr':>9s} | {'Speedup':>8s} | "
        f"{'PyJIT-Tr':>9s} | {'Spd(-Tr)':>8s} | {'RSS (CPy/JIT)':>15s} | {'Digest':>6s}"
    )
    print("-" * 110)

    for b in benchmarks:
        cpy_runs = all_runs[b]["cpython_315"]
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

        # Aggregate stage medians across repeats
        stages: dict[str, dict[str, float]] = {}
        stage_keys = list(cpy_runs[0].get("stage_medians_s", {}).keys())
        for sk in stage_keys:
            c_s = statistics.median(r["stage_medians_s"][sk] for r in cpy_runs)
            j_on_s = statistics.median(r["stage_medians_s"][sk] for r in jit_on_runs)
            j_off_s = statistics.median(r["stage_medians_s"][sk] for r in jit_off_runs)
            stages[sk] = {
                "cpython_315_s": round(c_s, 6),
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
            "cpython_315_median_s": round(cpy_med, 6),
            "pyjit_trace_on_median_s": round(jit_on_med, 6),
            "pyjit_trace_off_median_s": round(jit_off_med, 6),
            "speedup_trace_on": round(spd_on, 4),
            "speedup_trace_off": round(spd_off, 4),
            "cpython_315_ops_s": round(statistics.median(r["ops_per_sec"] for r in cpy_runs), 2),
            "pyjit_trace_on_ops_s": round(statistics.median(r["ops_per_sec"] for r in jit_on_runs), 2),
            "cpython_315_rss_mb": round(cpy_rss, 2),
            "pyjit_trace_on_rss_mb": round(jit_rss, 2),
            "pyjit_trace_off_rss_mb": round(statistics.median(r["rss_mb"] for r in jit_off_runs), 2),
            "stages": stages,
        }
        summary_rows.append(row)

        print(
            f"{b:24s} | {cpy_med:8.4f}s | {jit_on_med:8.4f}s | {spd_on:7.2f}x | "
            f"{jit_off_med:8.4f}s | {spd_off:7.2f}x | {cpy_rss:6.1f}/{jit_rss:6.1f}MB | {'OK':>6s}"
        )

    gm_on = geomean(speedups_trace_on)
    gm_off = geomean(speedups_trace_off)
    print("-" * 110)
    print(
        f"{'GEOMEAN':24s} | {'':9s} | {'':9s} | {gm_on:7.2f}x | "
        f"{'':9s} | {gm_off:7.2f}x | {'':15s} | {'8/8 OK' if len(benchmarks)==8 else 'OK':>6s}"
    )
    print("=" * 110)

    payload = {
        "cpu": args.cpu,
        "repeats": repeats,
        "pyjit_prefix": str(pyjit_prefix),
        "wheelhouse": str(wheelhouse),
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
