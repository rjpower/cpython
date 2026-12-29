#!/usr/bin/env python3
"""Self-contained interleaved ABABAB paired benchmark runner for macOS Apple Silicon.

Measures PyJIT (`PYTHON_JIT=on` and `PYTHON_JIT=off`) against upstream CPython
built with the exact same compiler/LTO/PGO recipe on the same runner VM using
interleaved per-round execution (`upstream` -> `pyjit_on` -> `pyjit_off`) to
eliminate CI thermal and noisy-neighbor drift.

Supports:
  1. Pure-stdlib `pyperformance` core subset (~38 benchmarks) when `pyperformance`
     is installed in the host runner Python or `--bench-root` is provided.
  2. Four built-in pure-Python showcase kernels (`fixed_key_dict_marshal`,
     `raytrace_spheres_vec3`, `astar_grid_pathfinding`, `bytecode_vm_and_expr_eval`)
     with deterministic SHA-256 output parity verification across all 3 modes
     (zero external packages required).
  3. Optional `--suite-dir` pointing at an external `bench_showcase.py`.

Outputs a clean JSON artifact ready for `pyjit/tools/export_site_data.py --macos-arm64-bench`.
Stdlib only; executable standalone script.
"""

from __future__ import annotations

import argparse
import array
import datetime as dt
import hashlib
import heapq
import json
import math
import os
import platform
import runpy
import statistics
import subprocess
import sys
import time
import traceback
import types
from pathlib import Path
from typing import Any, Callable

HARNESS_VERSION = "macos-arm64-paired-v1"
DEFAULT_ROUNDS = 5
DEFAULT_MIN_WARMUP_CALLS = 2
DEFAULT_MIN_WARMUP_TIME_S = 0.4
DEFAULT_MAX_WARMUP_TIME_S = 2.5
DEFAULT_MIN_TIME_S = 0.25

# Pure-stdlib pyperformance core benchmarks: id -> (bm_dir, argv, reported_result_name, category)
PYPERF_CORE_BENCHMARKS: dict[str, tuple[str, list[str], str, str]] = {
    "nbody": ("bm_nbody", [], "nbody", "compute"),
    "spectral_norm": ("bm_spectral_norm", [], "spectral_norm", "compute"),
    "raytrace": ("bm_raytrace", [], "raytrace", "compute"),
    "chaos": ("bm_chaos", [], "chaos", "compute"),
    "float": ("bm_float", [], "float", "compute"),
    "fannkuch": ("bm_fannkuch", [], "fannkuch", "compute"),
    "richards": ("bm_richards", [], "richards", "compute"),
    "richards_super": ("bm_richards_super", [], "richards_super", "compute"),
    "deltablue": ("bm_deltablue", [], "deltablue", "compute"),
    "go": ("bm_go", [], "go", "compute"),
    "hexiom": ("bm_hexiom", [], "hexiom", "compute"),
    "nqueens": ("bm_nqueens", [], "nqueens", "compute"),
    "telco": ("bm_telco", [], "telco", "compute"),
    "meteor_contest": ("bm_meteor_contest", [], "meteor_contest", "compute"),
    "pidigits": ("bm_pidigits", [], "pidigits", "compute"),
    "pyflate": ("bm_pyflate", [], "pyflate", "compute"),
    "unpack_sequence": ("bm_unpack_sequence", [], "unpack_sequence", "runtime"),
    "scimark_fft": ("bm_scimark", ["fft"], "scimark_fft", "compute"),
    "scimark_lu": ("bm_scimark", ["lu"], "scimark_lu", "compute"),
    "scimark_monte_carlo": ("bm_scimark", ["monte_carlo"], "scimark_monte_carlo", "compute"),
    "scimark_sor": ("bm_scimark", ["sor"], "scimark_sor", "compute"),
    "scimark_sparse_mat_mult": ("bm_scimark", ["sparse_mat_mult"], "scimark_sparse_mat_mult", "compute"),
    "json_dumps": ("bm_json_dumps", [], "json_dumps", "serialize"),
    "json_loads": ("bm_json_loads", [], "json_loads", "serialize"),
    "pickle_pure_python": ("bm_pickle", ["--pure-python", "pickle"], "pickle_pure_python", "serialize"),
    "unpickle_pure_python": ("bm_pickle", ["--pure-python", "unpickle"], "unpickle_pure_python", "serialize"),
    "regex_dna": ("bm_regex_dna", [], "regex_dna", "regex"),
    "regex_effbot": ("bm_regex_effbot", [], "regex_effbot", "regex"),
    "regex_v8": ("bm_regex_v8", [], "regex_v8", "regex"),
    "xml_etree_parse": ("bm_xml_etree", ["parse"], "xml_etree_parse", "xml/html"),
    "xml_etree_generate": ("bm_xml_etree", ["generate"], "xml_etree_generate", "xml/html"),
    "pprint_pformat": ("bm_pprint", [], "pprint_pformat", "runtime"),
    "many_optionals": ("bm_argparse", ["many_optionals"], "many_optionals", "apps"),
    "bpe_tokeniser": ("bm_bpe_tokeniser", [], "bpe_tokeniser", "apps"),
    "generators": ("bm_generators", [], "generators", "runtime"),
    "coroutines": ("bm_coroutines", [], "coroutines", "asyncio"),
    "comprehensions": ("bm_comprehensions", [], "comprehensions", "runtime"),
    "decimal_factorial": ("bm_decimal_factorial", [], "decimal_factorial", "math"),
    "gc_traversal": ("bm_gc_traversal", [], "gc_traversal", "gc"),
    "sqlite_synth": ("bm_sqlite_synth", [], "sqlite_synth", "apps"),
}


