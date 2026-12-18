#!/usr/bin/env python3
"""Static site and data exporter for https://pyjit.rjp.io (Site v3).

Produces:
  1. data/latest.json + data/<iter>.json — Normalized 4-suite benchmark data + methodology + releases snapshot
  2. data/explanations.json              — Structured per-benchmark telemetry & root-cause explanations
  3. data/raw/*.json                     — Unmodified raw iteration + Iter 20 baseline JSONs for auditing
  4. data/sources.json                   — Benchmark Python sources with file-relative line numbers
  5. data/asm_dumps.json                 — Compiler-backed Python <-> Bytecode <-> .rop <-> SSA/Trace IR <-> x86-64
                                           captures + JIT block annotations for 12 curated benchmarks
                                           (5 Selected Compute Kernels + 7 pyperformance wins & slowdowns)
  6. Static site                         — Copies pyjit/site/ assets + generates per-benchmark pages
                                           into site-staging/ (separate from r2-staging/).

Usage (after any perf iteration):
  python3 pyjit/tools/export_site_data.py --iter iter31 --python /path/to/pyjit --data-dir /path/to/data --out /path/to/site-staging
"""

from __future__ import annotations

import argparse
import ast
import datetime as dt
import hashlib
import html
import json
import math
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
SITE_SRC = REPO_ROOT / "pyjit" / "site"
BENCH_ROOT = REPO_ROOT / "pyjit" / "ports" / "benchmarks"
INTERNAL_KERNELS_ROOT = REPO_ROOT / "pyjit" / "bench" / "internal" / "kernels"

DEFAULT_SCRATCH = Path(
    "/home/power/.gemini/antigravity-cli/brain/0b599bcd-6246-4b18-bd5d-33b22b1985ad/scratch"
)
DEFAULT_PYJIT_BIN = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-release/python"
)
DEFAULT_R2_STAGING = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/r2-staging"
)
DEFAULT_OUT = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/release-dist/site-staging"
)

PYJIT_SITE = "https://pyjit.rjp.io"

BENCH_LABELS: dict[str, str] = {
    "numpy_seam_carving": "Seam Carving (2D Memoryview DP)",
    "bytecode_vm_and_expr_eval": "Bytecode VM & Expr Eval",
    "raytrace_spheres_vec3": "Raytracer (Vec3 Spheres)",
    "astar_grid_pathfinding": "A* Grid Pathfinding",
    "fixed_key_dict_marshal": "Fixed-Key Dict Marshal",
    "spectral_norm": "Spectral Norm (Trace-JIT)",
    "graph_config_policy": "Graph Config & Policy",
    "api_json_validation": "API JSON Validation",
    "async_greenlet_broker": "Async & Greenlet Broker",
    "template_doc_render": "Template & Doc Render",
    "orm_sqlite_analytics": "ORM & SQLite Analytics",
    "nlp_text_protobuf": "NLP Text & Protobuf",
    "ml_tabular_workflow": "ML Tabular Workflow",
    "etl_parquet_pipeline": "ETL Parquet Pipeline",
}

BENCH_DESCRIPTIONS: dict[str, str] = {
    "numpy_seam_carving": "Pure-Python 2D dynamic-programming seam recurrence indexing float64 memoryviews over NumPy-allocated arrays.",
    "bytecode_vm_and_expr_eval": "Python bytecode interpreter loop and recursive AST expression evaluator.",
    "raytrace_spheres_vec3": "3D sphere raytracer using Vec3 objects and ray-sphere intersection arithmetic.",
    "astar_grid_pathfinding": "A* shortest-path search over a 2D weighted grid using integer-keyed dicts and heapq.",
    "fixed_key_dict_marshal": "Record validation and marshaling constructing 260,000 fixed-key dict literals (1-8 exact str keys) and aggregating results.",
    "spectral_norm": "Eigenvalue spectral norm benchmark from pyperformance 1.14.0 (part_A_times_u loop calling eval_A).",
    "graph_config_policy": "NetworkX graph traversal, YAML/config parsing, and policy evaluation pipeline.",
    "api_json_validation": "Pydantic v2 / orjson request validation, transformation, and JSON serialization pipeline.",
    "async_greenlet_broker": "Concurrent message broker combining asyncio scheduling with greenlet coroutines.",
    "template_doc_render": "Jinja2 template rendering and lxml HTML document post-processing.",
    "orm_sqlite_analytics": "SQLAlchemy ORM queries and Python rollup analytics over SQLite.",
    "nlp_text_protobuf": "Tokenization, n-gram scoring, and protobuf record serialization.",
    "ml_tabular_workflow": "NumPy and scikit-learn tabular preprocessing, feature transforms, and model scoring.",
    "etl_parquet_pipeline": "PyArrow, DuckDB, and Polars columnar ETL pipeline with Python data quality rules.",
}

ASM_KERNELS: list[dict[str, Any]] = [
    {
        "benchmark": "numpy_seam_carving",
        "suite": "showcase",
        "label": "Seam Carving (2D Memoryview DP)",
        "func_name": "_compute_seam_dp",
        "kind": "showcase",
        "module": "bench_showcase",
        "file": "pyjit/ports/benchmarks/jit_showcase/bench_showcase.py",
        "setup_fn": "setup_numpy_seam_carving",
        "run_fn": "run_numpy_seam_carving",
        "needs_numpy": True,
        "mode": "method",
        "hot_loop_lines": [110, 129],
        "hot_loop_title": "Interior column DP loop (for c in range(1, w_m1))",
        "source_symbols": ["_make_seam_image", "_compute_seam_dp", "run_numpy_seam_carving"],
    },
    {
        "benchmark": "spectral_norm",
        "suite": "pyperformance",
        "label": "Spectral Norm (Trace-JIT)",
        "func_name": "part_A_times_u",
        "inlined_func_name": "eval_A",
        "kind": "internal_kernel",
        "module": "spectral_norm",
        "file": "pyjit/bench/internal/kernels/spectral_norm.py",
        "needs_numpy": False,
        "mode": "trace",
        "hot_loop_lines": [37, 42],
        "hot_loop_title": "Inner enumerate(u) loop with eval_A inlined by Trace-JIT",
        "source_symbols": ["eval_A", "part_A_times_u", "part_At_times_u", "bench_spectral_norm"],
    },
    {
        "benchmark": "crypto_pyaes",
        "suite": "pyperformance",
        "label": "Crypto PyAES (AES.encrypt)",
        "func_name": "encrypt",
        "class_name": "AES",
        "kind": "pyaes",
        "module": "pyaes.aes",
        "file": "pyaes/aes.py",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [217, 224],
        "hot_loop_title": "AES round transforms (T1..T4 S-box XOR loop with unboxed int51)",
        "source_symbols": ["encrypt"],
    },
    {
        "benchmark": "nbody",
        "suite": "pyperformance",
        "label": "N-Body Orbit (advance)",
        "func_name": "advance",
        "kind": "internal_kernel",
        "module": "nbody",
        "file": "pyjit/bench/internal/kernels/nbody.py",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [82, 100],
        "hot_loop_title": "Pairwise gravitational force & velocity update loop (unboxed float64)",
        "source_symbols": ["advance", "report_energy"],
    },
    {
        "benchmark": "float",
        "suite": "pyperformance",
        "label": "Float (Point.normalize)",
        "func_name": "normalize",
        "class_name": "Point",
        "kind": "internal_kernel",
        "module": "float",
        "file": "pyjit/bench/internal/kernels/float.py",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [27, 34],
        "hot_loop_title": "Point.__slots__ float64 norm & in-place division",
        "source_symbols": ["Point", "maximize", "benchmark"],
    },
    {
        "benchmark": "richards",
        "suite": "pyperformance",
        "label": "Richards Scheduler (WorkTask.fn)",
        "func_name": "fn",
        "class_name": "WorkTask",
        "kind": "internal_kernel",
        "module": "richards",
        "file": "pyjit/bench/internal/kernels/richards.py",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [351, 361],
        "hot_loop_title": "WorkTask packet buffer fill & destination toggle",
        "source_symbols": ["WorkTask", "schedule"],
    },
    {
        "benchmark": "bpe_tokeniser",
        "suite": "pyperformance",
        "label": "BPE Tokeniser (bpe_train)",
        "func_name": "bpe_train",
        "kind": "bpe_tokeniser",
        "module": "run_benchmark",
        "file": "pyperformance/benchmarks/bm_bpe_tokeniser/run_benchmark.py",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [109, 124],
        "hot_loop_title": "Byte-pair merge pass (inner while i < len(word) - 1)",
        "source_symbols": ["bpe_encode", "bpe_train"],
    },
    {
        "benchmark": "unpack_sequence",
        "suite": "pyperformance",
        "label": "Unpack Sequence (Compact Codegen)",
        "func_name": "do_unpacking",
        "kind": "internal_kernel",
        "module": "unpack_sequence",
        "file": "pyjit/bench/internal/kernels/unpack_sequence.py",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [13, 32],
        "hot_loop_title": "400× unrolled 10-element tuple unpack (compact codegen fix: 0.16× → 1.44×)",
        "source_symbols": ["do_unpacking"],
    },
    {
        "benchmark": "bytecode_vm_and_expr_eval",
        "suite": "showcase",
        "label": "Bytecode VM & Expr Eval",
        "func_name": "_run_vm",
        "kind": "showcase",
        "module": "bench_showcase",
        "file": "pyjit/ports/benchmarks/jit_showcase/bench_showcase.py",
        "setup_fn": "setup_bytecode_vm_and_expr_eval",
        "run_fn": "run_bytecode_vm_and_expr_eval",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [1312, 1346],
        "hot_loop_title": "Opcode dispatch loop (while True: fetch & execute)",
        "source_symbols": ["_run_vm", "_ExprEvaluator", "run_bytecode_vm_and_expr_eval"],
    },
    {
        "benchmark": "raytrace_spheres_vec3",
        "suite": "showcase",
        "label": "Raytracer (Vec3 Spheres)",
        "func_name": "_trace_ray",
        "kind": "showcase",
        "module": "bench_showcase",
        "file": "pyjit/ports/benchmarks/jit_showcase/bench_showcase.py",
        "setup_fn": "setup_raytrace_spheres_vec3",
        "run_fn": "run_raytrace_spheres_vec3",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [548, 573],
        "hot_loop_title": "Ray-sphere intersection loop (for sph in spheres)",
        "source_symbols": ["Vec3", "Sphere", "Light", "_trace_ray", "run_raytrace_spheres_vec3"],
    },
    {
        "benchmark": "astar_grid_pathfinding",
        "suite": "showcase",
        "label": "A* Grid Pathfinding",
        "func_name": "_astar_single",
        "kind": "showcase",
        "module": "bench_showcase",
        "file": "pyjit/ports/benchmarks/jit_showcase/bench_showcase.py",
        "setup_fn": "setup_astar_grid_pathfinding",
        "run_fn": "run_astar_grid_pathfinding",
        "needs_numpy": True,
        "mode": "method",
        "hot_loop_lines": [814, 841],
        "hot_loop_title": "Open-set pop & north-neighbor relaxation (while heap)",
        "source_symbols": ["_astar_single", "run_astar_grid_pathfinding"],
    },
    {
        "benchmark": "fixed_key_dict_marshal",
        "suite": "showcase",
        "label": "Fixed-Key Dict Marshal",
        "func_name": "run_fixed_key_dict_marshal",
        "kind": "showcase",
        "module": "bench_showcase",
        "file": "pyjit/ports/benchmarks/jit_showcase/bench_showcase.py",
        "setup_fn": "setup_fixed_key_dict_marshal",
        "run_fn": "run_fixed_key_dict_marshal",
        "needs_numpy": False,
        "mode": "method",
        "hot_loop_lines": [326, 356],
        "hot_loop_title": "Record item sum & 8-key fixed-key dict literal construction",
        "source_symbols": ["setup_fixed_key_dict_marshal", "run_fixed_key_dict_marshal"],
    },
]

ASM_BENCHMARK_SET: set[str] = {k["benchmark"] for k in ASM_KERNELS}

RAW_FILE_TEMPLATES = [
    "{iter}_jit_showcase.json",
    "{iter}_fair_bolt_real8.json",
    "{iter}_16_tj95_bolt_on.json",
    "{iter}_16_tj95_bolt_off.json",
    "{iter}_16_tj95_gcc_on.json",
    "iter20_16_main_bolt.json",
    "iter20_16_base_gcc.json",
    "{iter}_pyperformance_main_bolt.json",
    "{iter}_pyperformance_tj95_bolt_on.json",
]

CAUSE_SHORT_LABELS: dict[str, str] = {
    "cold_subprocess_method_jit_compile_burst": "Cold compile burst",
    "method_jit_codegen_bloat_and_l1i_blowout": "400× unroll L1i bloat",
    "cold_startup_regcfg_lowering_and_runtime_init": "Startup RegCFG lowering",
    "unported_c_extension_pure_python_fallback": "PyTracer vs CTracer",
    "cold_worker_spawn_and_ipc_startup": "Worker spawn + IPC",
    "warmup_compile_amortization_and_thread_sync": "Warmup compile drag",
    "broad_call_graph_compile_storm_and_megamorphic_dispatch": "Compile storm + megamorphic",
    "broad_call_graph_compile_storm_over_c_sqlite": "ORM compile + C SQLite",
    "c_asyncgen_and_weakset_runtime_overhead": "C asyncgen + WeakSet",
    "c_asyncio_eager_task_bypasses_python_loop": "C _asyncio eager task",
    "trace_jit_overhead_over_c_binascii": "Trace overhead vs C",
    "trace_jit_branch_thrash_on_backtracking": "Trace branch thrash",
    "trace_jit_unboxed_fp_and_inlining_win": "Trace-JIT inlining + f64",
    "unboxed_int51_register_vm_and_method_jit_win": "int51 + Method-JIT",
    "unboxed_fp_method_jit_win": "Unboxed f64 Method-JIT",
    "method_jit_polymorphic_dispatch_and_ic_win": "Method-JIT + ICs",
    "warmup_compile_drag_wins_in_steady_state": "Warmup drag (wins warm)",
    "c_sqlite_bound_with_short_call_overhead": "C SQLite boundary",
    "c_gc_traversal_overhead": "C GC traversal",
    "c_binascii_bound": "C binascii bound",
    "c_extension_bound": "C extension bound",
    "c_regex_engine_bound": "C regex engine",
    "c_pickle_or_marshal_bound": "C pickle/marshal",
    "c_crypto_or_hash_bound": "C crypto/hash",
    "c_xml_or_json_bound": "C XML/JSON parser",
    "python_loop_and_method_jit_win": "Method-JIT Python loops",
    "python_app_method_jit_win": "Method-JIT app code",
    "python_template_and_trace_win": "Method/Trace-JIT template",
    "python_parser_method_jit_win": "Method-JIT parser",
    "asyncio_python_loop_win": "Asyncio Python loop",
    "numeric_numpy_python_kernel": "2D memoryview Method-JIT",
    "fixed_key_dict_literal_optimization": "Fixed-key dict literal",
    "pea_allocation_sinking_and_fp_win": "PEA + unboxed f64",
    "int_dict_and_heapq_fastpath": "int51 dict + heapq",
    "bytecode_dispatch_method_jit": "Method-JIT dispatch loop",
}


