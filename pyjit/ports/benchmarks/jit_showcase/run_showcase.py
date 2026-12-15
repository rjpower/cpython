#!/usr/bin/env python3
"""Containerized runner for the Pure JIT Showcase aside benchmark suite.

Reuses the existing ``pyjit-bench-ml_tabular_workflow:latest`` image (zero new
Docker images needed; identical ``numpy==2.3.5`` on both official Upstream
CPython 3.15.1 BOLT at ``/opt/upstream-venv/bin/python`` and PyJIT 3.16 BOLT
at ``/opt/pyjit-venv/bin/python``).

Runs each kernel sequentially on a pinned quiet CPU core (``--cpuset-cpus=15``)
with minimal-privilege Docker flags and interleaved repeats across Upstream
CPython 3.15.1, PyJIT ``TRACE=on``, and PyJIT ``TRACE=off``, asserting 100%
byte-identical SHA-256 digests across all modes, printing a Markdown results
table, and optionally writing structured JSON.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import statistics
import subprocess
from pathlib import Path

SHOWCASE_DIR = Path(__file__).resolve().parent
DEFAULT_IMAGE = "pyjit-bench-ml_tabular_workflow:latest"
DEFAULT_PYJIT_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix"
)

ALL_KERNELS = [
    "numpy_seam_carving",
    "fixed_key_dict_marshal",
    "raytrace_spheres_vec3",
    "astar_grid_pathfinding",
    "bytecode_vm_and_expr_eval",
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
}


def run_container_once(
    kernel: str,
    image: str,
    entrypoint: str,
    env_vars: dict[str, str],
    pyjit_prefix: Path,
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
        "-v", f"{SHOWCASE_DIR}:/showcase:ro",
        "-e", "PYTHONHASHSEED=0",
    ]
    for k, v in merged_env.items():
        cmd.extend(["-e", f"{k}={v}"])
    cmd.extend([
        "--entrypoint", entrypoint,
        image,
        "/showcase/bench_showcase.py",
        "--kernel", kernel,
        *extra_args,
    ])
    res = subprocess.run(cmd, text=True, capture_output=True, timeout=timeout)
    if res.returncode != 0:
        raise RuntimeError(
            f"Container run failed for {kernel} ({entrypoint} {env_vars}):\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    lines = [ln.strip() for ln in res.stdout.splitlines() if ln.strip()]
    if not lines:
        raise RuntimeError(f"Empty output from {kernel}: stderr={res.stderr}")
    rec = json.loads(lines[-1])
    if rec.get("skipped"):
        raise RuntimeError(f"Kernel {kernel} unexpectedly skipped in container: {rec}")
    return rec


def geomean(vals: list[float]) -> float:
    if not vals:
        return 1.0
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def format_markdown_table(
    summary_rows: list[dict],
    gm_on: float,
    gm_off: float,
    n_kernels: int,
) -> str:
    lines = [
        "| Kernel | Category | CPy 3.15.1 | PyJIT (`TRACE=on`) | Speedup | PyJIT (`TRACE=off`) | Speedup (`-Tr`) | RSS (CPy / PyJIT) | SHA-256 |",
        "| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |",
    ]
    for row in summary_rows:
        cat = "NumPy 2D" if row["category"] == "numpy_kernel" else "Pure Python"
        lines.append(
            f"| `{row['benchmark']}` | {cat} | "
            f"{row['cpython_315_median_s']:.4f}s | "
            f"**{row['pyjit_trace_on_median_s']:.4f}s** | "
            f"**{row['speedup_trace_on']:.2f}x** | "
            f"**{row['pyjit_trace_off_median_s']:.4f}s** | "
            f"**{row['speedup_trace_off']:.2f}x** | "
            f"{row['cpython_315_rss_mb']:.1f} / {row['pyjit_trace_on_rss_mb']:.1f} MB | "
            f"`{row['digest'][:8]}` Match |"
        )
    lines.append(
        f"| **Geomean ({n_kernels}/{n_kernels})** | — | — | — | "
        f"**{gm_on:.2f}x** | — | **{gm_off:.2f}x** | — | **{n_kernels}/{n_kernels} OK** |"
    )
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Run Pure JIT Showcase kernels inside pyjit-bench-ml_tabular_workflow:latest"
    )
    parser.add_argument("--image", default=DEFAULT_IMAGE, help=f"Docker image (default: {DEFAULT_IMAGE})")
    parser.add_argument("--pyjit-prefix", type=Path, default=DEFAULT_PYJIT_PREFIX)
    parser.add_argument("--cpu", default="15", help="Pinned CPU for --cpuset-cpus (default: 15)")
    parser.add_argument("--repeats", type=int, default=3, help="Interleaved container repeats (default: 3)")
    parser.add_argument("--warmup", type=int, default=None, help="Warmup iterations per container")
    parser.add_argument("--iters", type=int, default=None, help="Timed iterations per container")
    parser.add_argument("--only", nargs="*", choices=ALL_KERNELS, default=None)
    parser.add_argument("--upstream-only", action="store_true", help="Run only Upstream CPython 3.15.1 mode")
    parser.add_argument("--quick", action="store_true", help="Scaled-down smoke verification (~0.1s/kernel)")
    parser.add_argument("--output", type=Path, default=None, help="Save structured JSON report to path")
    args = parser.parse_args()

    kernels = args.only if args.only else list(ALL_KERNELS)
    pyjit_prefix = args.pyjit_prefix.resolve()
    active_modes = [MODES[0]] if args.upstream_only else list(MODES)

    warmup = args.warmup if args.warmup is not None else (1 if args.quick else 2)
    iters = args.iters if args.iters is not None else (1 if args.quick else 3)
    repeats = 1 if args.quick else args.repeats

    extra_args = ["--warmup", str(warmup), "--iters", str(iters)]
    if args.quick:
        extra_args.append("--quick")

    all_runs: dict[str, dict[str, list[dict]]] = {
        k: {m[0]: [] for m in active_modes} for k in kernels
    }

    print(
        f"[showcase] Running {len(kernels)} kernels in {args.image} on CPU {args.cpu} "
        f"({repeats} interleaved repeats x {len(active_modes)} modes, warmup={warmup}, iters={iters}"
        f"{', QUICK' if args.quick else ''})...",
        flush=True,
    )

    for k in kernels:
        print(f"\n=== Kernel: {k} ===", flush=True)
        expected_digest: str | None = None
        for rep in range(repeats):
            for mode_name, entry, env_vars in active_modes:
                rec = run_container_once(
                    kernel=k,
                    image=args.image,
                    entrypoint=entry,
                    env_vars=env_vars,
                    pyjit_prefix=pyjit_prefix,
                    cpu=args.cpu,
                    extra_args=extra_args,
                )
                d = rec["digest"]
                if expected_digest is None:
                    expected_digest = d
                elif d != expected_digest:
                    raise RuntimeError(
                        f"DIGEST MISMATCH on {k} ({mode_name} rep {rep}): "
                        f"{d} != {expected_digest}"
                    )
                all_runs[k][mode_name].append(rec)
                print(
                    f"  rep {rep + 1}/{repeats} {mode_name:16s}: "
                    f"median={rec['median_s']:.4f}s  "
                    f"({rec['ops_per_sec']:11,.1f} {rec['ops_unit']})  "
                    f"rss={rec['rss_mb']:6.1f}MB  digest={d[:12]}",
                    flush=True,
                )

    if args.upstream_only:
        summary_rows = []
        print("\n| Kernel | Category | CPy 3.15.1 | RSS | SHA-256 |")
        print("| :--- | :--- | ---: | ---: | :--- |")
        for k in kernels:
            cpy_runs = all_runs[k]["cpython_315"]
            cpy_med = statistics.median(r["median_s"] for r in cpy_runs)
            cpy_rss = statistics.median(r["rss_mb"] for r in cpy_runs)
            d = cpy_runs[0]["digest"]
            summary_rows.append({
                "benchmark": k,
                "category": cpy_runs[0]["category"],
                "digest": d,
                "cpython_315_median_s": round(cpy_med, 6),
                "cpython_315_rss_mb": round(cpy_rss, 2),
                "metrics": cpy_runs[0].get("metrics", {}),
            })
            print(f"| `{k}` | {cpy_runs[0]['category']} | {cpy_med:.4f}s | {cpy_rss:.1f} MB | `{d}` |")
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(
                json.dumps(
                    {
                        "suite": "jit_showcase",
                        "image": args.image,
                        "cpu": args.cpu,
                        "repeats": repeats,
                        "warmup": warmup,
                        "iters": iters,
                        "quick": args.quick,
                        "summary": summary_rows,
                        "raw_runs": all_runs,
                    },
                    indent=2,
                ) + "\n",
                encoding="utf-8",
            )
            print(f"\n[saved] Detailed JSON written to {args.output}")
        return

    summary_rows = []
    speedups_on: list[float] = []
    speedups_off: list[float] = []
    by_cat_on: dict[str, list[float]] = {}
    by_cat_off: dict[str, list[float]] = {}

    for k in kernels:
        cpy_runs = all_runs[k]["cpython_315"]
        jit_on_runs = all_runs[k]["pyjit_trace_on"]
        jit_off_runs = all_runs[k]["pyjit_trace_off"]

        cpy_med = statistics.median(r["median_s"] for r in cpy_runs)
        jit_on_med = statistics.median(r["median_s"] for r in jit_on_runs)
        jit_off_med = statistics.median(r["median_s"] for r in jit_off_runs)

        spd_on = cpy_med / jit_on_med
        spd_off = cpy_med / jit_off_med
        speedups_on.append(spd_on)
        speedups_off.append(spd_off)

        cat = cpy_runs[0]["category"]
        by_cat_on.setdefault(cat, []).append(spd_on)
        by_cat_off.setdefault(cat, []).append(spd_off)

        cpy_rss = statistics.median(r["rss_mb"] for r in cpy_runs)
        jit_on_rss = statistics.median(r["rss_mb"] for r in jit_on_runs)
        jit_off_rss = statistics.median(r["rss_mb"] for r in jit_off_runs)

        summary_rows.append({
            "benchmark": k,
            "category": cat,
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
            "pyjit_trace_off_ops_s": round(statistics.median(r["ops_per_sec"] for r in jit_off_runs), 2),
            "cpython_315_rss_mb": round(cpy_rss, 2),
            "pyjit_trace_on_rss_mb": round(jit_on_rss, 2),
            "pyjit_trace_off_rss_mb": round(jit_off_rss, 2),
            "metrics": cpy_runs[0].get("metrics", {}),
        })

    gm_on = geomean(speedups_on)
    gm_off = geomean(speedups_off)

    print("\n### Pure JIT Showcase Results\n")
    print(format_markdown_table(summary_rows, gm_on, gm_off, len(kernels)))

    category_geomeans = {
        cat: {
            "speedup_trace_on": round(geomean(vals), 4),
            "speedup_trace_off": round(geomean(by_cat_off[cat]), 4),
            "count": len(vals),
        }
        for cat, vals in sorted(by_cat_on.items())
    }

    payload = {
        "suite": "jit_showcase",
        "image": args.image,
        "cpu": args.cpu,
        "repeats": repeats,
        "warmup": warmup,
        "iters": iters,
        "quick": args.quick,
        "pyjit_prefix": str(pyjit_prefix),
        "digests_verified": f"{len(kernels)}/{len(kernels)}",
        "geomean_speedup_trace_on": round(gm_on, 4),
        "geomean_speedup_trace_off": round(gm_off, 4),
        "category_geomeans": category_geomeans,
        "summary": summary_rows,
        "raw_runs": all_runs,
    }
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\n[saved] Detailed JSON written to {args.output}")


if __name__ == "__main__":
    main()