# =============================================================================
# Built-in Pure-Python Showcase Kernels (4 kernels, stdlib-only, SHA-256 parity)
# =============================================================================


def _kernel_fixed_key_dict_marshal() -> str:
    """Record validation, fixed-key dict construction, wire marshal, and rollup."""
    regions = ("us-east", "us-west", "eu-west", "ap-south")
    tiers = ("free", "pro", "team", "ent")
    records = []
    for i in range(45_000):
        rec = {
            "id": i,
            "region": regions[i & 3],
            "tier": tiers[(i >> 2) & 3],
            "units": (i * 17) & 255,
            "price_cents": 199 + ((i * 31) & 1023),
            "active": (i % 7) != 0,
        }
        records.append(rec)

    totals: dict[str, int] = {}
    wire_acc = 0
    for r in records:
        if not r["active"]:
            continue
        subtotal = r["units"] * r["price_cents"]
        tier = r["tier"]
        if tier == "ent":
            subtotal = (subtotal * 85) // 100
        elif tier == "team":
            subtotal = (subtotal * 92) // 100
        out = {
            "id": r["id"],
            "region": r["region"],
            "tier": tier,
            "net_cents": subtotal,
            "tax_cents": (subtotal * 7) // 100,
        }
        reg = out["region"]
        totals[reg] = totals.get(reg, 0) + out["net_cents"] + out["tax_cents"]
        wire_acc = (wire_acc * 131 + out["net_cents"] + out["id"]) & 0xFFFFFFFF

    payload = json.dumps({"totals": sorted(totals.items()), "wire": wire_acc}, separators=(",", ":"))
    return hashlib.sha256(payload.encode("ascii")).hexdigest()


class _Vec3:
    __slots__ = ("x", "y", "z")

    def __init__(self, x: float, y: float, z: float) -> None:
        self.x = x
        self.y = y
        self.z = z

    def add(self, o: _Vec3) -> _Vec3:
        return _Vec3(self.x + o.x, self.y + o.y, self.z + o.z)

    def sub(self, o: _Vec3) -> _Vec3:
        return _Vec3(self.x - o.x, self.y - o.y, self.z - o.z)

    def scale(self, s: float) -> _Vec3:
        return _Vec3(self.x * s, self.y * s, self.z * s)

    def dot(self, o: _Vec3) -> float:
        return self.x * o.x + self.y * o.y + self.z * o.z

    def norm(self) -> _Vec3:
        inv = 1.0 / math.sqrt(self.x * self.x + self.y * self.y + self.z * self.z)
        return _Vec3(self.x * inv, self.y * inv, self.z * inv)