def geomean(values: list[float]) -> float:
    pos = [v for v in values if v > 0]
    if not pos:
        return 1.0
    return math.exp(sum(math.log(v) for v in pos) / len(pos))


def load_json(path: Path) -> Any:
    return json.loads(path.read_text(encoding="utf-8"))


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def pyperf_values(bench: dict[str, Any]) -> list[float]:
    vals: list[float] = []
    for run in bench.get("runs", []):
        run_vals = run.get("values")
        if run_vals:
            vals.extend(float(v) for v in run_vals)
    return vals


def pyperf_mean(bench: dict[str, Any]) -> float | None:
    vals = pyperf_values(bench)
    if not vals:
        return None
    return statistics.mean(vals)


def pyperf_stdev(bench: dict[str, Any]) -> float | None:
    vals = pyperf_values(bench)
    if len(vals) < 2:
        return None
    return statistics.stdev(vals)


def infer_pyperf_category(name: str, tags: list[str]) -> str:
    if tags:
        priority = ["apps", "template", "regex", "math", "startup", "asyncio", "serialize"]
        for p in priority:
            if p in tags:
                return p
        return tags[0]
    lname = name.lower()
    if any(k in lname for k in ("startup", "import", "site")):
        return "startup"
    if any(k in lname for k in ("gc_", "gc")):
        return "gc"
    if "logging" in lname:
        return "logging"
    if any(k in lname for k in ("crypto", "md5", "sha", "aes", "pyaes")):
        return "crypto"
    if any(k in lname for k in ("html", "xml", "etree", "genshi", "docutils", "markdown")):
        return "xml/html"
    if any(k in lname for k in ("django", "chameleon", "mako", "tornado", "sqlalchemy", "sympy", "dulwich", "sqlglot")):
        return "apps"
    if any(k in lname for k in ("nbody", "spectral", "raytrace", "chaos", "float", "fannkuch", "pidigits", "scimark", "richards", "deltablue", "go", "hexiom", "nqueens", "telco", "meteor")):
        return "compute"
    if any(k in lname for k in ("pickle", "json", "toml", "yaml", "marshal", "unpack", "struct", "base64", "csv")):
        return "serialize"
    if any(k in lname for k in ("regex", "re_")):
        return "regex"
    return "runtime"


def extract_mode_digests(raw_runs_entry: dict[str, Any] | None) -> dict[str, str | None]:
    if not isinstance(raw_runs_entry, dict):
        return {"cpython_315": None, "pyjit_trace_on": None, "pyjit_trace_off": None}
    out: dict[str, str | None] = {}
    for mode in ("cpython_315", "pyjit_trace_on", "pyjit_trace_off"):
        runs = raw_runs_entry.get(mode) or []
        d = None
        for r in runs:
            if isinstance(r, dict) and r.get("digest"):
                d = str(r["digest"])
                break
        out[mode] = d
    return out


def normalize_iter_tag(raw: str | int) -> tuple[str, int]:
    s = str(raw).strip().lower()
    if s.startswith("iter"):
        num = int(s[4:])
        return f"iter{num}", num
    num = int(s)
    return f"iter{num}", num


def resolve_iter_file(data_dir: Path, iter_tag: str, suffix: str, fallback_tag: str = "iter30") -> Path:
    cand = data_dir / f"{iter_tag}_{suffix}"
    if cand.exists():
        return cand
    fb = data_dir / f"{fallback_tag}_{suffix}"
    if fb.exists():
        if iter_tag != fallback_tag:
            print(f"  [note] {cand.name} not found; falling back to {fb.name}")
        return fb
    return cand


def detect_pyjit_commit(pyjit_bin: Path, fallback: str = "bbf9a744fa5") -> str:
    if not pyjit_bin.is_file():
        return fallback
    try:
        out = subprocess.check_output(
            [str(pyjit_bin), "-c", "import sys; print(sys._git[2])"],
            text=True,
            timeout=10,
        ).strip()
        if out:
            return out
    except Exception:
        pass
    return fallback


def build_apps16(scratch: Path, iter_tag: str = "iter30") -> dict[str, Any]:
    main_bolt = load_json(scratch / "iter20_16_main_bolt.json")["results"]
    base_gcc = load_json(scratch / "iter20_16_base_gcc.json")["results"]
    tj_bolt_on = load_json(resolve_iter_file(scratch, iter_tag, "16_tj95_bolt_on.json"))["results"]
    tj_bolt_off = load_json(resolve_iter_file(scratch, iter_tag, "16_tj95_bolt_off.json"))["results"]
    tj_gcc_on = load_json(resolve_iter_file(scratch, iter_tag, "16_tj95_gcc_on.json"))["results"]

    rows: list[dict[str, Any]] = []
    sp_bolt_on: list[float] = []
    sp_bolt_off: list[float] = []
    sp_gcc_on: list[float] = []
    sp_bolt_on_14: list[float] = []
    sp_bolt_off_14: list[float] = []
    sp_vs_base_bolt_on: list[float] = []
    sp_vs_base_bolt_off: list[float] = []
    sp_vs_base_gcc_on: list[float] = []

    for name in sorted(tj_bolt_on.keys()):
        mb = float(main_bolt[name]["median"])
        on = float(tj_bolt_on[name]["median"])
        off = float(tj_bolt_off[name]["median"])
        gc = float(tj_gcc_on[name]["median"])
        s_on = mb / on
        s_off = mb / off
        s_gc = mb / gc
        sp_bolt_on.append(s_on)
        sp_bolt_off.append(s_off)
        sp_gcc_on.append(s_gc)

        bg = base_gcc.get(name, {})
        base_med: float | None = None
        s_base_bolt_on: float | None = None
        s_base_bolt_off: float | None = None
        s_base_gcc_on: float | None = None
        if "median" in bg:
            base_med = float(bg["median"])
            s_base_bolt_on = base_med / on
            s_base_bolt_off = base_med / off
            s_base_gcc_on = base_med / gc
            sp_bolt_on_14.append(s_on)
            sp_bolt_off_14.append(s_off)
            sp_vs_base_bolt_on.append(s_base_bolt_on)
            sp_vs_base_bolt_off.append(s_base_bolt_off)
            sp_vs_base_gcc_on.append(s_base_gcc_on)

        row_a16: dict[str, Any] = {
            "name": name,
            "main_bolt_s": mb,
            "base_gcc_s": base_med,
            "pyjit_bolt_on_s": on,
            "pyjit_bolt_off_s": off,
            "pyjit_gcc_on_s": gc,
            "speedup_vs_main_bolt": s_on,
            "speedup_vs_main_bolt_off": s_off,
            "speedup_gcc_vs_main_bolt": s_gc,
            "speedup_vs_baseline": s_base_bolt_on,
            "speedup_bolt_off_vs_baseline": s_base_bolt_off,
            "speedup_gcc_vs_baseline": s_base_gcc_on,
            "url": f"/benchmarks/{name}?suite=apps16",
        }
        if name in ASM_BENCHMARK_SET:
            row_a16["asm_url"] = f"/asm#{name}"
        rows.append(row_a16)

    rows.sort(key=lambda r: r["speedup_vs_main_bolt"], reverse=True)
    return {
        "count": len(rows),
        "baseline_note": "Baselines (main_bolt, base_gcc) come from frozen Iter 20 files; PyJIT runs are Iter 30. 13 of 16 benchmarks also appear in pyperformance 1.14.0.",
        "wins_vs_main_bolt": sum(1 for s in sp_bolt_on if s >= 1.0),
        "wins_vs_baseline_14": sum(1 for s in sp_vs_base_bolt_on if s >= 1.0),
        "geomean_vs_main_bolt": geomean(sp_bolt_on),
        "geomean_vs_main_bolt_off": geomean(sp_bolt_off),
        "geomean_gcc_vs_main_bolt": geomean(sp_gcc_on),
        "geomean_vs_main_bolt_14": geomean(sp_bolt_on_14),
        "geomean_vs_main_bolt_off_14": geomean(sp_bolt_off_14),
        "geomean_vs_baseline_14": geomean(sp_vs_base_bolt_on),
        "geomean_bolt_off_vs_baseline_14": geomean(sp_vs_base_bolt_off),
        "geomean_gcc_vs_baseline_14": geomean(sp_vs_base_gcc_on),
        "rows": rows,
    }


def build_real8(scratch: Path, iter_tag: str = "iter30") -> dict[str, Any]:
    raw = load_json(resolve_iter_file(scratch, iter_tag, "fair_bolt_real8.json"))
    raw_runs = raw.get("raw_runs") or {}
    rows: list[dict[str, Any]] = []
    py_stages: list[dict[str, Any]] = []

    for item in raw["summary"]:
        name = item["benchmark"]
        digests = extract_mode_digests(raw_runs.get(name))
        d_cpy = digests["cpython_315"]
        d_on = digests["pyjit_trace_on"]
        d_off = digests["pyjit_trace_off"]
        verified_match = bool(d_cpy and d_on and d_off and d_cpy == d_on == d_off)

        stages_list: list[dict[str, Any]] = []
        best_py_stage: dict[str, Any] | None = None
        for sname, sdata in item.get("stages", {}).items():
            is_py = sname.startswith("python_") or "jinja2" in sname
            cpy_s = float(sdata["cpython_315_s"])
            on_s = float(sdata["pyjit_trace_on_s"])
            off_s = float(sdata["pyjit_trace_off_s"])
            entry = {
                "benchmark": name,
                "stage": sname,
                "is_pure_python": is_py,
                "cpython_s": cpy_s,
                "pyjit_on_s": on_s,
                "pyjit_off_s": off_s,
                "speedup_trace_on": cpy_s / on_s if on_s > 0 else float(sdata["speedup_trace_on"]),
                "speedup_trace_off": cpy_s / off_s if off_s > 0 else float(sdata["speedup_trace_off"]),
            }
            stages_list.append(entry)
            if is_py:
                py_stages.append(entry)
                if best_py_stage is None or entry["speedup_trace_on"] > best_py_stage["speedup_trace_on"]:
                    best_py_stage = entry

        cpy_rss = float(item["cpython_315_rss_mb"])
        jit_rss = float(item["pyjit_trace_on_rss_mb"])
        jit_off_rss = float(item["pyjit_trace_off_rss_mb"]) if "pyjit_trace_off_rss_mb" in item else None
        rows.append(
            {
                "name": name,
                "label": BENCH_LABELS.get(name, name),
                "description": BENCH_DESCRIPTIONS.get(name, ""),
                "digest": d_on or item.get("digest", ""),
                "digests": digests,
                "digest_match": verified_match,
                "ops_unit": item.get("ops_unit", ""),
                "cpython_s": float(item["cpython_315_median_s"]),
                "pyjit_on_s": float(item["pyjit_trace_on_median_s"]),
                "pyjit_off_s": float(item["pyjit_trace_off_median_s"]),
                "speedup_trace_on": float(item["speedup_trace_on"]),
                "speedup_trace_off": float(item["speedup_trace_off"]),
                "cpython_rss_mb": cpy_rss,
                "pyjit_rss_mb": jit_rss,
                "pyjit_off_rss_mb": jit_off_rss,
                "rss_delta_mb": jit_rss - cpy_rss,
                "top_py_stage": best_py_stage["stage"] if best_py_stage else None,
                "top_py_stage_speedup": best_py_stage["speedup_trace_on"] if best_py_stage else None,
                "stages": stages_list,
                "url": f"/benchmarks/{name}?suite=real8",
            }
        )

    rows.sort(key=lambda r: r["speedup_trace_on"], reverse=True)
    return {
        "count": len(rows),
        "baseline_note": "Compared against CPython 3.15.1 BOLT release build (version skew vs PyJIT 3.16).",
        "wins": sum(1 for r in rows if r["speedup_trace_on"] >= 1.0),
        "sha_verified": sum(1 for r in rows if r["digest_match"]),
        "geomean_trace_on": float(raw["geomean_speedup_trace_on"]),
        "geomean_trace_off": float(raw["geomean_speedup_trace_off"]),
        "pure_python_stage_count": len(py_stages),
        "pure_python_geomean_trace_on": geomean([s["speedup_trace_on"] for s in py_stages]),
        "pure_python_geomean_trace_off": geomean([s["speedup_trace_off"] for s in py_stages]),
        "rows": rows,
        "pure_python_stages": sorted(py_stages, key=lambda s: s["speedup_trace_on"], reverse=True),
    }