def _kernel_raytrace_spheres_vec3() -> str:
    """Pure-Python 3D sphere raytracer with Vec3 objects, diffuse lighting, and shadows."""
    spheres = (
        (_Vec3(-1.2, 0.2, 4.2), 1.0, (0.9, 0.25, 0.2)),
        (_Vec3(1.1, -0.1, 3.8), 0.9, (0.2, 0.75, 0.35)),
        (_Vec3(0.0, 1.4, 5.5), 1.3, (0.25, 0.45, 0.92)),
        (_Vec3(0.0, -51.0, 4.0), 50.0, (0.75, 0.75, 0.72)),
    )
    light = _Vec3(-3.0, 5.0, 0.5)
    cam = _Vec3(0.0, 0.3, -1.5)
    w, h = 72, 54
    buf = bytearray(w * h * 3)
    idx = 0
    for py in range(h):
        ny = 1.0 - 2.0 * (py + 0.5) / h
        for px in range(w):
            nx = (2.0 * (px + 0.5) / w - 1.0) * (w / h)
            rd = _Vec3(nx, ny, 1.4).norm()
            best_t = 1e9
            hit_s = None
            for sp in spheres:
                oc = cam.sub(sp[0])
                b = oc.dot(rd)
                c = oc.dot(oc) - sp[1] * sp[1]
                disc = b * b - c
                if disc > 0.0:
                    t = -b - math.sqrt(disc)
                    if 1e-4 < t < best_t:
                        best_t = t
                        hit_s = sp
            if hit_s is None:
                r = int(40 + 80 * (0.5 * (ny + 1.0)))
                g = int(60 + 110 * (0.5 * (ny + 1.0)))
                b_c = int(120 + 120 * (0.5 * (ny + 1.0)))
            else:
                hp = cam.add(rd.scale(best_t))
                nrm = hp.sub(hit_s[0]).norm()
                ldir = light.sub(hp).norm()
                diff = nrm.dot(ldir)
                if diff < 0.0:
                    diff = 0.0
                # Shadow ray
                in_shadow = False
                so = hp.add(nrm.scale(1e-3))
                for sp in spheres:
                    oc = so.sub(sp[0])
                    sb = oc.dot(ldir)
                    sc = oc.dot(oc) - sp[1] * sp[1]
                    sd = sb * sb - sc
                    if sd > 0.0 and (-sb - math.sqrt(sd)) > 1e-4:
                        in_shadow = True
                        break
                shade = 0.14 + (0.0 if in_shadow else 0.86 * diff)
                col = hit_s[2]
                r = min(255, int(col[0] * shade * 255.0))
                g = min(255, int(col[1] * shade * 255.0))
                b_c = min(255, int(col[2] * shade * 255.0))
            buf[idx] = r
            buf[idx + 1] = g
            buf[idx + 2] = b_c
            idx += 3
    return hashlib.sha256(buf).hexdigest()


def _kernel_astar_grid_pathfinding() -> str:
    """Multi-query 2D A* shortest-path search over a deterministic weighted grid."""
    h, w = 64, 64
    grid = array.array("d", [0.0]) * (h * w)
    for y in range(h):
        row_off = y * w
        for x in range(w):
            v = 1.0 + 2.2 * abs(math.sin(y * 0.13 + x * 0.09)) + 1.5 * abs(math.cos(x * 0.17 - y * 0.07))
            if ((x * 73856093 ^ y * 19349663) & 31) == 0:
                v += 6.0
            grid[row_off + x] = v

    queries = (
        (1, 1, 61, 61),
        (1, 60, 60, 2),
        (3, 30, 58, 33),
        (30, 2, 31, 61),
        (5, 12, 57, 49),
        (55, 8, 6, 54),
    )
    results = []
    for sy, sx, gy, gx in queries:
        start = sy * w + sx
        goal = gy * w + gx
        g_score: dict[int, float] = {start: 0.0}
        heap: list[tuple[float, int]] = [(abs(gy - sy) + abs(gx - sx), start)]
        expanded = 0
        final_cost = -1.0
        while heap:
            _, cur = heapq.heappop(heap)
            if cur == goal:
                final_cost = g_score[cur]
                break
            expanded += 1
            cy, cx = divmod(cur, w)
            base_g = g_score[cur]
            for ny, nx in ((cy - 1, cx), (cy + 1, cx), (cy, cx - 1), (cy, cx + 1)):
                if 0 <= ny < h and 0 <= nx < w:
                    nxt = ny * w + nx
                    ng = base_g + grid[nxt]
                    old = g_score.get(nxt)
                    if old is None or ng < old:
                        g_score[nxt] = ng
                        heapq.heappush(heap, (ng + abs(gy - ny) + abs(gx - nx), nxt))
        results.append((round(final_cost, 6), expanded))
    return hashlib.sha256(json.dumps(results).encode("ascii")).hexdigest()


def _kernel_bytecode_vm_and_expr_eval() -> str:
    """Register bytecode VM dispatch loop + recursive AST expression evaluator."""
    # Opcodes: 0=LOADK, 1=ADD, 2=SUB, 3=MUL, 4=MOD, 5=JMP, 6=JLT, 7=HALT
    # Computes modular Fibonacci-like recurrence in VM registers.
    consts = (0, 1, 1, 1_000_000_007, 15_000, 3)
    prog = (
        (0, 0, 0, 0),  # r0 = 0 (a)
        (0, 1, 1, 0),  # r1 = 1 (b)
        (0, 2, 0, 0),  # r2 = 0 (i)
        (0, 3, 2, 0),  # r3 = 1 (step)
        (0, 4, 3, 0),  # r4 = mod
        (0, 5, 4, 0),  # r5 = limit
        (0, 6, 5, 0),  # r6 = 3
        (1, 7, 0, 1),  # 7: r7 = r0 + r1
        (3, 8, 1, 6),  # 8: r8 = r1 * 3
        (1, 7, 7, 8),  # 9: r7 = r7 + r8
        (4, 7, 7, 4),  # 10: r7 = r7 % mod
        (0, 0, 0, 0),  # 11: nop overwrite below -> use ADD with zero
    )
    # Build clean program with r9 = 0 for register moves via ADD r_dst, r_src, r9
    prog = (
        (0, 0, 0, 0),  # 0: r0 = 0
        (0, 1, 1, 0),  # 1: r1 = 1
        (0, 2, 0, 0),  # 2: r2 = 0 (i)
        (0, 3, 2, 0),  # 3: r3 = 1
        (0, 4, 3, 0),  # 4: r4 = 1_000_000_007
        (0, 5, 4, 0),  # 5: r5 = 15_000
        (0, 6, 5, 0),  # 6: r6 = 3
        (0, 9, 0, 0),  # 7: r9 = 0
        (1, 7, 0, 1),  # 8: r7 = r0 + r1
        (3, 8, 1, 6),  # 9: r8 = r1 * r6
        (1, 7, 7, 8),  # 10: r7 = r7 + r8
        (4, 7, 7, 4),  # 11: r7 = r7 % r4
        (1, 0, 1, 9),  # 12: r0 = r1
        (1, 1, 7, 9),  # 13: r1 = r7
        (1, 2, 2, 3),  # 14: r2 += 1
        (6, 2, 5, 8),  # 15: if r2 < r5: pc = 8
        (7, 1, 0, 0),  # 16: halt(r1)
    )
    regs = [0] * 10
    pc = 0
    while True:
        op, a, b, c = prog[pc]
        pc += 1
        if op == 0:
            regs[a] = consts[b]
        elif op == 1:
            regs[a] = regs[b] + regs[c]
        elif op == 2:
            regs[a] = regs[b] - regs[c]
        elif op == 3:
            regs[a] = regs[b] * regs[c]
        elif op == 4:
            regs[a] = regs[b] % regs[c]
        elif op == 5:
            pc = a
        elif op == 6:
            if regs[a] < regs[b]:
                pc = c
        else:
            vm_res = regs[a]
            break

    # Recursive AST expression evaluator
    def eval_ast(node: tuple[Any, ...], env: dict[str, int]) -> int:
        tag = node[0]
        if tag == "k":
            return node[1]
        if tag == "v":
            return env[node[1]]
        lv = eval_ast(node[1], env)
        rv = eval_ast(node[2], env)
        if tag == "+":
            return lv + rv
        if tag == "-":
            return lv - rv
        if tag == "*":
            return lv * rv
        return lv ^ rv

    expr = (
        "+",
        ("*", ("+", ("v", "x"), ("k", 7)), ("-", ("v", "y"), ("k", 3))),
        ("^", ("*", ("v", "x"), ("v", "z")), ("+", ("v", "y"), ("k", 19))),
    )
    ast_acc = 0
    for i in range(6_000):
        ast_acc = (ast_acc + eval_ast(expr, {"x": i, "y": i * 3 + 1, "z": (i & 31) + 5})) & 0xFFFFFFFFFFFF

    return hashlib.sha256(f"{vm_res}:{ast_acc}".encode("ascii")).hexdigest()


BUILTIN_KERNELS: dict[str, tuple[Callable[[], str], str]] = {
    "fixed_key_dict_marshal": (_kernel_fixed_key_dict_marshal, "showcase_pure"),
    "raytrace_spheres_vec3": (_kernel_raytrace_spheres_vec3, "showcase_pure"),
    "astar_grid_pathfinding": (_kernel_astar_grid_pathfinding, "showcase_pure"),
    "bytecode_vm_and_expr_eval": (_kernel_bytecode_vm_and_expr_eval, "showcase_pure"),
}


# =============================================================================
# Child-process timing harness (identical adaptive warmup + calibration)
# =============================================================================


class _Timing:
    min_warmup_calls = DEFAULT_MIN_WARMUP_CALLS
    min_warmup_time = DEFAULT_MIN_WARMUP_TIME_S
    max_warmup_time = DEFAULT_MAX_WARMUP_TIME_S
    min_time = DEFAULT_MIN_TIME_S
    results: dict[str, dict[str, Any]] = {}


def _measure_call(name: str, call: Callable[[int], float], *, inner_loops: int = 1) -> None:
    t = _Timing
    first = call(1)
    warmup_calls = 1
    warmup_s = first
    last_per_call = first

    while warmup_calls < t.min_warmup_calls:
        dt_s = call(1)
        warmup_calls += 1
        warmup_s += dt_s
        last_per_call = dt_s

    if t.min_warmup_calls > 0 and t.min_warmup_time > 0.0:
        batch_target = min(0.15, max(0.05, t.min_warmup_time / 3.0))
        while warmup_s < t.min_warmup_time and warmup_s < t.max_warmup_time and warmup_calls < 200_000:
            rem = t.min_warmup_time - warmup_s
            est = max(last_per_call, 1e-9)
            target = min(batch_target, max(rem, est))
            batch = max(1, min(100_000, int(math.ceil(target / est))))
            dt_s = call(batch)
            warmup_calls += batch
            warmup_s += dt_s
            last_per_call = dt_s / batch

    loops = max(1, int(math.ceil(t.min_time / max(last_per_call, 1e-9))))
    elapsed = call(loops)
    per_call = elapsed / (loops * max(1, int(inner_loops)))
    t.results[name] = {
        "value_s": per_call,
        "loops": loops,
        "warmup_calls": warmup_calls,
        "warmup_s": round(warmup_s, 6),
        "timed_s": round(elapsed, 6),
    }