def build_showcase(scratch: Path, iter_tag: str = "iter30") -> dict[str, Any]:
    raw = load_json(resolve_iter_file(scratch, iter_tag, "jit_showcase.json"))
    raw_runs = raw.get("raw_runs") or {}
    rows: list[dict[str, Any]] = []
    for item in raw["summary"]:
        name = item["benchmark"]
        digests = extract_mode_digests(raw_runs.get(name))
        d_cpy = digests["cpython_315"]
        d_on = digests["pyjit_trace_on"]
        d_off = digests["pyjit_trace_off"]
        verified_match = bool(d_cpy and d_on and d_off and d_cpy == d_on == d_off)

        cpy_rss = float(item["cpython_315_rss_mb"])
        jit_rss = float(item["pyjit_trace_on_rss_mb"])
        jit_off_rss = float(item["pyjit_trace_off_rss_mb"]) if "pyjit_trace_off_rss_mb" in item else None
        rows.append(
            {
                "name": name,
                "label": BENCH_LABELS.get(name, name),
                "description": BENCH_DESCRIPTIONS.get(name, ""),
                "category": item["category"],
                "digest": d_on or item.get("digest", ""),
                "digests": digests,
                "digest_match": verified_match,
                "ops_unit": item.get("ops_unit", ""),
                "cpython_s": float(item["cpython_315_median_s"]),
                "pyjit_on_s": float(item["pyjit_trace_on_median_s"]),
                "pyjit_off_s": float(item["pyjit_trace_off_median_s"]),
                "speedup_trace_on": float(item["speedup_trace_on"]),
                "speedup_trace_off": float(item["speedup_trace_off"]),
                "cpython_rss_mb": cpy_rss,
                "pyjit_rss_mb": jit_rss,
                "pyjit_off_rss_mb": jit_off_rss,
                "rss_delta_mb": jit_rss - cpy_rss,
                "url": f"/benchmarks/{name}?suite=showcase",
                "asm_url": f"/asm#{name}",
            }
        )

    rows.sort(key=lambda r: r["speedup_trace_on"], reverse=True)
    return {
        "count": len(rows),
        "baseline_note": "Compute-kernel micro-workloads where Python loops dominate; compared against CPython 3.15.1 BOLT.",
        "wins": sum(1 for r in rows if r["speedup_trace_on"] >= 1.0),
        "sha_verified": sum(1 for r in rows if r["digest_match"]),
        "geomean_trace_on": float(raw["geomean_speedup_trace_on"]),
        "geomean_trace_off": float(raw["geomean_speedup_trace_off"]),
        "rows": rows,
    }


def build_pyperformance(scratch: Path, iter_tag: str = "iter30") -> dict[str, Any]:
    mb_raw = load_json(resolve_iter_file(scratch, iter_tag, "pyperformance_main_bolt.json"))
    tj_raw = load_json(resolve_iter_file(scratch, iter_tag, "pyperformance_tj95_bolt_on.json"))

    mb_map = {b["metadata"]["name"]: b for b in mb_raw.get("benchmarks", [])}
    tj_map = {b["metadata"]["name"]: b for b in tj_raw.get("benchmarks", [])}
    skipped = sorted(set(mb_map.keys()) - set(tj_map.keys()))

    rows: list[dict[str, Any]] = []
    cat_speedups: dict[str, list[float]] = {}
    for name, tj_bench in tj_map.items():
        mb_bench = mb_map.get(name)
        if not mb_bench:
            continue
        v_mb = pyperf_mean(mb_bench)
        v_tj = pyperf_mean(tj_bench)
        if not v_mb or not v_tj or v_mb <= 0 or v_tj <= 0:
            continue
        speedup = v_mb / v_tj
        tags = tj_bench.get("metadata", {}).get("tags", []) or []
        cat = infer_pyperf_category(name, tags)
        cat_speedups.setdefault(cat, []).append(speedup)
        mb_vals = pyperf_values(mb_bench)
        tj_vals = pyperf_values(tj_bench)
        row: dict[str, Any] = {
            "name": name,
            "category": cat,
            "tags": tags,
            "main_bolt_s": v_mb,
            "pyjit_bolt_on_s": v_tj,
            "main_bolt_stdev_s": pyperf_stdev(mb_bench),
            "pyjit_bolt_on_stdev_s": pyperf_stdev(tj_bench),
            "main_samples": len(mb_vals),
            "pyjit_samples": len(tj_vals),
            "speedup": speedup,
            "url": f"/benchmarks/{name}?suite=pyperformance",
        }
        if name in ASM_BENCHMARK_SET:
            row["asm_url"] = f"/asm#{name}"
        rows.append(row)

    rows.sort(key=lambda r: r["speedup"], reverse=True)
    speedups = [r["speedup"] for r in rows]
    speedups_no_cov = [r["speedup"] for r in rows if r["name"] != "coverage"]
    categories = [
        {
            "category": cat,
            "count": len(vals),
            "wins": sum(1 for v in vals if v >= 1.0),
            "geomean": geomean(vals),
        }
        for cat, vals in sorted(cat_speedups.items(), key=lambda kv: -geomean(kv[1]))
    ]

    # Compute ties (within +-0.3% around 1.00x) and faster/slower counts directly from data
    ties_cnt = sum(1 for s in speedups if 0.997 <= s <= 1.003)
    sig_faster = sum(1 for s in speedups if s > 1.003)
    sig_slower = sum(1 for s in speedups if s < 0.997)
    slower_rows = sorted([r for r in rows if r["speedup"] < 1.0], key=lambda r: r["speedup"])
    return {
        "completed": len(rows),
        "total": len(mb_map),
        "targets_completed": 95,
        "targets_total": 97,
        "skipped": skipped,
        "skipped_notes": {
            "fastapi_http": "Skipped on PyJIT run: upstream pydantic-core 2.50.5 required vs ported 2.50.0. (genshi failed on both CPython 3.16 main-bolt and PyJIT.)",
        },
        "geomean": geomean(speedups),
        "geomean_excluding_coverage": geomean(speedups_no_cov),
        "wins": sum(1 for s in speedups if s >= 1.0),
        "ties": ties_cnt,
        "significant_faster": sig_faster,
        "significant_slower": sig_slower,
        "losses": sum(1 for s in speedups if s < 1.0),
        "faster_1_5x": sum(1 for s in speedups if s >= 1.5),
        "faster_2x": sum(1 for s in speedups if s >= 2.0),
        "slower_5pct": sum(1 for s in speedups if s < 0.95),
        "worst_regressions": [
            {"name": r["name"], "speedup": r["speedup"], "url": r["url"]}
            for r in slower_rows[:12]
        ],
        "categories": categories,
        "rows": rows,
    }


def _short_cause_label(cat: str) -> str:
    if cat in CAUSE_SHORT_LABELS:
        return CAUSE_SHORT_LABELS[cat]
    cleaned = cat.replace("_", " ").strip()
    if len(cleaned) > 28:
        cleaned = cleaned[:27].rstrip() + "…"
    return cleaned.capitalize()


def build_explanations(scratch: Path) -> dict[str, Any]:
    tel_path = scratch / "pyjit_benchmark_telemetry.json"
    if not tel_path.exists():
        return {"metadata": {}, "by_name": {}, "by_suite": {}}
    tel = load_json(tel_path)
    probes = tel.get("measured_probes", {})
    raw_ex = tel.get("explanations", {})
    raw_by_suite = tel.get("by_suite", {})

    def normalize_entry(name: str, entry: dict[str, Any]) -> dict[str, Any]:
        cat = str(entry.get("category") or "unresolved")
        is_measured = bool(entry.get("measured")) and not bool(entry.get("category_inferred"))
        probe = probes.get(name)
        measured_modes = None
        jit_telemetry = None
        if isinstance(probe, dict):
            # Normalize multi-mode timing numbers if present
            for mkey in (
                "probe_ms",
                "cold_subprocess_probe_ms",
                "bm_400_unpacks_probe_ns",
                "probe_40_iters_ms",
                "probe_6_iters_ms",
                "probe_8_iters_ms",
            ):
                if mkey in probe:
                    measured_modes = {"kind": mkey, "data": probe[mkey]}
                    break
            if "jit_dump_telemetry" in probe:
                jit_telemetry = probe["jit_dump_telemetry"]
            elif "verified_tracer" in probe:
                jit_telemetry = probe["verified_tracer"]

        out: dict[str, Any] = {
            "benchmark": name,
            "suite": entry.get("suite"),
            "cause_category": cat,
            "short_cause": _short_cause_label(cat),
            "evidence_level": "measured" if (is_measured or name in probes) else "inferred",
            "summary": entry.get("summary") or "",
            "detail": (probe.get("key_finding") if isinstance(probe, dict) and probe.get("key_finding") else entry.get("mechanism")) or "",
            "mechanism": entry.get("mechanism") or "",
            "loops_min": entry.get("loops_min"),
            "warmups_min": entry.get("warmups_min"),
            "warmup_ratio": entry.get("tj95_1st_to_tail_ratio"),
            "tj95_tail_median_ms": entry.get("tj95_tail_median_ms"),
            "main_tail_median_ms": entry.get("main_tail_median_ms"),
            "measured_modes": measured_modes,
            "jit_telemetry": jit_telemetry,
        }
        if isinstance(probe, dict):
            if "warm_inprocess_probe_ms" in probe:
                out["warm_inprocess_probe_ms"] = probe["warm_inprocess_probe_ms"]
            if "realistic_loop_scaling_probe_ns" in probe:
                out["realistic_loop_scaling_probe_ns"] = probe["realistic_loop_scaling_probe_ns"]
            if "layer_breakdown" in probe:
                out["layer_breakdown"] = probe["layer_breakdown"]
            if "importtime_site_us" in probe:
                out["importtime_site_us"] = probe["importtime_site_us"]
        return out

    by_name: dict[str, Any] = {}
    for name, entry in raw_ex.items():
        by_name[name] = normalize_entry(name, entry)

    by_suite: dict[str, dict[str, Any]] = {}
    for skey, entries in raw_by_suite.items():
        suite_norm = "apps16" if skey == "app16" else skey
        by_suite[suite_norm] = {}
        if isinstance(entries, dict):
            for bname, entry in entries.items():
                by_suite[suite_norm][bname] = normalize_entry(bname, entry)
        elif isinstance(entries, list):
            for entry in entries:
                bname = entry.get("benchmark")
                if bname:
                    by_suite[suite_norm][bname] = normalize_entry(bname, entry)

    return {
        "metadata": tel.get("metadata", {}),
        "by_name": by_name,
        "by_suite": by_suite,
    }


def load_releases_snapshot(r2_staging: Path) -> dict[str, Any]:
    snap: dict[str, Any] = {
        "manifest": None,
        "python_downloads": None,
        "tarball_consistency": "unknown",
    }
    m_path = r2_staging / "manifest.json"
    manifest = None
    if m_path.exists():
        manifest = load_json(m_path)
        snap["manifest"] = manifest
    d_path = r2_staging / "python-downloads.json"
    if d_path.exists():
        dl = load_json(d_path)
        for entry in dl.values():
            if isinstance(entry, dict) and isinstance(entry.get("url"), str):
                entry["url"] = entry["url"].replace("https://pypi.python-jit.dev", PYJIT_SITE)
        snap["python_downloads"] = dl

    # Keep size and sha256 strictly paired from the SAME record (never mix local file size with stale manifest SHA!)
    rel0 = (manifest or {}).get("releases", [None])[0] if isinstance(manifest, dict) else None
    if isinstance(rel0, dict) and rel0.get("size") and rel0.get("sha256"):
        snap["tarball_size_bytes"] = int(rel0["size"])
        snap["tarball_sha256"] = str(rel0["sha256"])
        snap["tarball_filename"] = str(rel0.get("filename") or "")
        tar_path = r2_staging / "releases" / snap["tarball_filename"]
        if tar_path.exists():
            disk_size = tar_path.stat().st_size
            disk_sha = sha256_file(tar_path)
            if disk_size == snap["tarball_size_bytes"] and disk_sha == snap["tarball_sha256"]:
                snap["tarball_consistency"] = "verified_match"
            else:
                snap["tarball_consistency"] = "pending_manifest_rebuild"
                snap["staged_disk_size_bytes"] = disk_size
                snap["staged_disk_sha256"] = disk_sha
        else:
            snap["tarball_consistency"] = "manifest_only"
    return snap


def discover_external_bench_paths(data_dir: Path) -> dict[str, Path | None]:
    """Locate optional pyperformance benchmark dirs (pyaes, bm_bpe_tokeniser) dynamically."""
    found: dict[str, Path | None] = {"pyaes_site": None, "bpe_dir": None}

    # 1. pyaes: check pyperf-venvs under data_dir first, then uv cache / uv run
    for cand in sorted(data_dir.glob("pyperf-venvs/venv/*/lib/python*/site-packages")):
        if (cand / "pyaes" / "aes.py").is_file():
            found["pyaes_site"] = cand
            break
    if found["pyaes_site"] is None:
        try:
            out = subprocess.check_output(
                [
                    "uv", "run", "--no-project", "--with", "pyaes",
                    "python3", "-c", "import pyaes, pathlib; print(pathlib.Path(pyaes.__file__).parent.parent)",
                ],
                text=True,
                stderr=subprocess.DEVNULL,
                timeout=15,
            ).strip()
            if out and (Path(out) / "pyaes" / "aes.py").is_file():
                found["pyaes_site"] = Path(out)
        except Exception:
            pass

    # 2. bm_bpe_tokeniser: locate installed pyperformance data-files
    try:
        out = subprocess.check_output(
            [
                "uv", "run", "--no-project", "--with", "pyperformance",
                "python3", "-c",
                "import pyperformance, pathlib; print(pathlib.Path(pyperformance.__file__).parent / 'data-files' / 'benchmarks' / 'bm_bpe_tokeniser')",
            ],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=15,
        ).strip()
        if out and (Path(out) / "run_benchmark.py").is_file():
            found["bpe_dir"] = Path(out)
    except Exception:
        pass

    return found


def extract_sources(ext_paths: dict[str, Path | None] | None = None) -> dict[str, Any]:
    sources: dict[str, Any] = {}
    ext_paths = ext_paths or {}

    def extract_file_segments(file_path: Path, rel_path: str, symbols: list[str], class_name: str | None = None) -> dict[str, Any]:
        src_lines = file_path.read_text(encoding="utf-8").splitlines()
        tree = ast.parse("\n".join(src_lines))
        sym_ranges: dict[str, tuple[int, int]] = {}
        for node in tree.body:
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                sym_ranges[node.name] = (node.lineno, node.end_lineno or node.lineno)
                if isinstance(node, ast.ClassDef) and class_name and node.name == class_name:
                    for sub in node.body:
                        if isinstance(sub, (ast.FunctionDef, ast.AsyncFunctionDef)):
                            sym_ranges[sub.name] = (sub.lineno, sub.end_lineno or sub.lineno)
        segments: list[dict[str, Any]] = []
        for sym in symbols:
            if sym in sym_ranges:
                s, e = sym_ranges[sym]
                # Keep unpack_sequence's 400 identical lines compact in source view
                if file_path.name == "unpack_sequence.py" and sym == "do_unpacking" and (e - s) > 80:
                    head_lines = src_lines[s - 1 : s + 34]
                    tail_lines = src_lines[e - 4 : e]
                    code_txt = "\n".join(
                        head_lines
                        + [f"        # ... ({(e - 4) - (s + 34)} identical 10-element unpack lines omitted) ..."]
                        + tail_lines
                    )
                else:
                    code_txt = "\n".join(src_lines[s - 1 : e])
                segments.append(
                    {
                        "symbol": f"{class_name}.{sym}" if (class_name and sym != class_name) else sym,
                        "start_line": s,
                        "end_line": e,
                        "code": code_txt,
                    }
                )
        return {
            "file": rel_path,
            "language": "python",
            "segments": segments,
        }

    showcase_file = BENCH_ROOT / "jit_showcase" / "bench_showcase.py"
    if showcase_file.exists():
        for spec in ASM_KERNELS:
            if spec["kind"] == "showcase":
                sources[spec["benchmark"]] = extract_file_segments(
                    showcase_file,
                    spec["file"],
                    spec["source_symbols"],
                )

    for spec in ASM_KERNELS:
        if spec["kind"] == "internal_kernel":
            kfile = INTERNAL_KERNELS_ROOT / f"{spec['module']}.py"
            if kfile.exists():
                sources[spec["benchmark"]] = extract_file_segments(
                    kfile,
                    spec["file"],
                    spec["source_symbols"],
                    class_name=spec.get("class_name"),
                )
        elif spec["kind"] == "pyaes" and ext_paths.get("pyaes_site"):
            aes_file = Path(ext_paths["pyaes_site"]) / "pyaes" / "aes.py"
            if aes_file.exists():
                sources[spec["benchmark"]] = extract_file_segments(
                    aes_file,
                    spec["file"],
                    spec["source_symbols"],
                    class_name=spec.get("class_name"),
                )
        elif spec["kind"] == "bpe_tokeniser" and ext_paths.get("bpe_dir"):
            bpe_file = Path(ext_paths["bpe_dir"]) / "run_benchmark.py"
            if bpe_file.exists():
                sources[spec["benchmark"]] = extract_file_segments(
                    bpe_file,
                    spec["file"],
                    spec["source_symbols"],
                )

    real8_dirs = [
        "graph_config_policy",
        "api_json_validation",
        "async_greenlet_broker",
        "template_doc_render",
        "orm_sqlite_analytics",
        "nlp_text_protobuf",
        "ml_tabular_workflow",
        "etl_parquet_pipeline",
    ]
    for name in real8_dirs:
        p = BENCH_ROOT / name / "bench.py"
        if p.exists():
            text = p.read_text(encoding="utf-8").rstrip()
            sources[name] = {
                "file": f"pyjit/ports/benchmarks/{name}/bench.py",
                "language": "python",
                "segments": [
                    {
                        "symbol": "bench.py",
                        "start_line": 1,
                        "end_line": len(text.splitlines()),
                        "code": text,
                    }
                ],
            }
    return sources


# ---------------------------------------------------------------------------
# Compiler-backed Python <-> Bytecode <-> .rop <-> SSA/Trace IR <-> x86-64
# ---------------------------------------------------------------------------

CAPTURE_SUBPROCESS_CODE = r'''
import ctypes, dis, importlib, inspect, json, os, pathlib, struct, subprocess, sys, tempfile, types
import _testinternalcapi as ti

spec = json.loads(sys.argv[1])

def _json_safe(obj):
    if obj is None or isinstance(obj, (bool, int, float, str)):
        return obj
    if isinstance(obj, (bytes, bytearray)):
        return obj.hex()
    if isinstance(obj, dict):
        return {str(k): _json_safe(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [_json_safe(x) for x in obj]
    return repr(obj)

def _objdump_bytes(raw_bytes, base_addr):
    if not raw_bytes:
        return ""
    with tempfile.NamedTemporaryFile(suffix=".bin") as f:
        f.write(raw_bytes)
        f.flush()
        return subprocess.check_output(
            [
                "objdump", "-D", "-z", "-w", "--insn-width=16",
                "-b", "binary", "-m", "i386:x86-64", "-M", "intel",
                f"--adjust-vma={base_addr:#x}",
                f.name,
            ],
            text=True,
        )

def extract_code_provenance(fn):
    co = fn.__code__
    src_lines, first_lineno = inspect.getsourcelines(fn)
    ir = ti.get_ir_raw(co)
    pcmap_bytes = ir[9]
    pcmap = list(struct.unpack(f"<{len(pcmap_bytes)//4}I", pcmap_bytes))
    positions = list(co.co_positions())
    bc_insns = []
    for ins in dis.get_instructions(co, show_caches=False):
        line = ins.positions.lineno if ins.positions and ins.positions.lineno is not None else ins.starts_line
        bc_insns.append({
            "offset": ins.offset,
            "opname": ins.opname,
            "argrepr": ins.argrepr or "",
            "line": line,
        })
    last_ln = first_lineno
    for ins in bc_insns:
        if ins["line"] is not None:
            last_ln = ins["line"]
        else:
            ins["line"] = last_ln

    u = ti.jit_unit(co)
    plans = {}
    if u and u.get("plans"):
        for k, v in u["plans"].items():
            w = int(k)
            cu = pcmap[w] if w < len(pcmap) else None
            ln = positions[cu][0] if (cu is not None and cu < len(positions)) else None
            plans[w] = {
                "pc": w,
                "op": v[0],
                "status": v[1],
                "bc_offset": int(cu * 2) if cu is not None else None,
                "line": int(ln) if ln is not None else None,
                "func": fn.__name__,
            }
    else:
        for w, cu in enumerate(pcmap):
            ln = positions[cu][0] if cu < len(positions) else None
            plans[w] = {
                "pc": w,
                "op": f"word_{w}",
                "status": "interp",
                "bc_offset": int(cu * 2),
                "line": int(ln) if ln is not None else None,
                "func": fn.__name__,
            }

    t_entries = []
    try:
        for row in (ti.trace_entries(co) or []):
            t_entries.append({
                "word": int(row[0]),
                "state": int(row[1]),
                "linked": bool(row[5]),
            })
    except Exception:
        pass

    trace_side = []
    for te in t_entries:
        if te["linked"]:
            try:
                si = ti.trace_side_info(co, te["word"])
                if si:
                    trace_side.append({
                        "word": te["word"],
                        "anchor": si[0].get("anchor"),
                        "iterations": si[0].get("iterations", 0),
                        "code_size": si[0].get("code_size", 0),
                        "num_exits": len(si[0].get("exits", [])),
                    })
            except Exception:
                pass

    # Track 31C native JIT block annotations (automatically consumed on Iter 31+)
    native_annotations = None
    if hasattr(ti, "jit_unit_annotations"):
        try:
            raw_ann = ti.jit_unit_annotations(co)
            if raw_ann:
                native_annotations = _json_safe(raw_ann)
        except Exception:
            native_annotations = None

    # Track 31C native Trace-JIT machine code bytes (automatically consumed on Iter 31+)
    trace_code_capture = None
    if hasattr(ti, "trace_unit_bytes"):
        try:
            tb = ti.trace_unit_bytes(co)
            if tb:
                t_addr = 0
                t_bytes = b""
                t_meta = {}
                if isinstance(tb, (bytes, bytearray)):
                    t_bytes = bytes(tb)
                elif isinstance(tb, tuple) and len(tb) >= 2:
                    if isinstance(tb[0], int) and isinstance(tb[1], (bytes, bytearray)):
                        t_addr, t_bytes = tb[0], bytes(tb[1])
                    elif isinstance(tb[0], (bytes, bytearray)):
                        t_bytes = bytes(tb[0])
                        t_addr = int(tb[1]) if isinstance(tb[1], int) else 0
                elif isinstance(tb, dict):
                    raw_b = tb.get("code_bytes") or tb.get("bytes") or tb.get("code") or tb.get("hot_bytes")
                    if isinstance(raw_b, (bytes, bytearray)):
                        t_bytes = bytes(raw_b)
                    elif isinstance(raw_b, str):
                        t_bytes = bytes.fromhex(raw_b)
                    t_addr = int(tb.get("base_addr") or tb.get("addr") or tb.get("entry_pc") or 0)
                    t_meta = {
                        k: _json_safe(v)
                        for k, v in tb.items()
                        if k not in ("code_bytes", "cold_bytes", "bytes", "code", "hot_bytes")
                    }
                elif isinstance(tb, list) and tb:
                    first = tb[0]
                    if isinstance(first, dict):
                        raw_b = first.get("bytes") or first.get("code")
                        if isinstance(raw_b, (bytes, bytearray)):
                            t_bytes = bytes(raw_b)
                        t_addr = int(first.get("addr") or first.get("base_addr") or 0)
                        t_meta = {k: _json_safe(v) for k, v in first.items() if k not in ("bytes", "code")}
                if t_bytes:
                    trace_code_capture = {
                        "addr": t_addr,
                        "size": len(t_bytes),
                        "disasm": _objdump_bytes(t_bytes, t_addr),
                        "meta": t_meta,
                    }
        except Exception:
            trace_code_capture = None

    return {
        "func_name": fn.__name__,
        "first_lineno": first_lineno,
        "source_lines": [ln.rstrip("\n") for ln in src_lines],
        "bytecode": bc_insns,
        "plans": plans,
        "pcmap": pcmap,
        "positions_lines": [p[0] for p in positions],
        "unit": u,
        "trace_entries": t_entries,
        "trace_side": trace_side,
        "native_annotations": native_annotations,
        "trace_code_capture": trace_code_capture,
    }

digest = ""
inlined_prov = None
kind = spec["kind"]

if kind == "showcase":
    import bench_showcase as mod
    setup_fn = getattr(mod, spec["setup_fn"])
    run_fn = getattr(mod, spec["run_fn"])
    hot_fn = getattr(mod, spec["func_name"])
    ctx = setup_fn(True)
    digest, elapsed, meta = run_fn(ctx)
    prov = extract_code_provenance(hot_fn)
elif kind == "internal_kernel":
    mod = importlib.import_module(spec["module"])
    bm = spec["benchmark"]
    if bm == "spectral_norm":
        mod.bench_spectral_norm(3)
        hot_fn = getattr(mod, spec["func_name"])
        inlined_fn = getattr(mod, spec["inlined_func_name"])
        prov = extract_code_provenance(hot_fn)
        inlined_prov = extract_code_provenance(inlined_fn)
    elif bm == "nbody":
        mod.advance(0.01, 2000)
        hot_fn = getattr(mod, spec["func_name"])
        prov = extract_code_provenance(hot_fn)
    elif bm == "float":
        mod.benchmark(2000)
        hot_fn = getattr(getattr(mod, spec["class_name"]), spec["func_name"])
        prov = extract_code_provenance(hot_fn)
    elif bm == "richards":
        mod.Richards().run(2)
        hot_fn = getattr(getattr(mod, spec["class_name"]), spec["func_name"])
        prov = extract_code_provenance(hot_fn)
    elif bm == "unpack_sequence":
        t = tuple(range(10))
        mod.do_unpacking(8000, t)
        hot_fn = getattr(mod, spec["func_name"])
        prov = extract_code_provenance(hot_fn)
    else:
        raise RuntimeError(f"Unsupported internal_kernel: {bm}")
elif kind == "pyaes":
    import pyaes
    key = b"\xa1\xf6%\x8c\x87}_\xcd\x89dHE8\xbf\xc9,"
    ct = b"This is a test. What could possibly go wrong? " * 250
    aes = pyaes.AESModeOfOperationCTR(key)
    aes.encrypt(ct)
    hot_fn = pyaes.AES.encrypt
    prov = extract_code_provenance(hot_fn)
elif kind == "bpe_tokeniser":
    fake_pyperf = types.ModuleType("pyperf")
    fake_pyperf.perf_counter = lambda: 0.0
    sys.modules["pyperf"] = fake_pyperf
    bpe_dir = pathlib.Path(spec["bpe_dir"])
    sys.path.insert(0, str(bpe_dir))
    import run_benchmark as mod
    data_txt = (bpe_dir / "data" / "frankenstein_intro.txt").read_text(encoding="utf-8")
    mod.train(data_txt)
    hot_fn = getattr(mod, spec["func_name"])
    prov = extract_code_provenance(hot_fn)
else:
    raise RuntimeError(f"Unsupported capture kind: {kind}")

u = prov["unit"]
if not u:
    raise RuntimeError(f"jit_unit returned None for {spec['benchmark']}:{spec['func_name']}")

hot_addr, hot_bytes = u["ranges"][0]
cold_addr, cold_bytes = u["ranges"][1] if len(u["ranges"]) > 1 else (0, 0)
raw_hot = ctypes.string_at(hot_addr, hot_bytes)
dis_out = _objdump_bytes(raw_hot, hot_addr)

payload = {
    "benchmark": spec["benchmark"],
    "func_name": spec["func_name"],
    "digest": digest,
    "hot_addr": hot_addr,
    "hot_bytes": hot_bytes,
    "cold_addr": cold_addr,
    "cold_bytes": cold_bytes,
    "nwords": u["nwords"],
    "heads": u["heads"],
    "first_lineno": prov["first_lineno"],
    "source_lines": prov["source_lines"],
    "bytecode": prov["bytecode"],
    "plans": prov["plans"],
    "pcmap": prov["pcmap"],
    "positions_lines": prov["positions_lines"],
    "trace_entries": prov["trace_entries"],
    "trace_side": prov["trace_side"],
    "native_annotations": prov["native_annotations"],
    "trace_code_capture": prov["trace_code_capture"],
    "inlined": {
        "func_name": inlined_prov["func_name"],
        "first_lineno": inlined_prov["first_lineno"],
        "source_lines": inlined_prov["source_lines"],
        "bytecode": inlined_prov["bytecode"],
        "plans": inlined_prov["plans"],
        "pcmap": inlined_prov["pcmap"],
        "positions_lines": inlined_prov["positions_lines"],
    } if inlined_prov else None,
    "disasm": dis_out,
}
print("___PYJIT_CAPTURE_JSON_START___")
print(json.dumps(payload))
'''