class _ShimRunner:
    def __init__(self, add_cmdline_args: Any = None, **_: Any) -> None:
        self.argparser = argparse.ArgumentParser()
        self.metadata: dict[str, Any] = {}
        self.args: Any = None

    def parse_args(self, args: list[str] | None = None) -> Any:
        self.args = self.argparser.parse_args(sys.argv[1:] if args is None else args)
        return self.args

    def bench_func(self, name: str, func: Callable[..., Any], *args: Any, inner_loops: int = 1, **_: Any) -> None:
        def call(loops: int) -> float:
            t0 = time.perf_counter()
            for _ in range(loops):
                func(*args)
            return time.perf_counter() - t0

        _measure_call(name, call, inner_loops=inner_loops)

    def bench_time_func(self, name: str, func: Callable[..., float], *args: Any, inner_loops: int = 1, **_: Any) -> None:
        _measure_call(name, lambda loops: func(loops, *args), inner_loops=inner_loops)


def _install_pyperf_shim() -> None:
    mod = types.ModuleType("pyperf")
    mod.perf_counter = time.perf_counter  # type: ignore[attr-defined]
    mod.Runner = _ShimRunner  # type: ignore[attr-defined]
    mod.python_implementation = lambda: sys.implementation.name  # type: ignore[attr-defined]
    sys.modules["pyperf"] = mod


def _run_child(args: argparse.Namespace) -> int:
    _Timing.min_warmup_calls = args.warmup
    _Timing.min_warmup_time = args.min_warmup_time
    _Timing.max_warmup_time = args.max_warmup_time
    _Timing.min_time = args.min_time
    _Timing.results = {}

    kind, bench_id = args.child.split(":", 1)
    out: dict[str, Any] = {"id": bench_id, "kind": kind}
    try:
        if kind == "builtin":
            fn, _ = BUILTIN_KERNELS[bench_id]
            digest_holder: list[str] = []

            def call(loops: int) -> float:
                t0 = time.perf_counter()
                d = ""
                for _ in range(loops):
                    d = fn()
                elapsed = time.perf_counter() - t0
                if not digest_holder:
                    digest_holder.append(d)
                return elapsed

            _measure_call(bench_id, call)
            out.update(_Timing.results[bench_id])
            out["digest"] = digest_holder[0] if digest_holder else None
        elif kind == "pyperf":
            if not args.bench_root:
                raise RuntimeError("--bench-root is required for pyperf child mode")
            bm_dir, bm_argv, result_name, _ = PYPERF_CORE_BENCHMARKS[bench_id]
            _install_pyperf_shim()
            root = Path(args.bench_root) / bm_dir
            sys.path.insert(0, str(root))
            sys.argv = [str(root / "run_benchmark.py"), *bm_argv]
            runpy.run_path(str(root / "run_benchmark.py"), run_name="__main__")
            if result_name not in _Timing.results:
                raise RuntimeError(f"Expected result {result_name!r}, got {sorted(_Timing.results)}")
            out.update(_Timing.results[result_name])
        else:
            raise ValueError(f"Unknown child kind: {kind}")
    except BaseException:
        out["error"] = "".join(traceback.format_exc().splitlines(True)[-20:])

    print("\nPAIRED_RESULT " + json.dumps(out))
    return 0


# =============================================================================
# Parent orchestrator (interleaved ABABAB + statistics + metadata)
# =============================================================================


def geomean(values: list[float]) -> float | None:
    pos = [v for v in values if v > 0 and math.isfinite(v)]
    if not pos:
        return None
    return math.exp(sum(math.log(v) for v in pos) / len(pos))


def compute_iqr(values: list[float]) -> float:
    if len(values) < 2:
        return 0.0
    s = sorted(values)
    mid = len(s) // 2
    lower = s[:mid]
    upper = s[mid:] if len(s) % 2 == 0 else s[mid + 1 :]
    if not lower or not upper:
        return 0.0
    return statistics.median(upper) - statistics.median(lower)


def _cmd_out(cmd: list[str]) -> str | None:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=15)
        if proc.returncode == 0:
            return proc.stdout.strip()
    except Exception:
        pass
    return None