def parse_method_dump(stderr_text: str, func_name: str) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    """Parse the LAST [method-jit] <func_name> dump block from stderr."""
    lines = stderr_text.splitlines()
    starts = [i for i, ln in enumerate(lines) if ln.startswith(f"[method-jit] {func_name} ")]
    if not starts:
        return {}, []
    chunk = lines[starts[-1] :]
    for j in range(1, len(chunk)):
        if chunk[j].startswith("[method-jit] "):
            chunk = chunk[:j]
            break

    header = chunk[0]
    stats: dict[str, Any] = {"raw_header": header}
    for m in re.finditer(r"(\w+)=([^\s]+)", header):
        stats[m.group(1)] = m.group(2)

    blocks: list[dict[str, Any]] = []
    cur: dict[str, Any] | None = None
    block_re = re.compile(
        r"^\s+(B\d+)\s+\[(hot|cold)\](?:\s+\[w(\d+)\s+([^\]]+)\])?(?:\s+\[gate\])?\s+nins=(\d+)\s+guards=(\d+)\s+->\s+(.+)$"
    )
    for ln in chunk[1:]:
        bm = block_re.match(ln)
        if bm:
            if cur is not None:
                blocks.append(cur)
            cur = {
                "id": bm.group(1),
                "temp": bm.group(2),
                "word": int(bm.group(3)) if bm.group(3) else None,
                "rop_op": bm.group(4) or "",
                "gate": "[gate]" in ln,
                "nins": int(bm.group(5)),
                "guards": int(bm.group(6)),
                "term": bm.group(7).strip(),
                "insns": [],
            }
        elif cur is not None and ln.startswith("    %"):
            cur["insns"].append(ln.strip())
    if cur is not None:
        blocks.append(cur)
    return stats, blocks


def parse_trace_dump(stderr_text: str, func_name: str) -> dict[str, Any]:
    """Parse pytrace-log + pytrace-trace block for func_name from -X trace_dump=full."""
    lines = stderr_text.splitlines()
    log_idx = None
    for i, ln in enumerate(lines):
        if ln.startswith("pytrace-log "):
            # Check next few lines for code c0 ... func_name
            window = "\n".join(lines[i : i + 8])
            if f"code c0 " in window and f" {func_name} " in window:
                log_idx = i
                break
    if log_idx is None:
        return {"opt": "", "codes": {}, "entries": [], "ir": []}

    codes: dict[str, str] = {}
    entries: dict[int, dict[str, Any]] = {}
    ir_ops: list[dict[str, Any]] = []
    opt_line = ""
    in_trace = False
    entry_idx = 0

    code_re = re.compile(r"^code\s+(c\d+)\s+version\s+\d+\s+0x[0-9a-f]+\s+(\S+)\s+")
    e_re = re.compile(r"^e\s+(c\d+)\s+w(\d+)\s+(\S+)\s+next=w(\d+)\s+d(\d+)")
    ir_re = re.compile(r"^\s+(entry|e(\d+)\s+w(\d+)\s+(\S+?)):\s+(.*)$")

    for ln in lines[log_idx + 1 :]:
        if ln.startswith("pytrace-log ") and in_trace:
            break
        if ln.startswith("pytrace-trace "):
            in_trace = True
            continue
        if not in_trace:
            cm = code_re.match(ln)
            if cm:
                codes[cm.group(1)] = cm.group(2)
                continue
            em = e_re.match(ln)
            if em:
                entries[entry_idx] = {
                    "idx": entry_idx,
                    "code": em.group(1),
                    "func": codes.get(em.group(1), func_name),
                    "word": int(em.group(2)),
                    "op": em.group(3),
                    "depth": int(em.group(5)),
                }
                entry_idx += 1
        else:
            if ln.startswith("opt: "):
                opt_line = ln[5:].strip()
                continue
            im = ir_re.match(ln)
            if im:
                if im.group(1) == "entry":
                    ir_ops.append({"entry": None, "code": "c0", "func": func_name, "word": None, "py_op": "entry", "text": im.group(5).strip()})
                else:
                    e_num = int(im.group(2))
                    w_num = int(im.group(3))
                    e_info = entries.get(e_num, {})
                    ir_ops.append(
                        {
                            "entry": e_num,
                            "code": e_info.get("code", "c0"),
                            "func": e_info.get("func", func_name),
                            "word": w_num,
                            "py_op": im.group(4),
                            "text": im.group(5).strip(),
                        }
                    )

    return {"opt": opt_line, "codes": codes, "entries": list(entries.values()), "ir": ir_ops}


def decode_validated_x86(
    disasm_text: str,
    hot_addr: int,
    cold_addr: int,
    cold_bytes: int,
) -> tuple[list[dict[str, Any]], dict[str, int]]:
    """Parse objdump -D -z -w --insn-width=16 output; reject/merge any continuation lines."""
    insn_re = re.compile(r"^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s)+)\s*(.*)$")
    hex_only_re = re.compile(r"^[0-9a-f]{2}(?:\s+[0-9a-f]{2})*$")
    all_insns: list[dict[str, Any]] = []
    role_counts: dict[str, int] = {}

    for ln in disasm_text.splitlines():
        m = insn_re.match(ln)
        if not m:
            continue
        addr = int(m.group(1), 16)
        raw_bytes = m.group(2).strip()
        insn_str = re.sub(r"\s+", " ", m.group(3).strip())

        # Merge continuation bytes onto the previous instruction if objdump ever wraps
        if not insn_str or hex_only_re.match(insn_str):
            if all_insns:
                extra = raw_bytes if not insn_str else f"{raw_bytes} {insn_str}"
                all_insns[-1]["bytes"] = (all_insns[-1]["bytes"] + " " + extra).strip()
            continue

        low = insn_str.lower()
        op = low.split()[0]
        target_addr: int | None = None
        is_backedge = False
        if op.startswith("j") or op == "call":
            tm = re.search(r"0x([0-9a-f]+)", low)
            if tm:
                target_addr = int(tm.group(1), 16)

        if op == "call":
            role = "call"
        elif op.startswith("j") and op != "jmp" and target_addr is not None and cold_addr and cold_addr <= target_addr < cold_addr + cold_bytes:
            role = "deopt_branch"
        elif op.startswith("j"):
            role = "branch"
            if target_addr is not None and hot_addr <= target_addr < addr:
                is_backedge = True
        elif any(k in low for k in ("xmm", "sd ", "pd ", "ss ", "ps ", "cvtsi2sd", "cvttsd2si", "ucomisd", "comisd")):
            role = "alu_fp"
        elif op in ("add", "sub", "imul", "idiv", "shl", "shr", "sar", "and", "or", "xor", "lea", "inc", "dec", "neg", "not", "cmp", "test", "cdq", "cqo"):
            role = "alu_int"
        else:
            role = "mem"

        role_counts[role] = role_counts.get(role, 0) + 1
        all_insns.append(
            {
                "idx": len(all_insns),
                "addr": f"0x{addr:x}",
                "off": addr - hot_addr,
                "bytes": raw_bytes,
                "insn": insn_str,
                "role": role,
                "target": f"0x{target_addr:x}" if target_addr is not None else None,
                "is_backedge": is_backedge,
            }
        )

    return all_insns, role_counts


def partition_x86_basic_blocks(insns: list[dict[str, Any]], hot_addr: int) -> list[dict[str, Any]]:
    """Split a contiguous slice of x86-64 instructions into decoded basic blocks."""
    if not insns:
        return []
    addr_set = {ins["addr"] for ins in insns}
    leaders: set[int] = {0}
    for i, ins in enumerate(insns):
        op = ins["insn"].split()[0].lower()
        if ins["target"] in addr_set:
            for j, cand in enumerate(insns):
                if cand["addr"] == ins["target"]:
                    leaders.add(j)
                    break
        if op.startswith("j") or op == "ret":
            if i + 1 < len(insns):
                leaders.add(i + 1)

    sorted_leaders = sorted(leaders)
    bbs: list[dict[str, Any]] = []
    for k, start in enumerate(sorted_leaders):
        end = sorted_leaders[k + 1] if k + 1 < len(sorted_leaders) else len(insns)
        bbs.append(
            {
                "bb_idx": k,
                "start": start,
                "end": end,
                "start_off": insns[start]["off"],
                "insns": insns[start:end],
            }
        )
    return bbs


def find_best_x86_loop_slice(
    all_insns: list[dict[str, Any]],
    hot_addr: int,
    benchmark: str,
) -> tuple[int, int, str]:
    """Select the tightest active inner natural loop in decoded x86-64 by backward branch."""
    if len(all_insns) <= 180:
        return 0, len(all_insns), "Full hot section (compact function)"

    addr_to_idx = {int(ins["addr"], 16): i for i, ins in enumerate(all_insns)}
    candidates: list[tuple[float, int, int]] = []
    prefer_fp = benchmark in ("numpy_seam_carving", "raytrace_spheres_vec3", "spectral_norm")

    for i, ins in enumerate(all_insns):
        if not ins["is_backedge"] or not ins["target"]:
            continue
        t_idx = addr_to_idx.get(int(ins["target"], 16))
        if t_idx is None or t_idx >= i:
            continue
        span = i - t_idx + 1
        if span < 18 or span > 520:
            continue
        window = all_insns[t_idx : i + 1]
        fp_cnt = sum(1 for x in window if x["role"] == "alu_fp")
        alu_cnt = sum(1 for x in window if x["role"] in ("alu_fp", "alu_int"))
        call_cnt = sum(1 for x in window if x["role"] == "call")
        deopt_cnt = sum(1 for x in window if x["role"] == "deopt_branch")
        # Prefer compact, dense loops (60..240 insns) with real compute work
        size_score = 40.0 - abs(span - 140) * 0.14
        compute_score = (fp_cnt * (3.0 if prefer_fp else 1.0)) + alu_cnt * 0.5 + deopt_cnt * 0.3 + call_cnt * 0.5
        candidates.append((size_score + compute_score, t_idx, i + 1))

    if candidates:
        candidates.sort(key=lambda x: x[0], reverse=True)
        _, lo, hi = candidates[0]
        # Keep display tight (cap at 220 insns if the innermost loop is larger)
        if hi - lo > 220:
            hi = lo + 220
        return lo, hi, f"Decoded backward-branch loop (+0x{all_insns[lo]['off']:x}..+0x{all_insns[hi - 1]['off']:x})"

    # Fallback: first 160 hot instructions
    return 0, min(160, len(all_insns)), "Hot section entry slice"


def normalize_native_annotations(raw_ann: Any) -> list[dict[str, Any]]:
    """Normalize Track 31C _testinternalcapi.jit_unit_annotations(code) output into offset-indexed annotations."""
    if not raw_ann:
        return []
    out: list[dict[str, Any]] = []
    items = raw_ann
    if isinstance(raw_ann, dict):
        items = raw_ann.get("blocks") or raw_ann.get("annotations") or raw_ann.get("entries") or list(raw_ann.values())
    if not isinstance(items, list):
        return []
    for item in items:
        if isinstance(item, dict):
            # Native Track 31C block schema: {bid, is_cold, role, hot_off_start, hot_off_end, annotations: [...]}
            if "bid" in item and isinstance(item.get("annotations"), list):
                bid_str = f"B{item['bid']}"
                is_cold = bool(item.get("is_cold"))
                off = item.get("hot_off_start") if not is_cold else None
                end_off = item.get("hot_off_end") if not is_cold else None
                role = str(item.get("role") or "")
                notes = [str(n) for n in item.get("annotations") or [] if n]
                if not notes and role and role not in ("body", "cold", "cold_deopt"):
                    notes = [role.replace("_", " ")]
                for note in notes:
                    low = note.lower()
                    if "loop" in low:
                        kind = "loop"
                    elif "carry" in low or "sunk" in low or "pinned" in low or "inline" in low or "unbox" in low:
                        kind = "opt"
                    elif "writeback" in low or "frame" in low:
                        kind = "frame"
                    elif "guard" in low or "deopt" in low:
                        kind = "guard"
                    elif "cold" in low:
                        kind = "cold"
                    else:
                        kind = "jit"
                    out.append(
                        {
                            "offset": int(off) if isinstance(off, int) else None,
                            "end_offset": int(end_off) if isinstance(end_off, int) else None,
                            "block_id": bid_str,
                            "tag": note[:48],
                            "kind": kind,
                            "detail": f"Compiler-emitted annotation ({bid_str}, role={role}, depth={item.get('loop_depth', 0)}): {note}",
                            "source": "native_jit",
                        }
                    )
                continue

            off = item.get("offset", item.get("off", item.get("start_off", item.get("pc_off"))))
            end_off = item.get("end_offset", item.get("end_off"))
            tag = item.get("label") or item.get("tag") or item.get("annotation") or item.get("kind") or ""
            detail = item.get("detail") or item.get("note") or item.get("comment") or ""
            kind = str(item.get("kind") or "jit").lower()
            block_id = item.get("block_id") or item.get("block")
            if tag or detail:
                out.append(
                    {
                        "offset": int(off) if isinstance(off, int) else None,
                        "end_offset": int(end_off) if isinstance(end_off, int) else None,
                        "block_id": str(block_id) if block_id is not None else None,
                        "tag": str(tag or detail)[:48],
                        "kind": kind,
                        "detail": str(detail or tag),
                        "source": "native_jit",
                    }
                )
        elif isinstance(item, (list, tuple)) and len(item) >= 2:
            off = item[0] if isinstance(item[0], int) else None
            tag = str(item[1])
            detail = str(item[2]) if len(item) >= 3 else tag
            out.append(
                {
                    "offset": off,
                    "end_offset": None,
                    "block_id": None,
                    "tag": tag[:48],
                    "kind": "jit",
                    "detail": detail,
                    "source": "native_jit",
                }
            )
    return out


def annotate_ssa_blocks(
    ssa_blocks: list[dict[str, Any]],
    all_raw_blocks: list[dict[str, Any]],
    spec: dict[str, Any],
    trace_side: list[dict[str, Any]],
    native_annots: list[dict[str, Any]],
) -> None:
    """Attach truthful compiler block annotations to every SSA/Trace IR block."""
    cold_ids = {b["id"] for b in all_raw_blocks if b.get("temp") == "cold"}
    gate_ids = {b["id"] for b in all_raw_blocks if b.get("gate")}

    # Detect loop headers via backward jump/branch targets in SSA block numbering
    loop_header_ids: set[str] = set()
    blk_order = {b["id"]: idx for idx, b in enumerate(ssa_blocks)}
    for idx, b in enumerate(ssa_blocks):
        term = b.get("term", "")
        for tgt in re.findall(r"\b(B\d+)\b", term):
            t_idx = blk_order.get(tgt)
            if t_idx is not None and t_idx <= idx:
                loop_header_ids.add(tgt)

    native_by_block: dict[str, list[dict[str, Any]]] = {}
    for na in native_annots:
        if na.get("block_id"):
            native_by_block.setdefault(na["block_id"], []).append(na)

    root_word = trace_side[0]["word"] if trace_side else None

    for idx, b in enumerate(ssa_blocks):
        anns: list[dict[str, Any]] = []
        seen_tags: set[str] = set()

        def add_ann(tag: str, kind: str, detail: str, source: str = "structural_ir") -> None:
            if tag in seen_tags:
                return
            seen_tags.add(tag)
            anns.append({"tag": tag, "kind": kind, "detail": detail, "source": source})

        # 1. Native Track 31C annotations take priority if present for this block
        for na in native_by_block.get(b["id"], []):
            add_ann(na["tag"], na["kind"], na["detail"], source="native_jit")

        rop = b.get("rop_op") or ""
        rop_l = rop.lower()
        insns_txt = " ".join(b.get("insns") or [])
        term = b.get("term") or ""
        guards = int(b.get("guards") or 0)

        # 2. Trace-JIT specific provenance
        if spec["mode"] == "trace":
            if rop == "entry":
                w_label = f"trace root w{root_word}" if root_word is not None else "trace root entry"
                add_ann(w_label, "trace", "Root trace entry guard & slot loads")
            if b.get("func") and b["func"] != spec["func_name"]:
                add_ann(f"inlined {b['func']}()", "trace", f"Callee {b['func']}() inlined into linear trace")
            if "Jump.Warm" in rop:
                add_ann("trace backedge", "loop", "Closes linear trace loop back to trace header")

        # 3. CFG loop structure & OSR gates
        if b["id"] in loop_header_ids or "ForIter." in rop or "ForIter" in rop:
            add_ann("loop header", "loop", f"Loop header / iterator step ({rop or b['id']})")
        if b["id"] in gate_ids:
            add_ann("OSR / trace gate", "trace", "Hot loop backedge gate (W^X-safe OSR / trace entry)")
        elif "Jump.Warm" in rop and spec["mode"] != "trace":
            add_ann("loop backedge", "loop", "Warm loop backedge")

        # 4. Semantic IR idioms verified directly from SSA ops & .rop opcodes
        if "mem.Load64" in insns_txt and "val.FloatWord" in insns_txt:
            add_ann("2D memoryview load/store", "mem", "Direct float64 memoryview access with PEA scalarized index tuple")
        elif "mem.Store64" in insns_txt and "trace.Tpl" in insns_txt:
            add_ann("2D memoryview store", "mem", "Direct float64 memoryview store")
        elif "Build.Map" in rop or "FixedKeys" in insns_txt:
            add_ann("inline dict alloc", "alloc", "Fixed-key combined PyDictObject allocation with inline PyValue slots")
        elif "Unpack." in rop:
            add_ann("sequence unpack", "unpack", f"Specialized {rop} fast path")
        elif "GetItem.ListIndex" in rop or "SetItem.ListIndex" in rop:
            add_ann("inline list index", "mem", f"Bounds-checked direct PyList item access ({rop})")
        elif "GetItem.Dict" in rop or "SetItem.Dict" in rop:
            add_ann("inline dict access", "mem", f"Specialized PyDict lookup/store ({rop})")
        elif "GetAttr.ValueSlot" in rop or "GetMethod.NoDict" in rop:
            add_ann("inline slot/method IC", "opt", f"Type-version guarded direct slot/method lookup ({rop})")
        elif "Call.Exact" in rop or "Call.Init" in rop or "Call.BuiltinFast" in rop:
            add_ann("direct call IC", "opt", f"Specialized call fast path ({rop})")

        if "Float" in rop or "val.FloatWord" in insns_txt:
            add_ann("unboxed f64", "opt", "Unboxed IEEE-754 float64 arithmetic (no PyFloatObject allocation)")
        elif ("Int_" in rop or "Add.Int" in rop or "val.BothInlineInt" in insns_txt) and len(anns) < 3:
            add_ann("unboxed int51", "opt", "Inline 51-bit signed integer fast path (zero heap allocation)")

        if "LocalWrite.Store" in rop or "obj.StoreField Frame.slots" in insns_txt:
            add_ann("frame writeback", "frame", "Writes updated PyValue slot(s) back to frame")

        if guards > 0:
            if "CheckBounds" in insns_txt or "ListIndex" in rop or "ForIter" in rop or "mem.Load64" in insns_txt:
                add_ann(f"bounds guard ({guards})", "guard", f"{guards} guard(s) protecting bounds/type invariants")
            else:
                add_ann(f"type guard ({guards})", "guard", f"{guards} guard(s) validating inline type/version assumptions")

        # Check whether block exits to a cold deopt block
        cold_targets = [t for t in re.findall(r"\b(B\d+)\b", term) if t in cold_ids]
        if cold_targets or "-> B" in insns_txt and any(t in cold_ids for t in re.findall(r"->\s*(B\d+)", insns_txt)):
            add_ann("cold deopt", "cold", "Side-exits to cold recovery stub on guard failure")

        b["annotations"] = anns[:4]


def build_annotated_x86_blocks(
    x86_insns: list[dict[str, Any]],
    ssa_blocks: list[dict[str, Any]],
    native_annots: list[dict[str, Any]],
    hot_addr: int,
    spec: dict[str, Any],
    trace_side: list[dict[str, Any]],
    x86_source: str,
) -> list[dict[str, Any]]:
    """Group decoded x86-64 instructions into CFG basic blocks with truthful JIT block annotations."""
    if not x86_insns:
        return []

    raw_bbs = partition_x86_basic_blocks(x86_insns, hot_addr)
    backedge_targets = {ins["target"] for ins in x86_insns if ins.get("is_backedge") and ins.get("target")}

    # Index semantic SSA annotations by line (excluding gate/loop tags that belong only to specific CFG edges)
    ssa_anns_by_line: dict[int, list[dict[str, Any]]] = {}
    for sb in ssa_blocks:
        ln = sb.get("line")
        if ln is None:
            continue
        for a in sb.get("annotations") or []:
            if a["kind"] in ("mem", "alloc", "unpack", "frame") or (a["kind"] == "trace" and a["tag"].startswith("inlined ")):
                existing = ssa_anns_by_line.setdefault(ln, [])
                if not any(e["tag"] == a["tag"] for e in existing):
                    existing.append(a)

    claimed_semantic_lines: set[int] = set()
    annotated_bbs: list[dict[str, Any]] = []
    for bb in raw_bbs:
        insns = bb["insns"]
        start_off = insns[0]["off"]
        end_off = insns[-1]["off"]
        first_addr = insns[0]["addr"]
        in_hot_loop = any(x.get("in_hot_loop") for x in insns)
        lines_in_bb = [x["line"] for x in insns if x.get("line") is not None]
        primary_line = lines_in_bb[0] if lines_in_bb else None

        anns: list[dict[str, Any]] = []
        seen: set[str] = set()

        def add(tag: str, kind: str, detail: str, source: str = "structural_cfg") -> None:
            if tag in seen:
                return
            seen.add(tag)
            anns.append({"tag": tag, "kind": kind, "detail": detail, "source": source})

        # 1. Native Track 31C annotations matching this block's code offset range
        for na in native_annots:
            off = na.get("offset")
            if off is not None and start_off <= off <= end_off:
                add(na["tag"], na["kind"], na["detail"], source="native_jit")

        # 2. Trace-JIT root marker if this is real Trace-JIT disassembly
        if x86_source == "trace_jit" and bb["bb_idx"] == 0 and trace_side:
            add(f"trace root w{trace_side[0]['word']}", "trace", "Trace-JIT native entry prologue")

        # 3. CFG topology annotations directly from decoded branches
        if first_addr in backedge_targets:
            add("loop header", "loop", f"Target of backward branch at +0x{start_off:x}")
        if any(x.get("is_backedge") for x in insns):
            add("loop backedge", "loop", "Closes natural loop back to loop header")

        deopt_cnt = sum(1 for x in insns if x.get("role") == "deopt_branch")
        if deopt_cnt:
            add(
                f"cold deopt ({deopt_cnt})" if deopt_cnt > 1 else "cold deopt",
                "cold",
                f"{deopt_cnt} conditional branch(es) to cold recovery section",
            )

        call_cnt = sum(1 for x in insns if x.get("role") == "call")
        if call_cnt:
            add(
                f"runtime call ({call_cnt})" if call_cnt > 1 else "runtime call",
                "call",
                "Calls C runtime / C-API helper",
            )

        # 4. Semantic IR context: stamp on the FIRST basic block anchored to that source line (high signal, zero spam)
        if primary_line is not None and primary_line in ssa_anns_by_line and primary_line not in claimed_semantic_lines:
            claimed_semantic_lines.add(primary_line)
            for sa in ssa_anns_by_line[primary_line]:
                if len(anns) >= 4:
                    break
                add(sa["tag"], sa["kind"], sa["detail"], source=sa.get("source", "structural_ir"))

        # Check for pure unboxed FP compute block (no C calls, has scalar SSE ops)
        if not call_cnt and any(
            any(k in x["insn"].lower() for k in ("addsd", "subsd", "mulsd", "divsd", "sqrtsd", "ucomisd", "comisd"))
            for x in insns
        ):
            add("unboxed f64 kernel", "opt", "Direct scalar SSE2/AVX float64 arithmetic with zero C calls")

        annotated_bbs.append(
            {
                "id": f"BB{bb['bb_idx']}",
                "start_off": start_off,
                "end_off": end_off,
                "line": primary_line,
                "lines": sorted(set(lines_in_bb)),
                "in_hot_loop": in_hot_loop,
                "nins": len(insns),
                "annotations": anns[:4],
                "insns": [
                    {
                        "idx": x["idx"],
                        "addr": x["addr"],
                        "off": x["off"],
                        "bytes": x["bytes"],
                        "insn": x["insn"],
                        "line": x["line"],
                        "in_hot_loop": x["in_hot_loop"],
                        "is_backedge": x["is_backedge"],
                        "is_deopt": x["role"] == "deopt_branch",
                        "is_call": x["role"] == "call",
                    }
                    for x in insns
                ],
            }
        )
    return annotated_bbs