def probe_python_meta(python_exe: Path) -> dict[str, Any]:
    code = (
        "import json, platform, sys, sysconfig; "
        "print(json.dumps({"
        "'version': sys.version.splitlines()[0], "
        "'_git': list(getattr(sys, '_git', ())), "
        "'compiler': platform.python_compiler(), "
        "'soabi': sysconfig.get_config_var('SOABI'), "
        "'machine': platform.machine()"
        "}))"
    )
    out = _cmd_out([str(python_exe), "-c", code])
    if not out:
        return {"executable": str(python_exe)}
    info = json.loads(out)
    info["executable"] = str(python_exe)
    return info


def collect_hardware_meta() -> dict[str, Any]:
    meta: dict[str, Any] = {
        "system": platform.system(),
        "release": platform.release(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
    }
    if platform.system() == "Darwin":
        meta["cpu_brand"] = _cmd_out(["sysctl", "-n", "machdep.cpu.brand_string"]) or "Apple Silicon"
        meta["hw_model"] = _cmd_out(["sysctl", "-n", "hw.model"])
        mem_bytes = _cmd_out(["sysctl", "-n", "hw.memsize"])
        if mem_bytes and mem_bytes.isdigit():
            meta["memory_gb"] = round(int(mem_bytes) / (1024**3), 1)
        meta["macos_version"] = _cmd_out(["sw_vers", "-productVersion"])
        meta["macos_build"] = _cmd_out(["sw_vers", "-buildVersion"])
    else:
        meta["cpu_brand"] = platform.processor() or platform.machine()
    clang_v = _cmd_out(["clang", "--version"])
    if clang_v:
        meta["clang_version"] = clang_v.splitlines()[0]
    return meta


def resolve_bench_root(explicit: Path | None) -> Path | None:
    if explicit is not None:
        return explicit.resolve() if explicit.is_dir() else None
    env_val = os.environ.get("PYJIT_PYPERF_BENCH_ROOT")
    if env_val and Path(env_val).is_dir():
        return Path(env_val).resolve()
    try:
        import importlib.util
        spec = importlib.util.find_spec("pyperformance")
        if spec and spec.origin:
            cand = Path(spec.origin).parent / "data-files" / "benchmarks"
            if cand.is_dir():
                return cand.resolve()
    except Exception:
        pass
    return None


def _run_one_sample(
    python_exe: Path,
    child_spec: str,
    *,
    bench_root: Path | None,
    env_overrides: dict[str, str],
    args: argparse.Namespace,
) -> dict[str, Any]:
    cmd = [
        str(python_exe),
        "-S",
        str(Path(__file__).resolve()),
        "--child",
        child_spec,
        "--warmup",
        str(args.warmup),
        "--min-warmup-time",
        str(args.min_warmup_time),
        "--max-warmup-time",
        str(args.max_warmup_time),
        "--min-time",
        str(args.min_time),
    ]
    if bench_root is not None:
        cmd.extend(["--bench-root", str(bench_root)])

    env = {k: v for k, v in os.environ.items() if not k.startswith("PYTHON")}
    env["PYTHONHASHSEED"] = "0"
    env.update(env_overrides)

    try:
        proc = subprocess.run(
            cmd,
            env=env,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=args.timeout,
        )
    except subprocess.TimeoutExpired:
        return {"error": f"timeout after {args.timeout}s"}

    for line in reversed(proc.stdout.splitlines()):
        if line.startswith("PAIRED_RESULT "):
            return json.loads(line[len("PAIRED_RESULT ") :])
    return {"error": f"exit {proc.returncode}: {proc.stderr[-1500:]}"}


def summarize_paired_benchmark(
    name: str,
    suite: str,
    category: str,
    round_records: list[dict[str, dict[str, Any]]],
) -> dict[str, Any]:
    up_vals: list[float] = []
    on_vals: list[float] = []
    off_vals: list[float] = []
    ratios_on: list[float] = []
    ratios_off: list[float] = []
    digests: dict[str, set[str]] = {"upstream": set(), "pyjit_on": set(), "pyjit_off": set()}
    errors: list[str] = []

    for r_idx, rec in enumerate(round_records):
        u, on, off = rec["upstream"], rec["pyjit_on"], rec["pyjit_off"]
        for mode_k, mrec in (("upstream", u), ("pyjit_on", on), ("pyjit_off", off)):
            if "error" in mrec:
                errors.append(f"round {r_idx} {mode_k}: {mrec['error'].splitlines()[-1][:140]}")
            if mrec.get("digest"):
                digests[mode_k].add(str(mrec["digest"]))
        if "value_s" in u and "value_s" in on and "value_s" in off:
            uv = float(u["value_s"])
            onv = float(on["value_s"])
            offv = float(off["value_s"])
            if uv > 0 and onv > 0 and offv > 0:
                up_vals.append(uv)
                on_vals.append(onv)
                off_vals.append(offv)
                ratios_on.append(uv / onv)
                ratios_off.append(uv / offv)

    if not ratios_on:
        return {
            "name": name,
            "suite": suite,
            "category": category,
            "error": "; ".join(errors) or "no valid paired samples",
        }

    all_digests = digests["upstream"] | digests["pyjit_on"] | digests["pyjit_off"]
    digest_match: bool | None = None
    if all_digests:
        digest_match = (
            len(digests["upstream"]) == 1
            and digests["upstream"] == digests["pyjit_on"] == digests["pyjit_off"]
        )

    return {
        "name": name,
        "suite": suite,
        "category": category,
        "rounds": len(ratios_on),
        "upstream_median_s": statistics.median(up_vals),
        "pyjit_on_median_s": statistics.median(on_vals),
        "pyjit_off_median_s": statistics.median(off_vals),
        "speedup_on": statistics.median(ratios_on),
        "speedup_on_iqr": compute_iqr(ratios_on),
        "speedup_off": statistics.median(ratios_off),
        "speedup_off_iqr": compute_iqr(ratios_off),
        "paired_ratios_on": [round(x, 6) for x in ratios_on],
        "paired_ratios_off": [round(x, 6) for x in ratios_off],
        "digest_match": digest_match,
        "digest": next(iter(digests["upstream"]), None) if digest_match else None,
        "errors": errors or None,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Interleaved ABABAB paired benchmark runner (upstream vs PyJIT on/off)."
    )
    p.add_argument("--upstream-python", type=Path, help="Path to upstream CPython executable")
    p.add_argument("--pyjit-python", type=Path, help="Path to PyJIT executable")
    p.add_argument(
        "--suite",
        choices=("all", "pyperf", "builtin"),
        default="all",
        help="Benchmark suite to run (default: all = pyperf core + 4 built-in showcase kernels)",
    )
    p.add_argument(
        "--bench-root",
        type=Path,
        default=None,
        help="Path to pyperformance/data-files/benchmarks (auto-detected if pyperformance is installed)",
    )
    p.add_argument(
        "--suite-dir",
        type=Path,
        default=None,
        help="Optional directory containing external benchmarks (kept for compatibility)",
    )
    p.add_argument("--only", nargs="+", help="Run only specific benchmark names")
    p.add_argument("--rounds", type=int, default=DEFAULT_ROUNDS, help=f"Interleaved rounds (default: {DEFAULT_ROUNDS})")
    p.add_argument("--warmup", type=int, default=DEFAULT_MIN_WARMUP_CALLS)
    p.add_argument("--min-warmup-time", type=float, default=DEFAULT_MIN_WARMUP_TIME_S)
    p.add_argument("--max-warmup-time", type=float, default=DEFAULT_MAX_WARMUP_TIME_S)
    p.add_argument("--min-time", type=float, default=DEFAULT_MIN_TIME_S)
    p.add_argument("--timeout", type=int, default=180)
    p.add_argument("--output", type=Path, default=None, help="Output JSON artifact path")
    p.add_argument("--child", default=None, help=argparse.SUPPRESS)
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.child:
        return _run_child(args)

    if not args.upstream_python or not args.pyjit_python:
        raise SystemExit("Both --upstream-python and --pyjit-python are required.")
    up_py = args.upstream_python.resolve()
    pj_py = args.pyjit_python.resolve()
    if not up_py.is_file():
        raise SystemExit(f"Upstream python not found: {up_py}")
    if not pj_py.is_file():
        raise SystemExit(f"PyJIT python not found: {pj_py}")

    bench_root = resolve_bench_root(args.bench_root)
    plan: list[tuple[str, str, str, str]] = []  # (name, child_spec, suite, category)

    if args.suite in ("all", "pyperf"):
        if bench_root is not None:
            for bname, (_, _, _, cat) in PYPERF_CORE_BENCHMARKS.items():
                plan.append((bname, f"pyperf:{bname}", "pyperformance_core", cat))
        elif args.suite == "pyperf":
            raise SystemExit(
                "Could not locate pyperformance/data-files/benchmarks. "
                "Install `pyperformance` or pass --bench-root."
            )
        else:
            print(
                "[warn] pyperformance benchmarks not found; running built-in pure-Python showcase kernels only.",
                file=sys.stderr,
            )

    if args.suite in ("all", "builtin"):
        for kname, (_, suite_name) in BUILTIN_KERNELS.items():
            plan.append((kname, f"builtin:{kname}", suite_name, "showcase"))

    if args.only:
        only_set = set(args.only)
        plan = [item for item in plan if item[0] in only_set]
        if not plan:
            raise SystemExit(f"No benchmarks matched --only {args.only}")

    print(
        f"[bench] Running {len(plan)} benchmark(s) x {args.rounds} interleaved ABABAB rounds "
        f"(upstream -> pyjit_on -> pyjit_off)...",
        file=sys.stderr,
        flush=True,
    )

    rows: list[dict[str, Any]] = []
    for name, child_spec, suite_name, category in plan:
        round_records: list[dict[str, dict[str, Any]]] = []
        for _ in range(args.rounds):
            u = _run_one_sample(up_py, child_spec, bench_root=bench_root, env_overrides={}, args=args)
            on = _run_one_sample(
                pj_py,
                child_spec,
                bench_root=bench_root,
                env_overrides={"PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
                args=args,
            )
            off = _run_one_sample(
                pj_py,
                child_spec,
                bench_root=bench_root,
                env_overrides={"PYTHON_JIT": "off", "PYTHON_TRACE": "off"},
                args=args,
            )
            round_records.append({"upstream": u, "pyjit_on": on, "pyjit_off": off})

        row = summarize_paired_benchmark(name, suite_name, category, round_records)
        rows.append(row)
        if "error" in row:
            print(f"  {name:28s} ERROR {row['error']}", file=sys.stderr, flush=True)
        else:
            dig = ""
            if row["digest_match"] is True:
                dig = " [SHA OK]"
            elif row["digest_match"] is False:
                dig = " [SHA MISMATCH]"
            print(
                f"  {name:28s} {row['speedup_on']:6.2f}x (IQR {row['speedup_on_iqr']:.2f})  "
                f"off={row['speedup_off']:5.2f}x  "
                f"{row['upstream_median_s']*1e3:7.2f} -> {row['pyjit_on_median_s']*1e3:7.2f} ms{dig}",
                file=sys.stderr,
                flush=True,
            )

    valid_rows = [r for r in rows if "speedup_on" in r]
    failed_rows = [r for r in rows if "error" in r and "speedup_on" not in r]
    valid_rows.sort(key=lambda r: float(r["speedup_on"]), reverse=True)

    by_suite: dict[str, dict[str, Any]] = {}
    for sk in sorted({str(r["suite"]) for r in valid_rows}):
        srows = [r for r in valid_rows if r["suite"] == sk]
        by_suite[sk] = {
            "count": len(srows),
            "geomean_on": geomean([float(r["speedup_on"]) for r in srows]),
            "geomean_off": geomean([float(r["speedup_off"]) for r in srows]),
            "faster_on": sum(1 for r in srows if float(r["speedup_on"]) >= 1.0),
            "slower_on": sum(1 for r in srows if float(r["speedup_on"]) < 1.0),
        }

    doc: dict[str, Any] = {
        "schema_version": 1,
        "harness_version": HARNESS_VERSION,
        "generated_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "protocol": {
            "mode": "interleaved_ababab",
            "order": ["upstream", "pyjit_on", "pyjit_off"],
            "rounds": args.rounds,
            "min_warmup_calls": args.warmup,
            "min_warmup_time_s": args.min_warmup_time,
            "min_time_s": args.min_time,
            "hashseed": "0",
        },
        "hardware": collect_hardware_meta(),
        "upstream": probe_python_meta(up_py),
        "pyjit": probe_python_meta(pj_py),
        "summary": {
            "completed": len(valid_rows),
            "failed": len(failed_rows),
            "geomean_on": geomean([float(r["speedup_on"]) for r in valid_rows]),
            "geomean_off": geomean([float(r["speedup_off"]) for r in valid_rows]),
            "faster_on": sum(1 for r in valid_rows if float(r["speedup_on"]) >= 1.0),
            "slower_on": sum(1 for r in valid_rows if float(r["speedup_on"]) < 1.0),
            "sha_verified": sum(1 for r in valid_rows if r.get("digest_match") is True),
            "sha_total": sum(1 for r in valid_rows if r.get("digest_match") is not None),
            "by_suite": by_suite,
        },
        "rows": valid_rows,
        "failures": failed_rows,
    }

    text = json.dumps(doc, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text, encoding="utf-8")
        print(f"[bench] Wrote paired benchmark artifact to {args.output}", file=sys.stderr)
    else:
        print(text, end="")

    gm_on = doc["summary"]["geomean_on"]
    gm_off = doc["summary"]["geomean_off"]
    print(
        f"[bench] Summary: {len(valid_rows)} completed, {len(failed_rows)} failed | "
        f"Geomean JIT=on {gm_on:.3f}x | JIT=off {gm_off:.3f}x"
        if gm_on is not None and gm_off is not None
        else f"[bench] Summary: {len(valid_rows)} completed, {len(failed_rows)} failed",
        file=sys.stderr,
    )
    return 1 if failed_rows else 0


if __name__ == "__main__":
    raise SystemExit(main())