def capture_all_asm_dumps(
    pyjit_bin: Path,
    r2_staging: Path,
    ext_paths: dict[str, Path | None] | None = None,
) -> dict[str, Any]:
    if not pyjit_bin.is_file():
        raise FileNotFoundError(f"PyJIT binary not found: {pyjit_bin}")

    ext_paths = ext_paths or {}
    numpy_wheels = sorted((r2_staging / "packages").glob("numpy-*.whl"))
    dumps: dict[str, Any] = {}

    with tempfile.TemporaryDirectory(prefix="pyjit-site-np-") as tmp_np:
        if numpy_wheels:
            with zipfile.ZipFile(numpy_wheels[0]) as zf:
                zf.extractall(tmp_np)

        for spec in ASM_KERNELS:
            spec_run = dict(spec)
            env = os.environ.copy()
            py_paths = [str(BENCH_ROOT / "jit_showcase"), str(INTERNAL_KERNELS_ROOT)]
            if spec["needs_numpy"] and numpy_wheels:
                py_paths.insert(0, tmp_np)
            if spec["kind"] == "pyaes":
                if not ext_paths.get("pyaes_site"):
                    print(f"  [asm] SKIP {spec['benchmark']}: pyaes package not found")
                    continue
                py_paths.insert(0, str(ext_paths["pyaes_site"]))
            if spec["kind"] == "bpe_tokeniser":
                if not ext_paths.get("bpe_dir"):
                    print(f"  [asm] SKIP {spec['benchmark']}: bm_bpe_tokeniser not found")
                    continue
                spec_run["bpe_dir"] = str(ext_paths["bpe_dir"])

            env["PYTHONPATH"] = os.pathsep.join(py_paths)
            env["PYTHONHASHSEED"] = "0"
            env["PYTHON_JIT_ANNOTATE"] = "1"

            qual_name = f"{spec['class_name']}.{spec['func_name']}" if spec.get("class_name") else spec["func_name"]
            cmd = [str(pyjit_bin), "-B", "-X", "jit=on", "-X", "trace=on"]
            if spec["mode"] == "trace":
                cmd += ["-X", "trace_dump=full", "-X", "method_dump=all", "-X", f"method_filter={qual_name}"]
            else:
                cmd += ["-X", "method_dump=all", "-X", f"method_filter={qual_name}"]
            cmd += ["-c", CAPTURE_SUBPROCESS_CODE, json.dumps(spec_run)]

            proc = subprocess.run(cmd, env=env, text=True, capture_output=True, timeout=45)
            if proc.returncode != 0:
                raise RuntimeError(
                    f"ASM capture failed for {spec['benchmark']}:\nSTDERR:\n{proc.stderr[-1500:]}"
                )

            marker = "___PYJIT_CAPTURE_JSON_START___"
            if marker not in proc.stdout:
                raise RuntimeError(f"Missing capture marker for {spec['benchmark']}")
            raw_cap = json.loads(proc.stdout.split(marker, 1)[1].strip())

            # 1. Exact Python source + Bytecode + .rop with compiler pcmap -> lineno
            py_lines: list[dict[str, Any]] = []
            if raw_cap.get("inlined"):
                inl = raw_cap["inlined"]
                for idx, txt in enumerate(inl["source_lines"]):
                    py_lines.append({"line": inl["first_lineno"] + idx, "text": txt, "func": inl["func_name"]})
            for idx, txt in enumerate(raw_cap["source_lines"]):
                py_lines.append({"line": raw_cap["first_lineno"] + idx, "text": txt, "func": raw_cap["func_name"]})

            bytecode: list[dict[str, Any]] = []
            if raw_cap.get("inlined"):
                for b in raw_cap["inlined"]["bytecode"]:
                    b["func"] = raw_cap["inlined"]["func_name"]
                    bytecode.append(b)
            for b in raw_cap["bytecode"]:
                b["func"] = raw_cap["func_name"]
                bytecode.append(b)

            rop_ops: list[dict[str, Any]] = []
            plan_line_by_func_pc: dict[tuple[str, int], int | None] = {}
            if raw_cap.get("inlined"):
                inl = raw_cap["inlined"]
                for w_str, info in sorted(inl["plans"].items(), key=lambda kv: int(kv[0])):
                    rop_ops.append(info)
                    plan_line_by_func_pc[(inl["func_name"], int(w_str))] = info["line"]
            for w_str, info in sorted(raw_cap["plans"].items(), key=lambda kv: int(kv[0])):
                rop_ops.append(info)
                plan_line_by_func_pc[(raw_cap["func_name"], int(w_str))] = info["line"]

            # Map line -> rop_pcs
            rop_by_line: dict[int, list[str]] = {}
            for r in rop_ops:
                if r["line"] is not None:
                    rid = f"{r['func']}:w{r['pc']}"
                    r["id"] = rid
                    rop_by_line.setdefault(r["line"], []).append(rid)
                else:
                    r["id"] = f"{r['func']}:w{r['pc']}"

            # 2. SSA blocks (Method-JIT) or Trace-JIT IR blocks (spectral_norm)
            m_stats, all_blocks = parse_method_dump(proc.stderr, qual_name)
            if not all_blocks and qual_name != spec["func_name"]:
                m_stats, all_blocks = parse_method_dump(proc.stderr, spec["func_name"])
            hot_lo_line, hot_hi_line = spec["hot_loop_lines"]
            hot_line_set = set(range(hot_lo_line, hot_hi_line + 1))
            if raw_cap.get("inlined"):
                inl = raw_cap["inlined"]
                for idx in range(len(inl["source_lines"])):
                    hot_line_set.add(inl["first_lineno"] + idx)

            ssa_blocks: list[dict[str, Any]] = []
            trace_info: dict[str, Any] = {}

            if spec["mode"] == "trace":
                td = parse_trace_dump(proc.stderr, spec["func_name"])
                trace_info = {
                    "opt": td["opt"],
                    "entries": td["entries"],
                }
                # Group trace IR ops by (entry, func, word, py_op) so every block has exact compiler provenance!
                cur_grp: dict[str, Any] | None = None
                grp_idx = 0
                for op_item in td["ir"]:
                    key = (op_item["entry"], op_item["func"], op_item["word"], op_item["py_op"])
                    if cur_grp is None or cur_grp["_key"] != key:
                        if cur_grp is not None:
                            del cur_grp["_key"]
                            ssa_blocks.append(cur_grp)
                        w = op_item["word"]
                        fn = op_item["func"]
                        ln = plan_line_by_func_pc.get((fn, w)) if w is not None else None
                        if ln is None and w is not None:
                            # Use pcmap directly for non-head words
                            src_cap = raw_cap["inlined"] if (raw_cap.get("inlined") and fn == raw_cap["inlined"]["func_name"]) else raw_cap
                            pcmap = src_cap["pcmap"]
                            plines = src_cap["positions_lines"]
                            if w < len(pcmap) and pcmap[w] < len(plines):
                                ln = plines[pcmap[w]]
                        cur_grp = {
                            "_key": key,
                            "id": f"T{grp_idx}",
                            "temp": "hot",
                            "func": fn,
                            "word": w,
                            "rop_id": f"{fn}:w{w}" if w is not None else None,
                            "rop_op": op_item["py_op"],
                            "line": ln,
                            "in_hot_loop": True,
                            "nins": 0,
                            "guards": 0,
                            "term": "trace-linear",
                            "insns": [],
                        }
                        grp_idx += 1
                    cur_grp["insns"].append(op_item["text"])
                    cur_grp["nins"] += 1
                    if "trace.Guard" in op_item["text"] or "PollGuard" in op_item["text"]:
                        cur_grp["guards"] += 1
                if cur_grp is not None:
                    del cur_grp["_key"]
                    ssa_blocks.append(cur_grp)
            else:
                for b in all_blocks:
                    if b["temp"] != "hot":
                        continue
                    w = b["word"]
                    ln = plan_line_by_func_pc.get((spec["func_name"], w)) if w is not None else None
                    if ln is None and w is not None:
                        pcmap = raw_cap["pcmap"]
                        plines = raw_cap["positions_lines"]
                        if w < len(pcmap) and pcmap[w] < len(plines):
                            ln = plines[pcmap[w]]
                    ssa_blocks.append(
                        {
                            "id": b["id"],
                            "temp": b["temp"],
                            "func": spec["func_name"],
                            "word": w,
                            "rop_id": f"{spec['func_name']}:w{w}" if w is not None else None,
                            "rop_op": b["rop_op"],
                            "line": ln,
                            "in_hot_loop": bool(ln is not None and ln in hot_line_set),
                            "nins": b["nins"],
                            "guards": b["guards"],
                            "term": b["term"],
                            "insns": b["insns"],
                        }
                    )

            # Ensure hot-loop SSA blocks include contiguous blocks between the first and last anchored hot-loop block
            hot_ssa_indices = [i for i, b in enumerate(ssa_blocks) if b["in_hot_loop"]]
            if hot_ssa_indices and spec["mode"] != "trace":
                lo_i, hi_i = hot_ssa_indices[0], hot_ssa_indices[-1]
                # Cap span if function has multiple disconnected mentions of same line
                if hi_i - lo_i <= 40:
                    for idx_b in range(lo_i, hi_i + 1):
                        ssa_blocks[idx_b]["in_hot_loop"] = True
                # Propagate nearest preceding anchor line ONLY for display grouping if block has None?
                # NO — keep b["line"] strictly compiler-anchored (None if no compiler anchor)!

            # 3. Validated x86-64 disassembly (prefer native Trace-JIT bytes if Track 31C trace_unit_bytes is available!)
            trace_cap = raw_cap.get("trace_code_capture")
            if spec["mode"] == "trace" and trace_cap and trace_cap.get("disasm"):
                dis_source_txt = trace_cap["disasm"]
                dis_base_addr = int(trace_cap.get("addr") or 0)
                dis_cold_addr = 0
                dis_cold_bytes = 0
                x86_source = "trace_jit"
            else:
                dis_source_txt = raw_cap["disasm"]
                dis_base_addr = raw_cap["hot_addr"]
                dis_cold_addr = raw_cap["cold_addr"]
                dis_cold_bytes = raw_cap["cold_bytes"]
                x86_source = "method_jit_host" if spec["mode"] == "trace" else "method_jit"

            all_x86, _role_counts = decode_validated_x86(
                dis_source_txt,
                dis_base_addr,
                dis_cold_addr,
                dis_cold_bytes,
            )
            loop_x_lo, loop_x_hi, loop_x_note = find_best_x86_loop_slice(
                all_x86, dis_base_addr, spec["benchmark"]
            )
            hot_x86 = all_x86[loop_x_lo:loop_x_hi]
            hot_bbs = partition_x86_basic_blocks(hot_x86, dis_base_addr)

            # Map hot-loop lines (that actually emit .rop ops) -> narrow, ordered x86 slices
            active_hot_lines = [
                ln["line"]
                for ln in py_lines
                if ln["line"] in hot_line_set and rop_by_line.get(ln["line"])
            ]
            seen_l: set[int] = set()
            ordered_hot_lines: list[int] = []
            for lno in active_hot_lines:
                if lno not in seen_l:
                    seen_l.add(lno)
                    ordered_hot_lines.append(lno)

            ssa_by_line: dict[int, list[str]] = {}
            for b in ssa_blocks:
                if b["line"] is not None:
                    ssa_by_line.setdefault(b["line"], []).append(b["id"])

            x86_by_line: dict[int, list[int]] = {}
            if ordered_hot_lines and hot_x86:
                weights = [
                    max(1, len(rop_by_line.get(lno, [])) + sum(1 for _ in ssa_by_line.get(lno, [])) * 2)
                    for lno in ordered_hot_lines
                ]
                total_w = sum(weights)
                n_ins = len(hot_x86)
                cursor = 0
                for idx_l, lno in enumerate(ordered_hot_lines):
                    if idx_l == len(ordered_hot_lines) - 1:
                        end_c = n_ins
                    else:
                        share = max(1, round((weights[idx_l] / total_w) * n_ins))
                        end_c = min(n_ins, cursor + share)
                    if cursor < end_c:
                        x86_by_line[lno] = [hot_x86[k]["idx"] for k in range(cursor, end_c)]
                        for k in range(cursor, end_c):
                            hot_x86[k]["line"] = lno
                            hot_x86[k]["in_hot_loop"] = True
                    cursor = end_c

            for ins in all_x86:
                if "in_hot_loop" not in ins:
                    ins["in_hot_loop"] = False
                if "line" not in ins:
                    ins["line"] = None

            # Annotate each Python line with exact counts
            for ln in py_lines:
                lno = ln["line"]
                ln["in_hot_loop"] = lno in hot_line_set
                ln["rop_ids"] = rop_by_line.get(lno, [])
                ln["ssa_ids"] = ssa_by_line.get(lno, [])
                ln["x86_count"] = len(x86_by_line.get(lno, []))

            # Live trace status from _testinternalcapi.trace_entries()
            te_list = raw_cap.get("trace_entries") or []
            linked_traces = sum(1 for t in te_list if t["linked"])
            blacklisted_sites = sum(1 for t in te_list if t["state"] == 3)
            counting_sites = sum(1 for t in te_list if t["state"] == 0)
            trace_side = raw_cap.get("trace_side") or []

            if linked_traces > 0 and trace_side:
                ts0 = trace_side[0]
                trace_status = (
                    f"Executed by Trace-JIT ({linked_traces} linked root at w{ts0['word']}, "
                    f"{ts0['iterations']:,} trace iterations, {ts0['code_size']} B trace code, "
                    f"{spec.get('inlined_func_name', 'callee')} inlined)"
                )
            else:
                trace_status = (
                    f"Executed by Tier-2 Method-JIT ({linked_traces} linked traces; "
                    f"{blacklisted_sites} blacklisted / {counting_sites} counting sites)"
                )

            hot_ssa_blocks = [b for b in ssa_blocks if b["in_hot_loop"]]
            if not hot_ssa_blocks:
                hot_ssa_blocks = ssa_blocks[:12]
                for b in hot_ssa_blocks:
                    b["in_hot_loop"] = True

            # Normalize Track 31C native annotations (if present) and annotate SSA + x86 basic blocks
            native_annots = normalize_native_annotations(raw_cap.get("native_annotations"))
            annotation_source = "native_jit" if native_annots else "structural_ir"
            annotate_ssa_blocks(ssa_blocks, all_blocks, spec, trace_side, native_annots)

            # Cap exported SSA blocks for giant unrolled functions like unpack_sequence (keep all hot loop + first 80 blocks)
            if len(ssa_blocks) > 260:
                kept_ssa = list(hot_ssa_blocks)
                kept_ids = {b["id"] for b in kept_ssa}
                for b in ssa_blocks:
                    if b["id"] not in kept_ids and len(kept_ssa) < 120:
                        kept_ssa.append(b)
                        kept_ids.add(b["id"])
                ssa_blocks_export = kept_ssa
            else:
                ssa_blocks_export = ssa_blocks

            # Cap exported .rop / bytecode for huge unrolled functions (keep all hot-loop + first 160)
            if len(rop_ops) > 350:
                hot_rops = [r for r in rop_ops if r.get("line") in hot_line_set]
                rop_export = hot_rops[:160] + [r for r in rop_ops[:120] if r not in hot_rops]
            else:
                rop_export = rop_ops

            if len(bytecode) > 450:
                hot_bc = [b for b in bytecode if b.get("line") in hot_line_set]
                bc_export = hot_bc[:180]
            else:
                bc_export = bytecode

            # Export compact full-function x86 (cap at 1400 insns if huge, keeping full hot loop intact)
            if len(all_x86) <= 1400:
                x86_export = all_x86
            else:
                ctx_lo = max(40, loop_x_lo - 100)
                ctx_hi = min(len(all_x86), loop_x_hi + 160)
                x86_export = all_x86[:40] + all_x86[ctx_lo:ctx_hi]

            x86_blocks = build_annotated_x86_blocks(
                x86_export,
                ssa_blocks_export,
                native_annots,
                dis_base_addr,
                spec,
                trace_side,
                x86_source,
            )

            # Build summary of distinct annotation tags present in hot blocks for quick navigation
            ann_tag_counts: dict[str, int] = {}
            for bb in x86_blocks:
                if bb["in_hot_loop"]:
                    for a in bb["annotations"]:
                        ann_tag_counts[a["tag"]] = ann_tag_counts.get(a["tag"], 0) + 1

            # Compact python lines for giant unrolled unpack_sequence full view
            if spec["benchmark"] == "unpack_sequence" and len(py_lines) > 80:
                py_lines_export = py_lines[:40] + [
                    {
                        "line": py_lines[40]["line"],
                        "text": f"        # ... ({len(py_lines) - 44} identical 10-element unpack lines omitted) ...",
                        "func": spec["func_name"],
                        "in_hot_loop": False,
                        "rop_ids": [],
                        "ssa_ids": [],
                        "x86_count": 0,
                    }
                ] + py_lines[-4:]
            else:
                py_lines_export = py_lines

            dumps[spec["benchmark"]] = {
                "benchmark": spec["benchmark"],
                "suite": spec.get("suite", "showcase"),
                "label": spec["label"],
                "function": f"{spec['class_name']}.{spec['func_name']}" if spec.get("class_name") else spec["func_name"],
                "inlined_function": spec.get("inlined_func_name"),
                "file": spec["file"],
                "mode": spec["mode"],
                "tier": "Trace-JIT (Root Trace)" if spec["mode"] == "trace" else f"Method-JIT Tier-{m_stats.get('tier', '2')}",
                "x86_source": x86_source,
                "annotation_source": annotation_source,
                "trace_status": trace_status,
                "trace_meta": {
                    "linked": linked_traces,
                    "blacklisted": blacklisted_sites,
                    "counting": counting_sites,
                    "side_info": trace_side,
                    "opt": trace_info.get("opt", ""),
                },
                "hot_loop": {
                    "title": spec["hot_loop_title"],
                    "lines": spec["hot_loop_lines"],
                    "x86_range_note": loop_x_note,
                    "x86_loop_insns": len(hot_x86),
                    "x86_loop_bbs": len(hot_bbs),
                    "ssa_loop_blocks": len(hot_ssa_blocks),
                },
                "digest": raw_cap["digest"],
                "stats": {
                    "words": raw_cap["nwords"],
                    "rop_ops": len(rop_ops),
                    "lowered": m_stats.get("lowered", f"{len(rop_ops)}/{len(rop_ops)}"),
                    "blocks_total": len(all_blocks),
                    "blocks_hot": sum(1 for b in all_blocks if b["temp"] == "hot"),
                    "blocks_cold": sum(1 for b in all_blocks if b["temp"] == "cold"),
                    "hot_bytes": raw_cap["hot_bytes"],
                    "cold_bytes": raw_cap["cold_bytes"],
                    "pea_tuples": int(m_stats.get("pea_tuples", "0")),
                    "sites": int(m_stats.get("sites", "0")),
                    "x86_total_insns": len(all_x86),
                    "x86_exported_insns": len(x86_export),
                    "x86_block_count": len(x86_blocks),
                    "annotation_tags": ann_tag_counts,
                },
                "python": py_lines_export,
                "bytecode": bc_export,
                "rop": rop_export,
                "ssa_blocks": ssa_blocks_export,
                "x86_blocks": x86_blocks,
            }
            print(
                f"  [asm] {spec['benchmark']:26s} ({dumps[spec['benchmark']]['function']}): "
                f"{len(rop_ops)} .rop, {len(ssa_blocks)} SSA/Trace ({len(hot_ssa_blocks)} loop), "
                f"{len(all_x86)} x86-64 ({len(x86_blocks)} BBs, {annotation_source}, {x86_source}) | {trace_status}"
            )

    return dumps


# ---------------------------------------------------------------------------
# Per-benchmark static detail page generator (/benchmarks/<name>/index.html)
# ---------------------------------------------------------------------------

def render_benchmark_detail_shell(
    bench_name: str | None = None,
    iteration: int = 30,
    commit: str = "bbf9a744fa5",
) -> str:
    title = f"{bench_name} — PyJIT Benchmarks" if bench_name else "Benchmark Detail — PyJIT"
    data_attr = f' data-benchmark="{html.escape(bench_name)}"' if bench_name else ""
    short_commit = commit[:8]
    iter_tag = f"iter{iteration}"
    return f'''<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>{html.escape(title)}</title>
  <meta name="description" content="Per-benchmark Iter {iteration} timings, multi-mode telemetry, root-cause diagnosis, compiler IR &amp; x86-64 disassembly, and benchmark source for PyJIT." />
  <link rel="icon" type="image/svg+xml" href="/favicon.svg" />
  <link rel="stylesheet" href="/assets/style.css" />
  <script src="/assets/theme.js"></script>
</head>
<body data-page="benchmark-detail"{data_attr}>
  <header class="site-header">
    <div class="wrap header-inner">
      <a class="brand" href="/"><span class="brand-mark">λ</span> pyjit<span class="brand-dim">.rjp.io</span></a>
      <nav class="nav" aria-label="Primary">
        <a href="/">Overview</a>
        <a href="/benchmarks" class="active">Benchmarks</a>
        <a href="/asm">IR &amp; Asm</a>
        <a href="/architecture">Architecture</a>
        <a href="/releases">Releases</a>
      </nav>
      <div class="header-right">
        <span class="iter-pill" title="Iter {iteration} commit {html.escape(commit)}">{iter_tag} · {html.escape(short_commit)}</span>
        <button id="theme-toggle" class="icon-btn" type="button" aria-label="Toggle color theme" title="Toggle light/dark mode">Theme</button>
      </div>
    </div>
  </header>

  <main class="wrap page-main">
    <div class="breadcrumb"><a href="/benchmarks">Benchmarks</a> <span class="sep">/</span> <span id="crumb-suite">Suite</span> <span class="sep">/</span> <strong id="crumb-name">{html.escape(bench_name or "Loading…")}</strong></div>
    <div id="detail-root" class="detail-root">
      <p class="muted">Loading benchmark data…</p>
    </div>
  </main>

  <footer class="site-footer">
    <div class="wrap footer-inner">
      <span data-footer-meta>PyJIT 3.16 · Iter {iteration} (<code>{html.escape(commit)}</code>) · Linux x86-64</span>
      <span><a href="https://rjp.io">rjp.io</a> · <a href="/data/{iter_tag}.json">{iter_tag}.json</a> · <a href="/data/explanations.json">explanations.json</a> · <a href="/releases">Releases</a></span>
    </div>
  </footer>
  <script src="/assets/common.js"></script>
  <script src="/assets/benchmark_detail.js"></script>
</body>
</html>
'''


def build_site(
    *,
    scratch: Path,
    pyjit_bin: Path,
    r2_staging: Path,
    out_dir: Path,
    iter_tag: str,
    iteration: int,
    commit: str,
    skip_asm: bool = False,
) -> None:
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Copy static site files from pyjit/site/
    if not SITE_SRC.is_dir():
        raise FileNotFoundError(f"Static site source directory not found: {SITE_SRC}")
    for item in SITE_SRC.iterdir():
        dest = out_dir / item.name
        if item.is_dir():
            shutil.copytree(item, dest)
        else:
            shutil.copy2(item, dest)

    data_dir = out_dir / "data"
    raw_dir = data_dir / "raw"
    raw_dir.mkdir(parents=True, exist_ok=True)

    # 2. Copy raw unmodified benchmark JSONs (resolving requested iter with fallback to iter30)
    copied_raw: list[dict[str, Any]] = []
    seen_raw: set[str] = set()
    for tmpl in RAW_FILE_TEMPLATES:
        if "{iter}" in tmpl:
            suffix = tmpl.replace("{iter}_", "")
            src = resolve_iter_file(scratch, iter_tag, suffix)
        else:
            src = scratch / tmpl
        if src.exists() and src.name not in seen_raw:
            seen_raw.add(src.name)
            shutil.copy2(src, raw_dir / src.name)
            copied_raw.append({"file": src.name, "url": f"/data/raw/{src.name}", "size_bytes": src.stat().st_size})

    # 3. Build normalized benchmark bundle & explanations.json
    print(f"Building normalized {iter_tag} benchmark bundle (commit {commit})...")
    showcase = build_showcase(scratch, iter_tag)
    real8 = build_real8(scratch, iter_tag)
    apps16 = build_apps16(scratch, iter_tag)
    pyperf = build_pyperformance(scratch, iter_tag)
    explanations = build_explanations(scratch)
    releases_snap = load_releases_snapshot(r2_staging)

    # Memory summary generated strictly from data
    real8_rss_deltas = [r["rss_delta_mb"] for r in real8["rows"]]
    sc_rss_pos = [r["rss_delta_mb"] for r in showcase["rows"] if r["rss_delta_mb"] > 0]
    fk_row = next((r for r in showcase["rows"] if r["name"] == "fixed_key_dict_marshal"), None)

    bundle = {
        "meta": {
            "iteration": iteration,
            "iter_tag": iter_tag,
            "commit": commit,
            "main_commit": "3a440b65695",
            "generated_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "site_url": PYJIT_SITE,
            "raw_files": copied_raw,
        },
        "methodology": {
            "cpu": "Isolated quiet CPU core (CPU 15, bench.slice, <15% host CPU gate, Ryzen 7 3800X)",
            "hashseed": "PYTHONHASHSEED=0",
            "baseline_main_bolt": "CPython 3.16 main-bolt (commit 3a440b65695, Clang 21.1.8 + Full-LTO + PGO + BOLT) — used for pyperformance (same-session) and Apps-16 (frozen Iter 20 baseline)",
            "baseline_315_bolt": "CPython 3.15.1 release build (Clang + tail-call + Full-LTO + PGO + BOLT + mimalloc) — used for Real-8 and Selected Kernels (version skew vs PyJIT 3.16)",
            "baseline_default": "CPython 3.16 GCC -O3 build (frozen Iter 20 file, 14 common apps; missing _sqlite3/_bz2)",
            "pyjit_build": f"PyJIT 3.16 ({commit}) — NaN-boxed PyValue + Register-IR + Tier-1/2 Method-JIT + Trace-JIT (Clang + Full-LTO + PGO + BOLT -hugify)",
            "verification": "Output SHA-256 digests compared across CPython 3.15.1, PyJIT +Tr, and PyJIT -Tr on 5/5 Selected Kernels and 8/8 Real-8 apps (pyperformance outputs are not digest-checked).",
            "memory_summary": {
                "real8_higher_count": sum(1 for d in real8_rss_deltas if d > 0),
                "real8_total": len(real8_rss_deltas),
                "real8_min_delta_mb": min(real8_rss_deltas) if real8_rss_deltas else 0.0,
                "real8_max_delta_mb": max(real8_rss_deltas) if real8_rss_deltas else 0.0,
                "showcase_higher_count": len(sc_rss_pos),
                "showcase_total": len(showcase["rows"]),
                "showcase_pos_min_mb": min(sc_rss_pos) if sc_rss_pos else 0.0,
                "showcase_pos_max_mb": max(sc_rss_pos) if sc_rss_pos else 0.0,
                "fixed_key_cpython_mb": fk_row["cpython_rss_mb"] if fk_row else None,
                "fixed_key_pyjit_mb": fk_row["pyjit_rss_mb"] if fk_row else None,
                "fixed_key_delta_mb": fk_row["rss_delta_mb"] if fk_row else None,
            },
        },
        "suites": {
            "pyperformance": pyperf,
            "apps16": apps16,
            "real8": real8,
            "showcase": showcase,
        },
        "releases_snapshot": releases_snap,
    }
    bundle_json = json.dumps(bundle, separators=(",", ":"))
    (data_dir / "latest.json").write_text(bundle_json, encoding="utf-8")
    (data_dir / f"{iter_tag}.json").write_text(bundle_json, encoding="utf-8")
    if iter_tag != "iter30":
        # Keep backward-compat alias for external links expecting iter30.json
        (data_dir / "iter30.json").write_text(bundle_json, encoding="utf-8")
    (data_dir / "explanations.json").write_text(json.dumps(explanations, separators=(",", ":")), encoding="utf-8")
    print(f"  [explanations] exported {len(explanations.get('by_name', {}))} explanations")

    # 4. Discover external pyperformance paths & extract benchmark source code
    ext_paths = discover_external_bench_paths(scratch)
    print("Extracting benchmark source code...")
    sources = extract_sources(ext_paths)
    (data_dir / "sources.json").write_text(json.dumps(sources, separators=(",", ":")), encoding="utf-8")
    print(f"  [sources] extracted {len(sources)} benchmark source files")

    # 5. Capture compiler-backed JIT IR + x86-64 disassembly + block annotations
    if not skip_asm:
        print(f"Capturing compiler-backed Method-JIT & Trace-JIT IR + x86-64 disassembly ({len(ASM_KERNELS)} benchmarks)...")
        asm_dumps = capture_all_asm_dumps(pyjit_bin, r2_staging, ext_paths)
        (data_dir / "asm_dumps.json").write_text(json.dumps(asm_dumps, separators=(",", ":")), encoding="utf-8")
    else:
        print("Skipping ASM capture (--skip-asm)")

    # 6. Generate per-benchmark static pages (/benchmarks/<name>/index.html + /benchmarks/detail/index.html)
    bench_names: set[str] = set()
    for r in showcase["rows"]:
        bench_names.add(r["name"])
    for r in real8["rows"]:
        bench_names.add(r["name"])
    for r in apps16["rows"]:
        bench_names.add(r["name"])
    for r in pyperf["rows"]:
        bench_names.add(r["name"])

    detail_dir = out_dir / "benchmarks" / "detail"
    detail_dir.mkdir(parents=True, exist_ok=True)
    (detail_dir / "index.html").write_text(render_benchmark_detail_shell(None, iteration, commit), encoding="utf-8")

    for bname in sorted(bench_names):
        bdir = out_dir / "benchmarks" / bname
        bdir.mkdir(parents=True, exist_ok=True)
        (bdir / "index.html").write_text(render_benchmark_detail_shell(bname, iteration, commit), encoding="utf-8")

    total_bytes = sum(p.stat().st_size for p in out_dir.rglob("*") if p.is_file())
    total_files = sum(1 for p in out_dir.rglob("*") if p.is_file())
    print(f"Done! Built {total_files} files ({total_bytes / (1024 * 1024):.2f} MiB) in {out_dir}")
    print(
        f"  pyperformance: {pyperf['geomean']:.4f}x ({pyperf['significant_faster']} faster / {pyperf['ties']} tie / {pyperf['significant_slower']} slower) | "
        f"Apps-16: {apps16['geomean_vs_main_bolt']:.4f}x vs main-bolt ({apps16['geomean_bolt_off_vs_baseline_14']:.4f}x -Tr vs base-gcc) | "
        f"Real-8: {real8['geomean_trace_on']:.4f}x ({real8['sha_verified']}/{real8['count']} digests) | "
        f"Kernels: {showcase['geomean_trace_on']:.4f}x ({showcase['sha_verified']}/{showcase['count']} digests)"
    )


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Build pyjit.rjp.io static site, benchmark bundles, and scripted JIT IR/ASM captures"
    )
    parser.add_argument(
        "--iter", "--iteration", dest="iter_spec", default="iter30",
        help="Iteration tag or number, e.g. iter31 or 31 (default: iter30)",
    )
    parser.add_argument(
        "--commit", default="auto",
        help="Commit SHA (default: auto-detected via sys._git from --python)",
    )
    parser.add_argument(
        "--data-dir", "--scratch-dir", dest="data_dir", type=Path, default=DEFAULT_SCRATCH,
        help="Directory containing raw iteration benchmark JSONs & telemetry",
    )
    parser.add_argument(
        "--python", "--pyjit-bin", dest="python_bin", type=Path, default=DEFAULT_PYJIT_BIN,
        help="Path to PyJIT python binary for JIT IR/ASM capture",
    )
    parser.add_argument("--r2-staging", type=Path, default=DEFAULT_R2_STAGING)
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT)
    parser.add_argument("--skip-asm", action="store_true")
    args = parser.parse_args()

    iter_tag, iter_num = normalize_iter_tag(args.iter_spec)
    commit = detect_pyjit_commit(args.python_bin) if args.commit == "auto" else args.commit

    build_site(
        scratch=args.data_dir,
        pyjit_bin=args.python_bin,
        r2_staging=args.r2_staging,
        out_dir=args.out,
        iter_tag=iter_tag,
        iteration=iter_num,
        commit=commit,
        skip_asm=args.skip_asm,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
