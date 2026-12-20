#!/usr/bin/env python3
"""Automated all-benchmark JIT telemetry, native annotation, and x86-64 capture tool.

Captures fresh `_testinternalcapi.jit_stats()`, `_testinternalcapi.trace_summary()`,
full compiled-function tables, and top 1-3 hottest compiled units (contiguous hot +
cold x86-64 disassembly, native `jit_unit_annotations` blocks + instruction spans,
`pcmap`/`co_positions()` block-level source provenance, and `trace_unit_bytes`
for linked Trace-JIT roots) across ALL 4 PyJIT benchmark suites:

  1. pyperformance (121 results)
  2. apps16        (16 held-out apps via -S harness)
  3. real8         (8 containerized real-world apps)
  4. showcase      (5 containerized pure-Python/NumPy compute kernels)

Outputs one self-contained lazy-loadable JSON per benchmark:
  <out-dir>/asm/<suite>__<name>.json
plus a compact manifest:
  <out-dir>/asm_index.json

Usage:
  python3 pyjit/tools/capture_bench_profiles.py --iter iter36 --out-dir /path/to/cache
  python3 pyjit/tools/capture_bench_profiles.py --iter iter36 --only pyperformance__sympy_sum showcase__numpy_seam_carving
"""

from __future__ import annotations

import argparse
import base64
import concurrent.futures
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from collections import deque
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
BENCH_ROOT = REPO_ROOT / "pyjit" / "ports" / "benchmarks"
SHOWCASE_DIR = BENCH_ROOT / "jit_showcase"

DEFAULT_SCRATCH = Path(
    "/home/power/.gemini/antigravity-cli/brain/0b599bcd-6246-4b18-bd5d-33b22b1985ad/scratch"
)
DEFAULT_PYJIT_BIN = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-bolt/python"
)
DEFAULT_PYJIT_PREFIX = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/tj95-pgo-prefix"
)
DEFAULT_WHEELHOUSE = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/ports-wheelhouse"
)
DEFAULT_HO_DIR = Path(
    "/home/power/code/cpython/.worktrees/python-boil-the-ocean/build/pyjit-link-wave1/register-semantics59/tj95/ho"
)
DEFAULT_CAPTURE_CACHE = DEFAULT_SCRATCH / "site_v4_captures"

REAL8_BENCHMARKS = [
    "api_json_validation",
    "orm_sqlite_analytics",
    "template_doc_render",
    "etl_parquet_pipeline",
    "ml_tabular_workflow",
    "nlp_text_protobuf",
    "graph_config_policy",
    "async_greenlet_broker",
]

SHOWCASE_KERNELS = [
    "numpy_seam_carving",
    "fixed_key_dict_marshal",
    "raytrace_spheres_vec3",
    "astar_grid_pathfinding",
    "bytecode_vm_and_expr_eval",
]

APPS16_DEFAULT = [
    "django_template", "mako", "chameleon", "sympy_expand",
    "sqlalchemy_declarative", "docutils", "html5lib", "tomli_loads",
    "sqlglot_optimize", "hexiom", "pyflate", "pprint_pformat",
    "argparse_many_optionals", "bpe_tokeniser", "networkx_k_core",
    "dulwich_log",
]

# Exact mapping for pyperformance result names that differ from manifest target names
PYPERF_RESULT_OVERRIDES: dict[str, tuple[str, list[str]]] = {
    "many_optionals": ("bm_argparse", ["many_optionals"]),
    "subparsers": ("bm_argparse", ["subparsers"]),
    "async_tree_none": ("bm_async_tree", ["none"]),
    "async_tree_none_tg": ("bm_async_tree", ["none", "--task-groups"]),
    "base64_small": ("bm_base64", []),
    "base64_large": ("bm_base64", []),
    "urlsafe_base64_small": ("bm_base64", []),
    "base32_small": ("bm_base64", []),
    "base32_large": ("bm_base64", []),
    "base16_small": ("bm_base64", []),
    "base16_large": ("bm_base64", []),
    "ascii85_small": ("bm_base64", []),
    "ascii85_large": ("bm_base64", []),
    "base85_small": ("bm_base64", []),
    "base85_large": ("bm_base64", []),
    "bench_mp_pool": ("bm_concurrent_imap", []),
    "bench_thread_pool": ("bm_concurrent_imap", []),
    "deepcopy": ("bm_deepcopy", []),
    "deepcopy_reduce": ("bm_deepcopy", []),
    "deepcopy_memo": ("bm_deepcopy", []),
    "create_gc_cycles": ("bm_gc_collect", []),
    "logging_format": ("bm_logging", ["format"]),
    "logging_silent": ("bm_logging", ["silent"]),
    "logging_simple": ("bm_logging", ["simple"]),
    "shortest_path": ("bm_networkx", ["shortest_path"]),
    "connected_components": ("bm_networkx", ["connected_components"]),
    "k_core": ("bm_networkx", ["k_core"]),
    "pprint_safe_repr": ("bm_pprint", []),
    "pprint_pformat": ("bm_pprint", []),
    "scimark_fft": ("bm_scimark", ["fft"]),
    "scimark_lu": ("bm_scimark", ["lu"]),
    "scimark_monte_carlo": ("bm_scimark", ["monte_carlo"]),
    "scimark_sor": ("bm_scimark", ["sor"]),
    "scimark_sparse_mat_mult": ("bm_scimark", ["sparse_mat_mult"]),
    "sqlglot_v2_normalize": ("bm_sqlglot_v2", ["normalize"]),
    "sympy_expand": ("bm_sympy", ["expand"]),
    "sympy_integrate": ("bm_sympy", ["integrate"]),
    "sympy_sum": ("bm_sympy", ["sum"]),
    "sympy_str": ("bm_sympy", ["str"]),
    "xdsl_constant_fold": ("bm_xdsl", []),
    "xml_etree_parse": ("bm_xml_etree", ["parse"]),
    "xml_etree_iterparse": ("bm_xml_etree", ["iterparse"]),
    "xml_etree_generate": ("bm_xml_etree", ["generate"]),
    "xml_etree_process": ("bm_xml_etree", ["process"]),
}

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

# ---------------------------------------------------------------------------
# Self-contained in-process collector module (pure stdlib + _testinternalcapi)
# Mounted into host runs & Docker containers so zero container deps are needed.
# ---------------------------------------------------------------------------

COLLECTOR_HOOK_SOURCE = r'''
"""In-process PyJIT telemetry & raw machine-code collector (GIL-safe)."""
import base64
import ctypes
import dis
import gc
import inspect
import json
import linecache
import os
import struct
import sys
import types

try:
    import _testinternalcapi as _ti
except Exception:
    _ti = None

_BEFORE_JIT = None
_BEFORE_TRACE = None
_COLLECTED = False
_ORIG_OPEN = open
_ORIG_OS_REPLACE = os.replace

_COLLECTOR_FILES = frozenset({
    "pyjit_collector.py",
    "sitecustomize.py",
    "pyjit_bench_driver.py",
})

_NOISE_PATH_PARTS = (
    "/importlib/",
    "importlib._bootstrap",
    "/pyperf/",
    "/encodings/",
    "/codecs.py",
    "/posixpath.py",
    "/genericpath.py",
    "/ntpath.py",
    "/runpy.py",
    "/site.py",
    "/sysconfig/",
    "/_collections_abc.py",
    "/inspect.py",
    "/traceback.py",
    "/warnings.py",
    "/linecache.py",
    "/functools.py",
    "/abc.py",
    "/types.py",
    "/enum.py",
    "/os.py",
    "/io.py",
    "/stat.py",
    "/sre_",
    "/re/_parser.py",
    "/re/_compiler.py",
    "/weakref.py",
    "/contextlib.py",
    "/dataclasses.py",
    "/threading.py",
    "/subprocess.py",
    "/shutil.py",
    "/tempfile.py",
    "/pkgutil.py",
    "/zipimport.py",
)

def _json_safe(obj):
    if obj is None or isinstance(obj, (bool, int, float, str)):
        return obj
    if isinstance(obj, (bytes, bytearray)):
        return base64.b64encode(bytes(obj)).decode("ascii")
    if isinstance(obj, dict):
        return {str(k): _json_safe(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [_json_safe(x) for x in obj]
    return repr(obj)

def snapshot_before():
    global _BEFORE_JIT, _BEFORE_TRACE
    if _ti is None:
        return
    try:
        _BEFORE_JIT = _ti.jit_stats()
    except Exception:
        _BEFORE_JIT = None
    try:
        _BEFORE_TRACE = _ti.trace_summary()
    except Exception:
        _BEFORE_TRACE = None

def _is_collector_code(co):
    fn = co.co_filename or ""
    base = os.path.basename(fn)
    return base in _COLLECTOR_FILES or fn.startswith("<frozen ")

def _is_stdlib_noise(filename, bench_name):
    fn = (filename or "").replace("\\", "/")
    if not fn or fn.startswith("<"):
        return True
    b_low = (bench_name or "").lower()
    # Don't treat stdlib module as noise when that module IS the benchmark!
    if "argparse" in b_low or "many_optionals" in b_low or "subparsers" in b_low:
        if "/argparse.py" in fn:
            return False
    if "typing" in b_low and "/typing.py" in fn:
        return False
    if "logging" in b_low and "/logging/" in fn:
        return False
    if "pprint" in b_low and "/pprint.py" in fn:
        return False
    if "deepcopy" in b_low and "/copy.py" in fn:
        return False
    if "pathlib" in b_low and "/pathlib" in fn:
        return False
    if "pickle" in b_low and "/pickle.py" in fn:
        return False
    if "decimal" in b_low and ("decimal" in fn):
        return False
    if "xml_etree" in b_low and "/xml/" in fn:
        return False
    if "async" in b_low and "/asyncio/" in fn:
        return False
    if "base64" in b_low or "base32" in b_low or "base16" in b_low or "base85" in b_low or "ascii85" in b_low:
        if "/base64.py" in fn:
            return False
    if "concurrent" in b_low or "mp_pool" in b_low or "thread_pool" in b_low:
        if "/concurrent/" in fn or "/multiprocessing/" in fn or "/queue.py" in fn:
            return False
    if "2to3" in b_low and "lib2to3" in fn:
        return False
    for part in _NOISE_PATH_PARTS:
        if part in fn:
            return True
    if "/typing.py" in fn or "/argparse.py" in fn:
        return True
    return False

def _is_bench_local_file(filename, bench_name):
    fn = (filename or "").replace("\\", "/")
    if not fn or fn.startswith("<"):
        return False
    if "/bench.py" in fn or "bench_showcase.py" in fn or "run_benchmark.py" in fn:
        return True
    if "/benchmarks/bm_" in fn or "/pyjit/bench/" in fn:
        return True
    b_low = (bench_name or "").lower().replace("_", "")
    base_low = os.path.basename(fn).lower().replace("_", "")
    if b_low and len(b_low) >= 4 and (b_low in base_low or base_low.removesuffix(".py") in b_low):
        return True
    return False

def discover_compiled_codes():
    """GIL-safe discovery of live code objects via FunctionType, MethodType, modules, classes, frames, and co_consts."""
    seen = set()
    pending = []
    qual_by_code = {}

    def push_code(co, qname=None):
        if not isinstance(co, types.CodeType):
            return
        cid = id(co)
        if qname and cid not in qual_by_code:
            qual_by_code[cid] = qname
        if cid not in seen:
            seen.add(cid)
            pending.append(co)

    def inspect_obj(obj, prefix=""):
        if isinstance(obj, types.FunctionType):
            qn = getattr(obj, "__qualname__", None) or getattr(obj, "__name__", None)
            mod = getattr(obj, "__module__", None)
            full_q = f"{mod}.{qn}" if (mod and qn and mod != "__main__") else (qn or prefix)
            push_code(obj.__code__, full_q)
        elif isinstance(obj, types.MethodType):
            fn = obj.__func__
            if isinstance(fn, types.FunctionType):
                inspect_obj(fn, prefix)
        elif isinstance(obj, (staticmethod, classmethod)):
            fn = getattr(obj, "__func__", None)
            if isinstance(fn, types.FunctionType):
                inspect_obj(fn, prefix)
        elif isinstance(obj, property):
            for acc in (obj.fget, obj.fset, obj.fdel):
                if isinstance(acc, types.FunctionType):
                    inspect_obj(acc, prefix)

    # 1. Walk GC-tracked objects for FunctionType & MethodType
    for obj in gc.get_objects():
        t = type(obj)
        if t is types.FunctionType:
            inspect_obj(obj)
        elif t is types.MethodType:
            inspect_obj(obj)

    # 2. Walk loaded modules and classes (catches descriptors & non-GC refs)
    for mod_name, mod in list(sys.modules.items()):
        if mod is None:
            continue
        try:
            d = vars(mod)
        except Exception:
            continue
        for k, v in list(d.items()):
            if isinstance(v, types.FunctionType):
                inspect_obj(v, f"{mod_name}.{k}")
            elif isinstance(v, type):
                try:
                    cd = v.__dict__
                except Exception:
                    continue
                for ck, cv in list(cd.items()):
                    if isinstance(cv, (types.FunctionType, staticmethod, classmethod, property)):
                        inspect_obj(cv, f"{mod_name}.{v.__name__}.{ck}")

    # 3. Active frames
    try:
        for fr in sys._current_frames().values():
            while fr is not None:
                push_code(fr.f_code)
                fr = fr.f_back
    except Exception:
        pass

    # 4. Recursive co_consts traversal
    all_codes = []
    while pending:
        co = pending.pop()
        if _is_collector_code(co):
            continue
        all_codes.append((co, qual_by_code.get(id(co)) or getattr(co, "co_qualname", None) or co.co_name))
        for c in co.co_consts:
            if isinstance(c, types.CodeType):
                push_code(c, getattr(c, "co_qualname", None) or c.co_name)

    return all_codes

def _extract_source_lines(co):
    try:
        lines, first_lineno = inspect.getsourcelines(co)
        return [ln.rstrip("\n") for ln in lines], int(first_lineno)
    except Exception:
        pass
    # Fallback via linecache
    fn = co.co_filename
    first = int(co.co_firstlineno or 1)
    if fn and os.path.isfile(fn):
        all_lines = linecache.getlines(fn)
        if all_lines and 1 <= first <= len(all_lines):
            # Find approximate end line from co_positions
            max_ln = first
            try:
                for p in co.co_positions():
                    if p[0] and p[0] > max_ln:
                        max_ln = p[0]
                    if p[1] and p[1] > max_ln:
                        max_ln = p[1]
            except Exception:
                max_ln = min(len(all_lines), first + 80)
            end = min(len(all_lines), max(max_ln, first) + 1)
            if end - first > 350:
                end = first + 350
            return [ln.rstrip("\n") for ln in all_lines[first - 1 : end]], first
    return [], first

def _extract_code_base_info(co, qualname, unit_info):
    src_lines, first_lineno = _extract_source_lines(co)
    pcmap = []
    try:
        ir = _ti.get_ir_raw(co)
        if ir and len(ir) > 9 and ir[9]:
            pcmap = list(struct.unpack(f"<{len(ir[9]) // 4}I", ir[9]))
    except Exception:
        pcmap = []

    positions_lines = []
    try:
        positions_lines = [int(p[0]) if p[0] is not None else None for p in co.co_positions()]
    except Exception:
        positions_lines = []

    bc_insns = []
    try:
        last_ln = first_lineno
        for ins in dis.get_instructions(co, show_caches=False):
            ln = ins.positions.lineno if (ins.positions and ins.positions.lineno is not None) else ins.starts_line
            if ln is not None:
                last_ln = ln
            else:
                ln = last_ln
            bc_insns.append({
                "offset": int(ins.offset),
                "opname": ins.opname,
                "argrepr": (ins.argrepr or "")[:120],
                "line": int(ln) if ln is not None else None,
            })
            if len(bc_insns) >= 500:
                break
    except Exception:
        pass

    plans = []
    raw_plans = (unit_info or {}).get("plans") or {}
    if raw_plans:
        for k in sorted(raw_plans.keys(), key=lambda x: int(x)):
            w = int(k)
            v = raw_plans[k]
            cu = pcmap[w] if w < len(pcmap) else None
            ln = positions_lines[cu] if (cu is not None and cu < len(positions_lines)) else None
            plans.append({
                "pc": w,
                "op": str(v[0]),
                "status": str(v[1]),
                "bc_offset": int(cu * 2) if cu is not None else None,
                "line": int(ln) if ln is not None else None,
            })
            if len(plans) >= 500:
                break

    return {
        "qualname": qualname,
        "name": co.co_name,
        "filename": co.co_filename or "",
        "first_lineno": first_lineno,
        "source_lines": src_lines[:350],
        "bytecode": bc_insns,
        "plans": plans,
        "pcmap": pcmap,
        "positions_lines": positions_lines,
    }

def _unpack_trace_entries(co):
    out = []
    if _ti is None or not hasattr(_ti, "trace_entries"):
        return out
    try:
        rows = _ti.trace_entries(co) or []
    except Exception:
        return out
    for row in rows:
        # Exact schema: (word, state, aborts, threshold, linked, has_trace, count)
        if len(row) >= 7:
            word, state, aborts, threshold, linked, has_trace, count = row[:7]
            out.append({
                "word": int(word),
                "state": int(state),
                "aborts": int(aborts),
                "threshold": int(threshold),
                "linked": bool(linked),
                "has_trace": bool(has_trace),
                "count": int(count),
            })
    return out

def collect_and_write(out_path, bench_name="", suite="", extra_meta=None):
    global _COLLECTED
    if _COLLECTED or not out_path:
        return
    _COLLECTED = True

    if _ti is None:
        payload = {
            "status": "unsupported",
            "reason": "_testinternalcapi unavailable",
            "bench_name": bench_name,
            "suite": suite,
            "extra_meta": extra_meta or {},
        }
        _atomic_write(out_path, payload)
        return

    # 1. Snapshot counters BEFORE any discovery/serialization work!
    try:
        after_jit = _ti.jit_stats()
    except Exception as exc:
        after_jit = {"error": repr(exc)}
    try:
        after_trace = _ti.trace_summary()
    except Exception as exc:
        after_trace = {"error": repr(exc)}

    before_jit = _BEFORE_JIT or {}
    before_trace = _BEFORE_TRACE or {}

    jit_delta = {}
    if isinstance(after_jit, dict) and "codes" in after_jit:
        for k in ("codes", "compiles", "words", "hot_bytes", "cold_bytes", "memory_in_use", "handoffs"):
            if k in after_jit:
                jit_delta[k] = int(after_jit[k]) - int(before_jit.get(k, 0))
        if isinstance(after_jit.get("exits"), dict):
            b_ex = before_jit.get("exits") or {}
            jit_delta["exits"] = {
                ek: int(ev) - int(b_ex.get(ek, 0))
                for ek, ev in after_jit["exits"].items()
            }

    # 2. Discover compiled code objects (GIL-safe walk)
    discovered = discover_compiled_codes()
    compiled_entries = []
    for co, qualname in discovered:
        try:
            u = _ti.jit_unit(co)
        except Exception:
            u = None
        te = _unpack_trace_entries(co)
        linked_tes = [t for t in te if t["linked"] and t["has_trace"]]
        if u is None and not linked_tes:
            continue

        # Read chain[0] safely instead of assuming ranges[1]
        hot_addr = 0
        hot_bytes = 0
        cold_addr = 0
        cold_bytes = 0
        compiles = 0
        deopts = 0
        diverted = 0
        nwords = 0
        if u:
            compiles = int(u.get("compiles") or 0)
            deopts = int(u.get("deopts") or 0)
            diverted = int(u.get("diverted") or 0)
            nwords = int(u.get("nwords") or 0)
            chain = u.get("chain") or []
            active_c = None
            for c in chain:
                if not c.get("invalid"):
                    active_c = c
                    break
            if active_c is None and chain:
                active_c = chain[0]
            if active_c:
                hot_addr = int(active_c.get("start") or 0)
                hot_bytes = int(active_c.get("hot_bytes") or 0)
                cold_addr = int(active_c.get("cold_start") or 0)
                cold_bytes = int(active_c.get("cold_bytes") or 0)
            else:
                hot_bytes = int(u.get("hot_bytes") or 0)
                cold_bytes = int(u.get("cold_bytes") or 0)

        # Check trace_unit_bytes iterations for linked traces
        best_trace = None
        best_trace_iters = -1
        for lt in linked_tes:
            try:
                tb = _ti.trace_unit_bytes(co, lt["word"])
                if isinstance(tb, dict) and tb.get("code_bytes"):
                    iters = int(tb.get("iterations") or 0)
                    if iters > best_trace_iters:
                        best_trace_iters = iters
                        best_trace = tb
            except Exception:
                pass

        # Quick check if native annotations show a hot loop
        has_loop = False
        ann_tier = 2
        if u and hasattr(_ti, "jit_unit_annotations"):
            try:
                raw_ann = _ti.jit_unit_annotations(co)
                if isinstance(raw_ann, dict):
                    ann_tier = int(raw_ann.get("tier") or 2)
                    for b in raw_ann.get("blocks") or ():
                        if not b.get("is_cold") and int(b.get("loop_depth") or 0) > 0:
                            has_loop = True
                            break
            except Exception:
                pass

        fn = co.co_filename or ""
        is_noise = _is_stdlib_noise(fn, bench_name)
        is_local = _is_bench_local_file(fn, bench_name)

        compiled_entries.append({
            "co": co,
            "u": u,
            "te": te,
            "best_trace": best_trace,
            "qualname": qualname,
            "name": co.co_name,
            "filename": fn,
            "first_lineno": int(co.co_firstlineno or 1),
            "hot_addr": hot_addr,
            "hot_bytes": hot_bytes,
            "cold_addr": cold_addr,
            "cold_bytes": cold_bytes,
            "compiles": compiles,
            "deopts": deopts,
            "diverted": diverted,
            "nwords": nwords,
            "linked_traces": len(linked_tes),
            "trace_iterations": max(0, best_trace_iters),
            "has_loop": has_loop,
            "tier": "trace_jit" if best_trace is not None else f"method_t{ann_tier}",
            "is_noise": is_noise,
            "is_local": is_local,
        })

    # 3. Build compiled-functions summary table (top 20 by relevance + activity/size)
    compiled_entries.sort(
        key=lambda e: (
            1 if e["best_trace"] is not None else 0,
            1 if not e["is_noise"] else 0,
            1 if e["is_local"] else 0,
            e["trace_iterations"],
            1 if e["has_loop"] else 0,
            e["compiles"],
            e["hot_bytes"] + e["cold_bytes"],
        ),
        reverse=True,
    )

    functions_table = [
        {
            "qualname": e["qualname"],
            "name": e["name"],
            "filename": e["filename"],
            "first_lineno": e["first_lineno"],
            "tier": e["tier"],
            "hot_bytes": e["hot_bytes"],
            "cold_bytes": e["cold_bytes"],
            "compiles": e["compiles"],
            "deopts": e["deopts"],
            "diverted": e["diverted"],
            "nwords": e["nwords"],
            "linked_traces": e["linked_traces"],
            "trace_iterations": e["trace_iterations"],
            "has_loop": e["has_loop"],
            "is_local": e["is_local"],
        }
        for e in compiled_entries[:25]
    ]

    # 4. Extract raw bytes + native annotations + provenance for top 1-3 units
    MAX_RAW_HOT = 131072   # 128 KiB safety cap
    MAX_RAW_COLD = 65536   # 64 KiB safety cap
    raw_units = []
    seen_unit_ids = set()

    for e in compiled_entries:
        if len(raw_units) >= 3:
            break
        co = e["co"]
        u = e["u"]
        base_info = _extract_code_base_info(co, e["qualname"], u)

        # If this code object has a linked Trace-JIT root, capture the Trace-JIT unit cleanly (NO method annotations!)
        if e["best_trace"] is not None:
            tb = e["best_trace"]
            uid = f"trace:{e['qualname']}:w{tb.get('word', 0)}"
            if uid not in seen_unit_ids:
                seen_unit_ids.add(uid)
                t_hot = bytes(tb.get("code_bytes") or b"")
                t_cold = bytes(tb.get("cold_bytes") or b"")
                raw_units.append({
                    "unit_id": uid,
                    "tier": "trace_jit",
                    "x86_source": "trace_jit",
                    "selection_reason": f"linked trace root ({int(tb.get('iterations') or 0):,} iterations)",
                    **base_info,
                    "hot_addr": int(tb.get("base_addr") or 0),
                    "hot_bytes": len(t_hot),
                    "hot_b64": base64.b64encode(t_hot[:MAX_RAW_HOT]).decode("ascii"),
                    "hot_truncated": len(t_hot) > MAX_RAW_HOT,
                    "cold_addr": int(tb.get("cold_addr") or 0),
                    "cold_bytes": len(t_cold),
                    "cold_b64": base64.b64encode(t_cold[:MAX_RAW_COLD]).decode("ascii"),
                    "cold_truncated": len(t_cold) > MAX_RAW_COLD,
                    "compiles": e["compiles"],
                    "deopts": e["deopts"],
                    "diverted": e["diverted"],
                    "nwords": e["nwords"],
                    "trace_entries": e["te"],
                    "trace_meta": {
                        "name": tb.get("name"),
                        "word": int(tb.get("word") or 0),
                        "anchor": int(tb.get("anchor") or 0),
                        "iterations": int(tb.get("iterations") or 0),
                        "entry_off": int(tb.get("entry_off") or 0),
                        "nspills": int(tb.get("nspills") or 0),
                        "frame_size": int(tb.get("frame_size") or 0),
                        "exits": _json_safe(tb.get("exits") or []),
                        "sides": _json_safe(tb.get("sides") or []),
                    },
                    "native_annotations": None,
                })

        # Capture Method-JIT unit if available and we still have slots
        if u is not None and e["hot_addr"] and e["hot_bytes"] > 0 and len(raw_units) < 3:
            uid = f"method:{e['qualname']}:{e['first_lineno']}"
            if uid not in seen_unit_ids:
                seen_unit_ids.add(uid)
                try:
                    raw_hot = ctypes.string_at(e["hot_addr"], min(e["hot_bytes"], MAX_RAW_HOT))
                except Exception:
                    raw_hot = b""
                raw_cold = b""
                if e["cold_addr"] and e["cold_bytes"] > 0:
                    try:
                        raw_cold = ctypes.string_at(e["cold_addr"], min(e["cold_bytes"], MAX_RAW_COLD))
                    except Exception:
                        raw_cold = b""
                native_ann = None
                if hasattr(_ti, "jit_unit_annotations"):
                    try:
                        raw_ann = _ti.jit_unit_annotations(co)
                        if raw_ann:
                            native_ann = _json_safe(raw_ann)
                    except Exception:
                        native_ann = None
                raw_units.append({
                    "unit_id": uid,
                    "tier": "method_jit",
                    "x86_source": "method_jit",
                    "selection_reason": (
                        "hottest benchmark-local compiled loop" if (e["is_local"] and e["has_loop"])
                        else "benchmark-local compiled unit" if e["is_local"]
                        else "top active compiled unit"
                    ),
                    **base_info,
                    "hot_addr": e["hot_addr"],
                    "hot_bytes": e["hot_bytes"],
                    "hot_b64": base64.b64encode(raw_hot).decode("ascii"),
                    "hot_truncated": e["hot_bytes"] > MAX_RAW_HOT,
                    "cold_addr": e["cold_addr"],
                    "cold_bytes": e["cold_bytes"],
                    "cold_b64": base64.b64encode(raw_cold).decode("ascii"),
                    "cold_truncated": e["cold_bytes"] > MAX_RAW_COLD,
                    "compiles": e["compiles"],
                    "deopts": e["deopts"],
                    "diverted": e["diverted"],
                    "nwords": e["nwords"],
                    "trace_entries": e["te"],
                    "trace_meta": None,
                    "native_annotations": native_ann,
                })

    runtime_codes = int(after_jit.get("codes", 0)) if isinstance(after_jit, dict) else 0
    runtime_compiles = int(after_jit.get("compiles", 0)) if isinstance(after_jit, dict) else 0
    trace_roots = int(after_trace.get("roots_compiled", 0)) if isinstance(after_trace, dict) else 0

    if raw_units:
        status = "captured"
    elif runtime_compiles == 0 and trace_roots == 0:
        status = "no_compiled_units"
    else:
        status = "partial"

    payload = {
        "status": status,
        "bench_name": bench_name,
        "suite": suite,
        "pid": os.getpid(),
        "python_git": list(getattr(sys, "_git", ())),
        "discovered_compiled_count": len(compiled_entries),
        "runtime_compiled_codes": runtime_codes,
        "jit_stats": _json_safe(after_jit),
        "jit_stats_delta": _json_safe(jit_delta),
        "trace_summary": _json_safe(after_trace),
        "functions_table": functions_table,
        "raw_units": raw_units,
        "extra_meta": extra_meta or {},
    }
    _atomic_write(out_path, payload)

def _atomic_write(out_path, payload):
    tmp = f"{out_path}.{os.getpid()}.tmp"
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with _ORIG_OPEN(tmp, "w", encoding="utf-8") as f:
        json.dump(payload, f, separators=(",", ":"))
    _ORIG_OS_REPLACE(tmp, out_path)
'''

SITECUSTOMIZE_SOURCE = r'''
import atexit
import os

_OUT = os.environ.get("PYJIT_CAPTURE_OUT")
if _OUT:
    import pyjit_collector
    pyjit_collector.snapshot_before()
    _BENCH = os.environ.get("PYJIT_CAPTURE_BENCH", "")
    _SUITE = os.environ.get("PYJIT_CAPTURE_SUITE", "")
    atexit.register(pyjit_collector.collect_and_write, _OUT, _BENCH, _SUITE)
'''

# Unified in-process driver for pyperformance & apps16 (handles -S, multi-result scripts, async, bench_command!)
BENCH_DRIVER_SOURCE = r'''
import argparse
import asyncio
import json
import os
import runpy
import subprocess
import sys
import time
import types

import pyjit_collector

def _run_pyperf_target(args):
    target_name = args.result_name
    script_path = args.script
    script_args = json.loads(args.script_args_json)
    loops_hint = max(1, int(args.loops))
    out_path = args.out
    collector_dir = args.collector_dir

    # Keep runtime bounded (~0.3-2.0s per benchmark) while hitting JIT & trace thresholds
    ran_target = [False]
    cmd_capture_done = [False]
    recorded_timing = {}

    class CaptureRunner:
        def __init__(self, add_cmdline_args=None, **kwargs):
            self.argparser = argparse.ArgumentParser(add_help=False)
            self.metadata = {}
            self.args = None

        def parse_args(self, argv=None):
            ns, _unknown = self.argparser.parse_known_args(sys.argv[1:] if argv is None else argv)
            self.args = ns
            return ns

        def _exec_loop(self, name, call_loops):
            if name != target_name:
                return
            ran_target[0] = True
            pyjit_collector.snapshot_before()
            t0 = time.perf_counter()
            first = call_loops(1)
            dt1 = time.perf_counter() - t0
            if first is not None and isinstance(first, (int, float)) and first > 0:
                dt1 = float(first)
            # Pick loops so 1 iter takes ~40-150ms (capped to loops_hint) and run warmup + 3 iters
            if dt1 >= 0.08:
                use_loops = 1
                n_iters = 4
            elif dt1 >= 0.01:
                use_loops = min(loops_hint, max(1, int(0.08 / max(dt1, 1e-6))))
                n_iters = 4
            else:
                use_loops = min(max(loops_hint, 16), max(1, int(0.06 / max(dt1, 1e-7))))
                n_iters = 4
            times = [dt1]
            t_start = time.perf_counter()
            for _ in range(n_iters):
                if time.perf_counter() - t_start > 4.0:
                    break
                ti0 = time.perf_counter()
                call_loops(use_loops)
                times.append((time.perf_counter() - ti0) / max(1, use_loops))
            recorded_timing["loops_used"] = use_loops
            recorded_timing["iters_run"] = len(times)
            recorded_timing["sample_s"] = times
            pyjit_collector.collect_and_write(
                out_path,
                bench_name=target_name,
                suite="pyperformance",
                extra_meta={"harness": "pyperformance", "script": script_path, "args": script_args, **recorded_timing},
            )

        def bench_func(self, name, func, *fargs, inner_loops=None):
            def call_loops(loops):
                t0 = time.perf_counter()
                for _ in range(loops):
                    func(*fargs)
                return time.perf_counter() - t0
            self._exec_loop(name, call_loops)

        def bench_time_func(self, name, func, *fargs, inner_loops=None):
            self._exec_loop(name, lambda loops: func(loops, *fargs))

        def bench_async_func(self, name, func, *fargs, inner_loops=None, loop_factory=None):
            def call_loops(loops):
                async def _run():
                    for _ in range(loops):
                        await func(*fargs)
                t0 = time.perf_counter()
                if loop_factory is not None:
                    with asyncio.Runner(loop_factory=loop_factory) as ar:
                        ar.run(_run())
                else:
                    asyncio.run(_run())
                return time.perf_counter() - t0
            self._exec_loop(name, call_loops)

        def bench_command(self, name, command):
            if name != target_name:
                return
            ran_target[0] = True
            cmd_capture_done[0] = True
            # Special handling for python_startup / python_startup_no_site
            if target_name in ("python_startup", "python_startup_no_site"):
                no_site = ("-S" in command) or ("no_site" in target_name)
                check_cmd = [sys.executable]
                if no_site:
                    check_cmd.append("-S")
                check_cmd += [
                    "-c",
                    (
                        "import _testinternalcapi as ti, json, os, sys; "
                        "st=ti.jit_stats(); ts=ti.trace_summary(); "
                        "p={'status':'no_compiled_units' if (st.get('compiles',0)==0 and ts.get('roots_compiled',0)==0) else 'partial',"
                        "'bench_name':sys.argv[1],'suite':'pyperformance','pid':os.getpid(),"
                        "'python_git':list(getattr(sys,'_git',())),'discovered_compiled_count':0,"
                        "'runtime_compiled_codes':st.get('codes',0),'jit_stats':st,'jit_stats_delta':st,"
                        "'trace_summary':ts,'functions_table':[],'raw_units':[],"
                        "'extra_meta':{'harness':'pyperformance_command','command':sys.argv[2]}}; "
                        "open(sys.argv[3],'w').write(json.dumps(p))"
                    ),
                    target_name,
                    " ".join(command),
                    out_path,
                ]
                subprocess.run(check_cmd, check=True, timeout=15)
                return

            # General bench_command (e.g. 2to3): run child with sitecustomize collector
            env = dict(os.environ)
            prev_pp = env.get("PYTHONPATH", "")
            env["PYTHONPATH"] = collector_dir + (os.pathsep + prev_pp if prev_pp else "")
            env["PYJIT_CAPTURE_OUT"] = out_path
            env["PYJIT_CAPTURE_BENCH"] = target_name
            env["PYJIT_CAPTURE_SUITE"] = "pyperformance"
            env["PYTHON_JIT"] = "on"
            env["PYTHON_TRACE"] = "on"
            env["PYTHON_JIT_ANNOTATE"] = "1"
            env["PYTHON_TRACE_DUMP"] = "full"
            env["PYTHON_METHOD_DUMP"] = "all"
            subprocess.run(command, env=env, check=True, timeout=25)

    import builtins as _builtins
    fake_pyperf = types.ModuleType("pyperf")
    fake_pyperf.perf_counter = time.perf_counter
    fake_pyperf.Runner = CaptureRunner
    fake_pyperf.add_runs = lambda *a, **k: None
    fake_pyperf.python_implementation = lambda: "cpython"
    sys.modules["pyperf"] = fake_pyperf

    script_dir = os.path.dirname(os.path.abspath(script_path))
    sys.path.insert(0, script_dir)
    sys.argv = [script_path] + script_args
    runpy.run_path(script_path, init_globals={"__builtins__": _builtins}, run_name="__main__")

    if not ran_target[0]:
        raise RuntimeError(f"Target result {target_name!r} was not invoked by {script_path} {script_args}")

def _run_apps16_target(args):
    bench_id = args.result_name
    script_path = args.script
    script_args = json.loads(args.script_args_json)
    expected_result = args.expected_result
    out_path = args.out

    ran_target = [False]

    class HoCaptureRunner:
        def __init__(self, add_cmdline_args=None, **_):
            self.argparser = argparse.ArgumentParser(add_help=False)
            self.metadata = {}
            self.args = None

        def parse_args(self, argv=None):
            self.args, _ = self.argparser.parse_known_args(sys.argv[1:] if argv is None else argv)
            return self.args

        def _measure(self, name, call):
            if name != expected_result:
                return
            ran_target[0] = True
            pyjit_collector.snapshot_before()
            first = call(1)
            loops = max(1, min(64, int(0.05 / max(first, 1e-6))))
            t_start = time.perf_counter()
            for _ in range(3):
                if time.perf_counter() - t_start > 3.5:
                    break
                call(loops)
            pyjit_collector.collect_and_write(
                out_path,
                bench_name=bench_id,
                suite="apps16",
                extra_meta={"harness": "apps16_ho", "script": script_path, "args": script_args, "loops": loops},
            )

        def bench_func(self, name, func, *fargs):
            def call(loops):
                t0 = time.perf_counter()
                for _ in range(loops):
                    func(*fargs)
                return time.perf_counter() - t0
            self._measure(name, call)

        def bench_time_func(self, name, func, *fargs):
            self._measure(name, lambda loops: func(loops, *fargs))

    fake_pyperf = types.ModuleType("pyperf")
    fake_pyperf.perf_counter = time.perf_counter
    fake_pyperf.Runner = HoCaptureRunner
    sys.modules["pyperf"] = fake_pyperf

    script_dir = os.path.dirname(os.path.abspath(script_path))
    sys.path.insert(0, script_dir)
    sys.argv = [script_path] + script_args
    runpy.run_path(script_path, run_name="__main__")

    if not ran_target[0]:
        raise RuntimeError(f"Apps-16 result {expected_result!r} not invoked by {script_path}")

def main():
    p = argparse.ArgumentParser()
    p.add_argument("--mode", choices=("pyperformance", "apps16"), required=True)
    p.add_argument("--result-name", required=True)
    p.add_argument("--expected-result", default="")
    p.add_argument("--script", required=True)
    p.add_argument("--script-args-json", default="[]")
    p.add_argument("--loops", type=int, default=1)
    p.add_argument("--out", required=True)
    p.add_argument("--collector-dir", required=True)
    args = p.parse_args()
    if args.mode == "pyperformance":
        _run_pyperf_target(args)
    else:
        _run_apps16_target(args)

if __name__ == "__main__":
    main()
'''


# ---------------------------------------------------------------------------
# Host-side x86-64 disassembly, native bid/span attribution, and CFG metrics
# ---------------------------------------------------------------------------

_INSN_RE = re.compile(r"^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s)+)\s*(.*)$")
_HEX_ONLY_RE = re.compile(r"^[0-9a-f]{2}(?:\s+[0-9a-f]{2})*$")
_TARGET_HEX_RE = re.compile(r"0x([0-9a-f]+)")
_MEM_OP_RE = re.compile(r"\[([^\]]+)\]")
_REG_DISP_RE = re.compile(r"^([a-z0-9]+)(?:\s*([+-])\s*(0x[0-9a-f]+|\d+))?$")
_R11_IMM_LOAD_RE = re.compile(r"^(?:mov\s+r11d,|movabs\s+r11,|lea\s+r11,\s*\[rip)")
_TRACE_FRAME_SAVE_RE = re.compile(
    r"^mov\s+qword\s+ptr\s+\[rsp(?:\s*\+\s*(0x[0-9a-f]+|\d+))?\],\s*r13$"
)
_DST_REG_RE = re.compile(r"^([a-z0-9]+)\s*(?:,|$)")

# Fixed offsetof(_PyInterpreterFrame, slots) on 64-bit GIL builds (static_assert == 64).
# Offsets < FRAME_SLOTS_OFFSET are frame header metadata (executable, previous, funcobj,
# frame_obj, instr_ptr, ir_words, return_pc, depth, return_slot, owner, flags);
# offsets >= FRAME_SLOTS_OFFSET are value slots (Frame.slots[i]).
FRAME_SLOTS_OFFSET = 64

_CALLER_SAVED_REGS = frozenset({"rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11"})
_MEM_READ_ONLY_OPS = frozenset({"cmp", "test"})
_MEM_RW_OPS = frozenset({"add", "sub", "and", "or", "xor"})
_REG_WRITE_OPS = frozenset({
    "mov", "movabs", "movzx", "movsx", "movsxd", "lea",
    "add", "sub", "and", "or", "xor", "imul", "shl", "shr", "sar", "sal",
    "neg", "not", "inc", "dec", "pop", "cmove", "cmovne", "cmovl", "cmovle",
    "cmovg", "cmovge", "cmovs", "cmovns", "cmovb", "cmovbe", "cmova", "cmovae",
})

_FP_ARITH_OPS = frozenset({
    "addsd", "subsd", "mulsd", "divsd", "sqrtsd", "maxsd", "minsd",
    "addss", "subss", "mulss", "divss", "sqrtss",
    "vaddsd", "vsubsd", "vmulsd", "vdivsd", "vsqrtsd",
    "addpd", "subpd", "mulpd", "divpd",
})
_FP_CMP_OPS = frozenset({"ucomisd", "comisd", "ucomiss", "comiss", "vucomisd", "vcomisd"})
_FP_ARITH_SPAN_OPS = frozenset({
    "arith.AddDoubles", "arith.SubDoubles", "arith.MulDoubles",
    "arith.DivDoubles", "arith.NegDouble", "arith.Sqrt",
})


def objdump_bytes(raw_bytes: bytes, base_addr: int) -> str:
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
            timeout=20,
        )


def decode_section_insns(disasm_text: str, base_addr: int, section: str) -> list[dict[str, Any]]:
    insns: list[dict[str, Any]] = []
    for ln in disasm_text.splitlines():
        m = _INSN_RE.match(ln)
        if not m:
            continue
        addr = int(m.group(1), 16)
        raw_hex = m.group(2).strip()
        text = re.sub(r"\s+", " ", m.group(3).strip())
        if not text or _HEX_ONLY_RE.match(text):
            if insns:
                extra = raw_hex if not text else f"{raw_hex} {text}"
                insns[-1]["bytes"] = (insns[-1]["bytes"] + " " + extra).strip()
                insns[-1]["len"] = len(insns[-1]["bytes"].split())
                insns[-1]["off_end"] = insns[-1]["off"] + insns[-1]["len"]
            continue
        nbytes = len(raw_hex.split())
        off = addr - base_addr
        low = text.lower()
        op = low.split()[0]
        target_addr: int | None = None
        if op.startswith("j") or op == "call":
            tm = _TARGET_HEX_RE.search(low)
            if tm:
                target_addr = int(tm.group(1), 16)
        insns.append({
            "addr": addr,
            "off": off,
            "off_end": off + nbytes,
            "len": nbytes,
            "section": section,
            "bytes": raw_hex,
            "text": text,
            "mnemonic": op,
            "target_addr": target_addr,
        })
    return insns


def _parse_mem_access(ins: dict[str, Any]) -> tuple[str | None, str | None, int | None, bool]:
    """Parse a memory load/store instruction into (direction, base_reg, disp, has_index)."""
    op = ins["mnemonic"]
    if op == "lea":
        return None, None, None, False
    low = ins["text"].lower()
    br_pos = low.find("[")
    if br_pos == -1:
        return None, None, None, False
    comma = low.find(",")
    if op in _MEM_READ_ONLY_OPS:
        direction = "ld"
    elif op.startswith(("mov", "vmov")) or op in _MEM_RW_OPS:
        direction = "st" if (comma != -1 and br_pos < comma) else "ld"
    else:
        return None, None, None, False

    m = _MEM_OP_RE.search(low)
    if not m:
        return direction, None, None, False
    inner = m.group(1).strip()
    rm = _REG_DISP_RE.match(inner)
    if rm:
        base_reg = rm.group(1)
        if rm.group(2) is None:
            disp = 0
        else:
            disp = int(rm.group(3), 0) * (-1 if rm.group(2) == "-" else 1)
        return direction, base_reg, disp, False

    # Indexed addressing such as [r13+rcx*8+0x40] or [rax+rcx*8+0x40]
    base_m = re.match(r"^([a-z0-9]+)", inner)
    base_reg = base_m.group(1) if base_m else None
    return direction, base_reg, None, True


def _classify_frame_access(
    ins: dict[str, Any],
    ssa_text: str | None,
    x86_source: str,
    frame_regs: set[str] | None,
) -> str | None:
    """Distinguish Frame header metadata accesses from Frame.slots[...] value-slot accesses."""
    direction, base_reg, disp, has_index = _parse_mem_access(ins)
    if direction is None:
        return None

    # Priority 1: Explicit SSA field name (works for both self and child frames across tiers)
    if ssa_text and "Frame." in ssa_text:
        if "Frame.slots" in ssa_text:
            return "frame_slot_st" if direction == "st" else "frame_slot_ld"
        return "frame_hdr_st" if direction == "st" else "frame_hdr_ld"

    # Priority 2: Known frame-pointer base register
    # Method-JIT pins current _PyInterpreterFrame* in r13; Trace-JIT does NOT pin r13
    # (frame_regs tracks registers loaded from the trace prologue's saved frame slot).
    is_frame_reg = (
        (x86_source == "method_jit" and base_reg == "r13")
        or (frame_regs is not None and base_reg in frame_regs)
    )
    if not is_frame_reg:
        return None

    if has_index or (disp is not None and disp >= FRAME_SLOTS_OFFSET):
        return "frame_slot_st" if direction == "st" else "frame_slot_ld"
    if disp is not None and 0 <= disp < FRAME_SLOTS_OFFSET:
        return "frame_hdr_st" if direction == "st" else "frame_hdr_ld"
    return None


def _is_counter_op(
    ins: dict[str, Any],
    prev_ins: dict[str, Any] | None,
    span_op: str | None,
    blk_rop_op: str | None,
) -> bool:
    """Detect loop-entry, Jump.Warm OSR countdown, and trace.Loop iteration counters."""
    op = ins["mnemonic"]
    low = ins["text"].lower()
    if "dword ptr" not in low:
        return False
    # Unrolled trace.Loop iteration counter:
    # movabs r10, <addr>; mov r11d, DWORD PTR [r10]; add r11, <k>; mov DWORD PTR [r10], r11d
    if op == "mov" and low == "mov dword ptr [r10],r11d":
        if prev_ins is not None and prev_ins["text"].lower().startswith("add r11,"):
            return True
        return False
    # RIP-relative trace.Loop iteration counter: inc/dec/add DWORD PTR [rip+...]
    if op in ("inc", "dec", "add") and "[rip" in low:
        return True
    if op not in ("inc", "dec"):
        return False
    if span_op in ("own.Dup", "own.Close"):
        return False
    # Method-JIT Jump.Warm OSR countdown (mov r11d/r11, slot; dec DWORD PTR [r11])
    # and loop-entry counter (mov r11d/r11, slot; inc DWORD PTR [r11+0x8]).
    prev_loads_r11 = prev_ins is not None and _R11_IMM_LOAD_RE.match(prev_ins["text"].lower()) is not None
    if op == "dec":
        if ("[r11]" in low or "[r11+0x0]" in low) and (prev_loads_r11 or blk_rop_op == "Jump.Warm"):
            return True
    elif op == "inc":
        if "[r11+0x8]" in low and prev_loads_r11:
            return True
    return False


def _detect_trace_frame_save_off(hot_blocks: list[dict[str, Any]]) -> int | None:
    """Read the stack offset where trace prologue saves incoming frame pointer r13."""
    if not hot_blocks:
        return None
    for ins in hot_blocks[0].get("insns", [])[:12]:
        m = _TRACE_FRAME_SAVE_RE.match(ins["text"].lower())
        if m:
            return int(m.group(1), 0) if m.group(1) else 0
    return None


def _update_trace_frame_regs(
    ins: dict[str, Any],
    frame_regs: set[str],
    frame_save_off: int | None,
) -> None:
    """Track intra-block GPRs holding the saved Trace-JIT _PyInterpreterFrame* pointer."""
    if frame_save_off is None:
        return
    op = ins["mnemonic"]
    if op == "call":
        frame_regs.difference_update(_CALLER_SAVED_REGS)
        return
    if op not in _REG_WRITE_OPS:
        return
    low = ins["text"].lower()
    rest = low[len(op):].strip()
    if not rest or rest.startswith("["):
        return
    dm = _DST_REG_RE.match(rest)
    if not dm:
        return
    dst = dm.group(1)
    if op == "mov":
        comma = rest.find(",")
        src = rest[comma + 1:].strip() if comma != -1 else ""
        # Match mov <dst>, qword ptr [rsp+frame_save_off]
        if "[rsp" in src:
            sm = _MEM_OP_RE.search(src)
            if sm:
                rm = _REG_DISP_RE.match(sm.group(1).strip())
                if rm and rm.group(1) == "rsp":
                    sdisp = 0 if rm.group(2) is None else int(rm.group(3), 0) * (-1 if rm.group(2) == "-" else 1)
                    if sdisp == frame_save_off:
                        frame_regs.add(dst)
                        return
        # Reg-to-reg propagation
        if src in frame_regs:
            frame_regs.add(dst)
            return
    frame_regs.discard(dst)


def classify_insn(
    ins: dict[str, Any],
    span_op: str | None,
    target_is_cold: bool,
    is_backedge: bool,
    *,
    ssa_text: str | None = None,
    prev_ins: dict[str, Any] | None = None,
    blk_rop_op: str | None = None,
    x86_source: str = "method_jit",
    frame_regs: set[str] | None = None,
) -> str:
    op = ins["mnemonic"]
    low = ins["text"].lower()
    if op == "call":
        return "call"
    if op.startswith("j"):
        if target_is_cold and op != "jmp":
            return "guard"
        if is_backedge:
            return "backedge"
        return "branch"
    # Separate loop-entry / OSR / trace iteration counters before RC classification
    if _is_counter_op(ins, prev_ins, span_op, blk_rop_op):
        return "counter"
    # Genuine RC mutations vs surrounding null/immortal/tag predicate checks
    if span_op == "own.Dup":
        if op in ("inc", "add") and "[" in low and "[rip" not in low:
            return "rc_inc"
        return "rc_check"
    if span_op == "own.Close":
        if op in ("dec", "sub") and "[" in low and "[rip" not in low:
            return "rc_dec"
        return "rc_check"
    if op in _FP_ARITH_OPS:
        return "fp_arith"
    if op in _FP_CMP_OPS:
        return "fp_cmp"
    # Frame header metadata vs Frame.slots[...] value-slot accesses
    frame_cls = _classify_frame_access(ins, ssa_text, x86_source, frame_regs)
    if frame_cls is not None:
        return frame_cls
    if "xmm" in low or op.startswith(("movsd", "movss", "cvts", "cvtt")):
        return "fp_move"
    # Heuristic fallback for unspanned refcount ops (counters already filtered above)
    if op == "inc" and "dword ptr" in low and "[rip" not in low:
        return "rc_inc"
    if op == "dec" and "dword ptr" in low and "[rip" not in low:
        return "rc_dec"
    return "other"


def _honest_native_tag(tag: str, block_insns: list[dict[str, Any]], block_spans: list[dict[str, Any]]) -> tuple[str, str]:
    """Ensure native annotation labels match actual emitted ops in the block."""
    low = tag.lower().strip()
    if low == "unboxed f64 arithmetic":
        has_fp_arith = any(sp.get("op") in _FP_ARITH_SPAN_OPS for sp in block_spans) or any(
            ins["mnemonic"] in _FP_ARITH_OPS for ins in block_insns
        )
        if has_fp_arith:
            return "unboxed f64 arithmetic", "Unboxed IEEE-754 float64 arithmetic (native compiler annotation)"
        return "unboxed f64", "Unboxed IEEE-754 float64 value / conversion (native compiler flag)"
    return tag, f"Native compiler annotation: {tag}"


def _tag_kind(tag: str) -> str:
    low = tag.lower()
    if "loop" in low:
        return "loop"
    if "carry" in low or "sunk" in low or "pinned" in low or "inline" in low or "unbox" in low or "f64" in low or "int51" in low or "elide" in low or "fold" in low:
        return "opt"
    if "writeback" in low or "frame" in low:
        return "frame"
    if "guard" in low or "deopt" in low:
        return "guard"
    if "cold" in low:
        return "cold"
    if "call" in low:
        return "call"
    if "trace" in low:
        return "trace"
    return "jit"


def _rop_word_to_line(rop_pc: int | None, pcmap: list[int], positions_lines: list[int | None]) -> int | None:
    if rop_pc is None or rop_pc < 0 or rop_pc >= len(pcmap):
        return None
    cu = pcmap[rop_pc]
    if cu is None or cu < 0 or cu >= len(positions_lines):
        return None
    ln = positions_lines[cu]
    return int(ln) if ln is not None else None


def _partition_fallback_bbs(insns: list[dict[str, Any]], prefix: str) -> list[dict[str, Any]]:
    """O(n) address-indexed decoded basic block partitioning (used for Trace-JIT or missing native blocks)."""
    if not insns:
        return []
    addr_to_idx = {ins["addr"]: i for i, ins in enumerate(insns)}
    leaders = {0}
    for i, ins in enumerate(insns):
        tgt = ins["target_addr"]
        if tgt is not None and tgt in addr_to_idx:
            leaders.add(addr_to_idx[tgt])
        op = ins["mnemonic"]
        if op.startswith("j") or op == "ret":
            if i + 1 < len(insns):
                leaders.add(i + 1)
    sorted_leaders = sorted(leaders)
    blocks = []
    for k, s in enumerate(sorted_leaders):
        e = sorted_leaders[k + 1] if k + 1 < len(sorted_leaders) else len(insns)
        sub = insns[s:e]
        blocks.append({
            "bid": f"{prefix}{k}",
            "section": sub[0]["section"],
            "role": "trace_block" if prefix == "TB" else "objdump_block",
            "loop_depth": 0,
            "off_start": sub[0]["off"],
            "off_end": sub[-1]["off_end"],
            "rop_pc_start": None,
            "rop_pc_end": None,
            "line": None,
            "raw_tags": [],
            "insns": sub,
            "spans": [],
            "nguards": 0,
            "ncarry_in": 0,
            "nsunk_copies": 0,
        })
    return blocks


_METHOD_HDR_RE = re.compile(
    r"^\[method-jit\]\s+(\S+)\s+words=(\d+)\s+lowered=\S+\s+blocks=\S+\s+hot=(\d+)\s+cold=(\d+)\b"
)
_METHOD_CODE_RE = re.compile(r"^\s+code=\[(0x[0-9a-fA-F]+),")
_METHOD_BLK_RE = re.compile(r"^\s+B(\d+)\s+\[(hot|cold)\](?:\s+\[w(\d+)\s+([^\]]+)\])?")
_METHOD_IR_RE = re.compile(r"^\s{4}(%\d+)\s*=\s*(\S+)(.*)$")

_TRACE_STATUS_RE = re.compile(
    r"^status\s+(\S+)\s+header\s+w(\d+)\s+backedge\s+w(\d+)\s+entries\s+(\d+)\s+codes\s+(\d+)"
)
_TRACE_CODE_RE = re.compile(r"^code\s+c(\d+)\s+version\s+\d+\s+0x[0-9a-fA-F]+\s+(\S+)\s+(.*):(\d+)$")
_TRACE_LOG_ENTRY_RE = re.compile(
    r"^e\s+c(\d+)\s+w(\d+)\s+py\.(\S+)\s+next=w\d+\s+d(\d+)\b"
)
_TRACE_IR_LINE_RE = re.compile(
    r"^\s+(entry|e(\d+)\s+w(\d+)\s+py\.([^:]+)):\s*(?:\(([^)]+)\)\s+)?(%\d+)\s*=\s*(\S+)(.*)$"
)
_SNAP_WORD_RE = re.compile(r"\[(before|at|after)\s+w(\d+)\b([^\]]*)\]")
_SNAP_FRAME_RE = re.compile(r"\bf(\d+):")


def _clean_ssa_text(vid: str, op: str, rest: str) -> str:
    """Format a compiler-printed SSA IR instruction cleanly (strip verbose snapshot dump, keep operands & guard target)."""
    guard_tgt = ""
    tm = re.search(r"\s*->\s*(B\d+)\s*$", rest)
    if tm:
        guard_tgt = f" → {tm.group(1)}"
        rest = rest[: tm.start()]
    # Strip snapshot bracket [...]
    rest = re.sub(r"\s*\[[^\]]*\]", "", rest).strip()
    # Clean #-1 sentinel imm; format Field #slot neatly
    if rest.endswith("#-1"):
        rest = rest[:-3].strip()
    elif op in ("obj.LoadField", "obj.StoreField", "obj.InitField") and "Frame.slots " in rest:
        m_slot = re.search(r"#(\d+)$", rest)
        if m_slot:
            rest = rest[: m_slot.start()].strip().replace("Frame.slots ", f"Frame.slots[{m_slot.group(1)}] ", 1)
    elif op in ("arith.AddChecked", "arith.SubChecked", "arith.MulChecked", "arith.FloorDivChecked", "arith.DivDoubles", "val.FloatWord", "obj.AllocTuple", "frame.Unobserved"):
        rest = re.sub(r"\s+#0$", "", rest).strip()
    # Shorten giant 64-bit pointer constants to hex
    if op == "trace.Const":
        cm = re.match(r"^#(-?\d+)$", rest)
        if cm:
            iv = int(cm.group(1))
            if abs(iv) >= (1 << 32):
                rest = f"#0x{iv & ((1 << 64) - 1):x}"
    body = f"{op} {rest}".strip() if rest else op
    return f"{vid} = {body}{guard_tgt}"


def parse_jit_dump_file(
    dump_path: Path | None,
    raw_units: list[dict[str, Any]],
) -> tuple[dict[str, dict[str, Any]], dict[str, dict[str, Any]]]:
    """Stream-parse PYTHON_METHOD_DUMP=all & PYTHON_TRACE_DUMP=full for ONLY the captured raw_units."""
    method_dumps: dict[str, dict[str, Any]] = {}
    trace_dumps: dict[str, dict[str, Any]] = {}
    if dump_path is None or not dump_path.is_file() or not raw_units:
        return method_dumps, trace_dumps

    # Build lookup indexes for the 1-3 units we actually care about
    wanted_m_addrs: dict[int, list[str]] = {}
    wanted_m_sigs: dict[tuple[str, int, int, int], list[str]] = {}
    wanted_m_names: set[str] = set()
    wanted_traces: dict[tuple[int, int], list[dict[str, Any]]] = {}

    for ru in raw_units:
        uid = ru["unit_id"]
        if ru.get("x86_source") == "method_jit":
            ha = int(ru.get("hot_addr") or 0)
            if ha:
                wanted_m_addrs.setdefault(ha, []).append(uid)
            qn = ru.get("qualname") or ""
            nm = ru.get("name") or ""
            nw = int(ru.get("nwords") or 0)
            hb = int(ru.get("hot_bytes") or 0)
            cb = int(ru.get("cold_bytes") or 0)
            for cand in {qn, nm, qn.split(".")[-1]}:
                if cand:
                    wanted_m_names.add(cand)
                    wanted_m_sigs.setdefault((cand, nw, hb, cb), []).append(uid)
        elif ru.get("x86_source") == "trace_jit":
            tm = ru.get("trace_meta") or {}
            hdr = int(tm.get("anchor") or 0)
            be = int(tm.get("word") or 0)
            wanted_traces.setdefault((hdr, be), []).append(ru)

    if not wanted_m_addrs and not wanted_m_sigs and not wanted_traces:
        return method_dumps, trace_dumps

    mode = None  # None | "method" | "trace_log" | "trace_ir"
    cur_m: dict[str, Any] | None = None
    cur_m_bid: int | None = None
    cur_t: dict[str, Any] | None = None

    def flush_method() -> None:
        nonlocal cur_m, cur_m_bid
        if cur_m is None:
            return
        matched_uids: list[str] = []
        if cur_m["hot_addr"] in wanted_m_addrs:
            matched_uids = wanted_m_addrs[cur_m["hot_addr"]]
        else:
            sig = (cur_m["cname"], cur_m["words"], cur_m["hot"], cur_m["cold"])
            matched_uids = wanted_m_sigs.get(sig, [])
            if not matched_uids:
                short = cur_m["cname"].split(".")[-1]
                matched_uids = wanted_m_sigs.get((short, cur_m["words"], cur_m["hot"], cur_m["cold"]), [])
        for uid in matched_uids:
            method_dumps[uid] = cur_m
        cur_m = None
        cur_m_bid = None

    def flush_trace() -> None:
        nonlocal cur_t
        if cur_t is None or cur_t.get("is_side") or not cur_t.get("ir_insns"):
            cur_t = None
            return
        cands = wanted_traces.get((cur_t["header"], cur_t["backedge"]), [])
        c0 = cur_t["codes"].get(0) or {}
        c0_name = c0.get("name", "")
        c0_short = c0_name.split(".")[-1]
        c0_file = c0.get("filename", "")
        for ru in cands:
            ru_nm = ru.get("name") or ""
            ru_qn = ru.get("qualname") or ""
            ru_fn = ru.get("filename") or ""
            if (
                c0_name == ru_nm
                or c0_name == ru_qn
                or c0_short == ru_nm
                or (c0_file and ru_fn and os.path.basename(c0_file) == os.path.basename(ru_fn) and c0_short == ru_nm)
            ):
                trace_dumps[ru["unit_id"]] = cur_t
        cur_t = None

    try:
        with open(dump_path, "r", encoding="utf-8", errors="replace") as f:
            for raw_line in f:
                line = raw_line.rstrip("\r\n")
                if not line:
                    continue

                if line.startswith("[method-jit] "):
                    if mode == "method":
                        flush_method()
                    elif mode in ("trace_log", "trace_ir"):
                        flush_trace()
                    mode = None
                    mm = _METHOD_HDR_RE.match(line)
                    if mm:
                        cname = mm.group(1)
                        nw = int(mm.group(2))
                        hb = int(mm.group(3))
                        cb = int(mm.group(4))
                        short = cname.split(".")[-1]
                        if cname in wanted_m_names or short in wanted_m_names:
                            cur_m = {
                                "cname": cname,
                                "words": nw,
                                "hot": hb,
                                "cold": cb,
                                "hot_addr": 0,
                                "blocks": {},
                            }
                            cur_m_bid = None
                            mode = "method"
                    continue

                if line == "pytrace-log 1":
                    if mode == "method":
                        flush_method()
                    elif mode in ("trace_log", "trace_ir"):
                        flush_trace()
                    mode = "trace_log" if wanted_traces else None
                    cur_t = (
                        {
                            "status": "",
                            "header": -1,
                            "backedge": -1,
                            "codes": {},
                            "log_entries": [],
                            "opt_stats": {},
                            "ir_insns": [],
                            "seen_loop": False,
                            "is_side": False,
                            "keep": False,
                        }
                        if wanted_traces
                        else None
                    )
                    continue

                if mode == "method" and cur_m is not None:
                    cm = _METHOD_CODE_RE.match(line)
                    if cm:
                        cur_m["hot_addr"] = int(cm.group(1), 16)
                        continue
                    bm = _METHOD_BLK_RE.match(line)
                    if bm:
                        cur_m_bid = int(bm.group(1))
                        cur_m["blocks"].setdefault(cur_m_bid, [])
                        continue
                    if cur_m_bid is not None:
                        im = _METHOD_IR_RE.match(line)
                        if im:
                            vid, op, rest = im.group(1), im.group(2), im.group(3)
                            cur_m["blocks"][cur_m_bid].append({
                                "id": vid,
                                "op": op,
                                "ssa": _clean_ssa_text(vid, op, rest),
                            })
                            continue
                    if not line.startswith(" "):
                        flush_method()
                        mode = None
                    continue

                if mode == "trace_log" and cur_t is not None:
                    if line.startswith("status "):
                        sm = _TRACE_STATUS_RE.match(line)
                        if sm and sm.group(1) == "closed":
                            hdr = int(sm.group(2))
                            be = int(sm.group(3))
                            cur_t["status"] = "closed"
                            cur_t["header"] = hdr
                            cur_t["backedge"] = be
                            if (hdr, be) in wanted_traces:
                                cur_t["keep"] = True
                            else:
                                cur_t = None
                                mode = None
                        else:
                            cur_t = None
                            mode = None
                        continue
                    if line.startswith("code c"):
                        cm = _TRACE_CODE_RE.match(line)
                        if cm:
                            cur_t["codes"][int(cm.group(1))] = {
                                "name": cm.group(2),
                                "filename": cm.group(3),
                                "first_lineno": int(cm.group(4)),
                            }
                        continue
                    if line.startswith("e c"):
                        em = _TRACE_LOG_ENTRY_RE.match(line)
                        if em:
                            cur_t["log_entries"].append({
                                "code": int(em.group(1)),
                                "word": int(em.group(2)),
                                "arm": em.group(3),
                                "depth": int(em.group(4)),
                            })
                        continue
                    if line.startswith("side parent "):
                        cur_t["is_side"] = True
                        cur_t = None
                        mode = None
                        continue
                    if line == "pytrace-trace 1":
                        mode = "trace_ir"
                        continue
                    if line.startswith("pytrace-trace refused:"):
                        cur_t = None
                        mode = None
                        continue
                    continue

                if mode == "trace_ir" and cur_t is not None:
                    if line.startswith("opt: "):
                        toks = line[5:].split()
                        for ti in range(0, len(toks) - 1, 2):
                            try:
                                cur_t["opt_stats"][toks[ti]] = int(toks[ti + 1])
                            except ValueError:
                                pass
                        continue
                    if line.startswith("instructions ") or line.startswith("work: "):
                        continue
                    if line.startswith("  "):
                        im = _TRACE_IR_LINE_RE.match(line)
                        if im:
                            e_idx = int(im.group(2)) if im.group(2) is not None else None
                            e_word = int(im.group(3)) if im.group(3) is not None else None
                            e_arm = im.group(4).split(" as ")[0].strip() if im.group(4) else None
                            macro = im.group(5) or ""
                            vid = im.group(6)
                            op = im.group(7)
                            rest = im.group(8)
                            if op == "trace.Loop":
                                cur_t["seen_loop"] = True
                            snap_m = _SNAP_WORD_RE.search(rest)
                            snap_word = int(snap_m.group(2)) if snap_m else None
                            snap_nframes = 1
                            if snap_m:
                                fnums = [int(x) for x in _SNAP_FRAME_RE.findall(snap_m.group(3))]
                                if fnums:
                                    snap_nframes = 1 + max(fnums)
                            is_peeled = not cur_t["seen_loop"]
                            is_exiting = (snap_word is not None) and (op != "trace.Flush")
                            cur_t["ir_insns"].append({
                                "id": vid,
                                "op": op,
                                "ssa": _clean_ssa_text(vid, op, rest),
                                "entry_idx": e_idx,
                                "entry_word": e_word,
                                "arm": e_arm,
                                "macro": macro,
                                "snap_word": snap_word,
                                "snap_nframes": snap_nframes,
                                "is_peeled": is_peeled,
                                "is_exiting": is_exiting,
                            })
                            continue
                    # Any other non-indented line terminates trace_ir
                    flush_trace()
                    mode = None

        if mode == "method":
            flush_method()
        elif mode in ("trace_log", "trace_ir"):
            flush_trace()
    except Exception:
        pass

    return method_dumps, trace_dumps


def _align_trace_exits_to_ir(
    exits: list[dict[str, Any]],
    ir_insns: list[dict[str, Any]],
) -> dict[int, int]:
    """Monotonic DP alignment of trace_unit_bytes exits[0..M-1] against exiting IR insns."""
    exiting = [(idx, ins) for idx, ins in enumerate(ir_insns) if ins.get("is_exiting")]
    m = len(exits)
    n = len(exiting)
    if m == 0 or n == 0:
        return {}

    # DP table: maximize match score between exits[:i] and exiting[:j]
    NEG = -10**9
    dp = [[NEG] * (n + 1) for _ in range(m + 1)]
    bt = [[0] * (n + 1) for _ in range(m + 1)]  # 1=match, 2=skip_ir, 3=skip_exit
    for j in range(n + 1):
        dp[0][j] = 0
    for i in range(1, m + 1):
        dp[i][0] = -2 * i
        bt[i][0] = 3

    for i in range(1, m + 1):
        ex = exits[i - 1]
        ex_w = int(ex.get("word", -1))
        ex_p = bool(ex.get("peeled", False))
        ex_nf = int(ex.get("nframes", 1))
        for j in range(1, n + 1):
            _, ir = exiting[j - 1]
            # Option 2: skip IR op (e.g. folded FloorDivChecked)
            best = dp[i][j - 1]
            choice = 2
            # Option 3: skip exit (rare)
            cand_skip_ex = dp[i - 1][j] - 3
            if cand_skip_ex > best:
                best = cand_skip_ex
                choice = 3
            # Option 1: match exit i-1 to exiting IR j-1
            ir_w = ir.get("snap_word")
            ir_p = bool(ir.get("is_peeled", False))
            ir_nf = int(ir.get("snap_nframes", 1))
            if ir_w == ex_w:
                if ir_p == ex_p and ir_nf == ex_nf:
                    sc = 12
                elif ir_p == ex_p:
                    sc = 6
                else:
                    sc = 2
                cand = dp[i - 1][j - 1] + sc
                if cand > best:
                    best = cand
                    choice = 1
            dp[i][j] = best
            bt[i][j] = choice

    mapping: dict[int, int] = {}
    i, j = m, n
    while i > 0 and j > 0:
        c = bt[i][j]
        if c == 1:
            ex_id = int(exits[i - 1].get("id", i - 1))
            mapping[ex_id] = exiting[j - 1][0]
            i -= 1
            j -= 1
        elif c == 2:
            j -= 1
        else:
            i -= 1
    return mapping


def _x86_matches_ir_op(ins: dict[str, Any], ir_op: str) -> bool:
    """Strict instruction-family compatibility for attributing trace x86 insns within an exit-bounded IR slice."""
    mn = ins["mnemonic"]
    low = ins["text"].lower()
    # Never attribute stack prologue/epilogue or register-allocator spill/reload ([rsp+...]) to IR ops
    if mn in ("push", "pop", "nop", "ret") or "rsp" in low:
        return False
    if ir_op in ("arith.AddDoubles",):
        return mn in ("addsd", "vaddsd")
    if ir_op in ("arith.SubDoubles",):
        return mn in ("subsd", "vsubsd")
    if ir_op in ("arith.MulDoubles",):
        return mn in ("mulsd", "vmulsd")
    if ir_op in ("arith.DivDoubles",):
        return mn in ("divsd", "vdivsd")
    if ir_op in ("arith.Sqrt",):
        return mn in ("sqrtsd", "vsqrtsd")
    if ir_op in ("arith.NegDouble",):
        return mn in ("xorpd", "pxor", "vxorpd")
    if ir_op == "val.IntToDouble":
        return mn.startswith("cvts")
    if ir_op == "val.FloatWord":
        return mn in ("ucomisd", "comisd")
    if ir_op in ("val.AsDouble", "val.FromDouble"):
        return ("xmm" in low) and mn in ("movq", "vmovq")
    if ir_op in ("arith.MulChecked", "arith.Mul"):
        return mn in ("imul", "mul")
    if ir_op in ("arith.AddChecked", "arith.Add"):
        return mn in ("add", "lea")
    if ir_op in ("arith.SubChecked", "arith.Sub"):
        return mn == "sub"
    if ir_op in ("arith.FloorDivChecked", "arith.Shr", "arith.Shl", "arith.And", "arith.Or", "arith.Xor"):
        return mn in ("sar", "shr", "shl", "sal", "idiv", "and", "or", "xor")
    if ir_op in ("arith.Eq", "arith.Ne", "arith.Lt", "arith.LtU", "arith.Le", "arith.Gt", "arith.Ge"):
        return mn in ("cmp", "test", "ucomisd", "comisd")
    if ir_op == "val.Present":
        return mn in ("test", "cmp")
    if ir_op in ("val.IsObject", "val.BothInlineFloat", "val.BothInlineInt", "val.IntOutsideInline", "val.CursorIsVacant"):
        return mn in ("cmp", "test", "shr", "sar", "bt")
    if ir_op in ("val.IntScaled", "val.FromIntScaled"):
        return mn in ("shl", "sar", "shr", "or")
    if ir_op in ("obj.LoadField", "mem.Load64", "mem.Load32", "mem.Load16", "mem.Load8"):
        comma = low.find(",")
        return mn.startswith("mov") and "[" in low and (comma == -1 or low.find("[") > comma)
    if ir_op in ("obj.StoreField", "obj.InitField", "mem.Store64", "mem.Store32"):
        comma = low.find(",")
        return mn.startswith("mov") and "[" in low and comma != -1 and low.find("[") < comma
    if ir_op in ("obj.AddressAt",):
        return mn in ("lea", "add")
    if ir_op == "own.Dup":
        return mn in ("inc", "add") and "[" in low
    if ir_op == "own.Close":
        return mn in ("dec", "sub", "call")
    if ir_op.startswith(("obj.Alloc", "call.", "own.Retire", "frame.Unobserved")):
        return mn == "call"
    return False


def _enrich_trace_block_insns(
    blk_insns: list[dict[str, Any]],
    ir_slice: list[dict[str, Any]],
    exit_ir_map: dict[int, int],
    all_ir: list[dict[str, Any]],
) -> dict[int, str]:
    """Return off -> rich SSA annotation string for instructions in a trace hot block."""
    if not blk_insns or not ir_slice:
        return {}
    out: dict[int, str] = {}
    # Filter to code-emitting SSA ops (skip trivial constants/thread/frame/phi/guard)
    non_guard_ops = [
        ir for ir in ir_slice
        if ir["op"] not in (
            "trace.Const", "trace.Thread", "trace.Frame", "trace.Loop", "trace.Phi",
            "trace.Guard", "trace.PollGuard", "trace.Flush",
        )
    ]
    ir_cursor = 0
    for ins in blk_insns:
        tgt_bid = ins.get("tgt_bid")
        if tgt_bid and tgt_bid.startswith("Exit") and ins.get("cls") in ("guard", "branch"):
            try:
                eid = int(tgt_bid[4:])
                if eid in exit_ir_map:
                    out[ins["off"]] = all_ir[exit_ir_map[eid]]["ssa"]
                    continue
            except ValueError:
                pass
        # Match against next compatible IR op in the block's exact IR slice
        for j in range(ir_cursor, min(len(non_guard_ops), ir_cursor + 8)):
            if _x86_matches_ir_op(ins, non_guard_ops[j]["op"]):
                out[ins["off"]] = non_guard_ops[j]["ssa"]
                ir_cursor = j + 1
                break
    return out


def _classify_trace_regions(
    hot_blocks: list[dict[str, Any]],
    cold_blocks: list[dict[str, Any]],
    preds_map: dict[str, list[str]],
    succs_map: dict[str, list[str]],
) -> str | None:
    """Partition trace blocks into peeled prefix, steady-state loop body, reentry adapters, and cold exits.

    Uses the trace.Loop iteration counter header + forward/reverse CFG reachability so every
    steady-state loop block (between the header and trace.Loop backedge, including exit-less
    and call-flush blocks) gets loop_depth=1 and region='loop', while peeled prefix blocks,
    trailing reentry adapters, and cold exit stubs keep loop_depth=0.
    """
    for cb in cold_blocks:
        cb["region"] = "exit"
        cb["loop_depth"] = 0
    if not hot_blocks:
        return None

    bid_to_idx = {b["bid"]: i for i, b in enumerate(hot_blocks)}
    hot_bids = set(bid_to_idx.keys())
    succs_hot = {b["bid"]: [s for s in succs_map.get(b["bid"], []) if s in hot_bids] for b in hot_blocks}
    preds_hot = {b["bid"]: [p for p in preds_map.get(b["bid"], []) if p in hot_bids] for b in hot_blocks}

    # 1. Hot blocks reachable from TB0 (main trace entry); unreachable roots are reentry adapters
    from_entry: set[str] = set()
    q: deque[str] = deque([hot_blocks[0]["bid"]])
    while q:
        u = q.popleft()
        if u in from_entry:
            continue
        from_entry.add(u)
        for v in succs_hot[u]:
            if v not in from_entry:
                q.append(v)

    # 2. Identify the steady-state loop header H
    # Primary: hot block reachable from entry carrying the trace.Loop iteration counter
    header_bid: str | None = None
    for b in hot_blocks:
        if b["bid"] not in from_entry:
            continue
        for fi in b.get("formatted_insns", []):
            if fi.get("cls") == "counter":
                header_bid = b["bid"]
                break
        if header_bid is not None:
            break

    # Fallback 1: block whose aligned SSA IR contains trace.Loop
    if header_bid is None:
        for b in hot_blocks:
            if b["bid"] in from_entry and any("trace.Loop" in s for s in b.get("ssa_ir") or []):
                header_bid = b["bid"]
                break

    # Fallback 2: target of the widest backward edge reachable from entry
    if header_bid is None:
        best_span = -1
        for b in hot_blocks:
            if b["bid"] not in from_entry:
                continue
            for fi in b.get("formatted_insns", []):
                tgt = fi.get("tgt_bid")
                if fi.get("backedge") and tgt in from_entry:
                    span = bid_to_idx[b["bid"]] - bid_to_idx[tgt]
                    if span > best_span:
                        best_span = span
                        header_bid = tgt

    # 3. Natural steady-state loop body = (forward-reachable from H) ∩ (reverse-reachable from H-latches)
    steady_bids: set[str] = set()
    if header_bid is not None:
        fwd: set[str] = set()
        q = deque([header_bid])
        while q:
            u = q.popleft()
            if u in fwd:
                continue
            fwd.add(u)
            for v in succs_hot[u]:
                if v not in fwd:
                    q.append(v)
        latches = [p for p in preds_hot[header_bid] if p in fwd]
        if latches:
            rev: set[str] = set()
            q = deque(latches)
            while q:
                u = q.popleft()
                if u in rev:
                    continue
                rev.add(u)
                if u == header_bid:
                    continue
                for p in preds_hot[u]:
                    if p in fwd and p not in rev:
                        q.append(p)
            steady_bids = (fwd & rev) | {header_bid}

    # 4. Stamp authoritative region, loop_depth, and role on every hot block
    for b in hot_blocks:
        bid = b["bid"]
        if bid in steady_bids:
            b["region"] = "loop"
            b["loop_depth"] = 1
            b["role"] = "trace_loop_header" if bid == header_bid else "trace_loop"
            if bid == header_bid and "trace loop header" not in b["raw_tags"]:
                b["raw_tags"].append("trace loop header")
        elif bid not in from_entry:
            b["region"] = "adapter"
            b["loop_depth"] = 0
            b["role"] = "trace_reentry_adapter"
        else:
            b["region"] = "peeled"
            b["loop_depth"] = 0
            b["role"] = "trace_peeled"

    return header_bid


def _rop_range_to_lines(
    rop_start: int | None,
    rop_end: int | None,
    pcmap: list[int],
    positions_lines: list[int | None],
) -> list[int]:
    if rop_start is None:
        return []
    lo = max(0, rop_start)
    hi = rop_end if (rop_end is not None and rop_end >= lo) else lo
    hi = min(hi, len(pcmap) - 1) if pcmap else -1
    seen: list[int] = []
    for w in range(lo, hi + 1):
        ln = _rop_word_to_line(w, pcmap, positions_lines)
        if ln is not None and ln not in seen:
            seen.append(ln)
    return seen


def process_raw_unit(
    raw_u: dict[str, Any],
    method_dump: dict[str, Any] | None = None,
    trace_dump: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Disassemble raw hot+cold bytes and build accurate CFG blocks, spans, and metrics."""
    tier = raw_u["tier"]
    x86_source = raw_u["x86_source"]
    hot_addr = int(raw_u.get("hot_addr") or 0)
    cold_addr = int(raw_u.get("cold_addr") or 0)
    hot_bytes_total = int(raw_u.get("hot_bytes") or 0)
    cold_bytes_total = int(raw_u.get("cold_bytes") or 0)

    raw_hot = base64.b64decode(raw_u.get("hot_b64") or "")
    raw_cold = base64.b64decode(raw_u.get("cold_b64") or "")

    hot_insns = decode_section_insns(objdump_bytes(raw_hot, hot_addr), hot_addr, "hot") if raw_hot else []
    cold_insns = decode_section_insns(objdump_bytes(raw_cold, cold_addr), cold_addr, "cold") if raw_cold else []

    pcmap = raw_u.get("pcmap") or []
    positions_lines = raw_u.get("positions_lines") or []
    plans = raw_u.get("plans") or []
    plans_by_pc = {int(p["pc"]): p for p in plans}

    # Only consume native Method-JIT annotations when x86_source == "method_jit"!
    native_ann = raw_u.get("native_annotations") if x86_source == "method_jit" else None
    native_stats = (native_ann.get("stats") or {}) if isinstance(native_ann, dict) else {}
    raw_spans = (native_ann.get("spans") or []) if isinstance(native_ann, dict) else []
    raw_blocks = (native_ann.get("blocks") or []) if isinstance(native_ann, dict) else []

    # Index spans by (is_cold, bid) and by section for fast overlap lookup
    spans_by_sec_bid: dict[tuple[bool, int], list[dict[str, Any]]] = {}
    for sp in raw_spans:
        key = (bool(sp.get("is_cold")), int(sp.get("bid", -1)))
        spans_by_sec_bid.setdefault(key, []).append(sp)

    def partition_with_native_blocks(
        insns: list[dict[str, Any]],
        is_cold: bool,
    ) -> list[dict[str, Any]]:
        sec_name = "cold" if is_cold else "hot"
        nblocks = [
            b for b in raw_blocks
            if bool(b.get("is_cold")) == is_cold
            and isinstance(b.get("off_start"), int)
            and isinstance(b.get("off_end"), int)
            and b["off_end"] > b["off_start"]
        ]
        nblocks.sort(key=lambda b: (int(b["off_start"]), int(b["bid"])))
        if not nblocks:
            return _partition_fallback_bbs(insns, "CB" if is_cold else "BB")

        out_blocks: list[dict[str, Any]] = []
        cursor = 0
        n_ins = len(insns)
        synth_idx = 0

        for nb in nblocks:
            s_off = int(nb["off_start"])
            e_off = int(nb["off_end"])
            # Any gap instructions before s_off (e.g. entry prologue before B0) become an explicit contiguous block
            gap_insns = []
            while cursor < n_ins and insns[cursor]["off"] < s_off:
                gap_insns.append(insns[cursor])
                cursor += 1
            if gap_insns:
                out_blocks.append({
                    "bid": f"{'C' if is_cold else ''}P{synth_idx}",
                    "section": sec_name,
                    "role": "entry_prologue" if (not is_cold and synth_idx == 0) else "gap",
                    "loop_depth": 0,
                    "off_start": gap_insns[0]["off"],
                    "off_end": gap_insns[-1]["off_end"],
                    "rop_pc_start": None,
                    "rop_pc_end": None,
                    "line": None,
                    "raw_tags": [],
                    "insns": gap_insns,
                    "spans": [],
                    "nguards": 0,
                    "ncarry_in": 0,
                    "nsunk_copies": 0,
                })
                synth_idx += 1

            blk_insns = []
            while cursor < n_ins and insns[cursor]["off"] < e_off:
                blk_insns.append(insns[cursor])
                cursor += 1
            if not blk_insns:
                continue

            rop_s = nb.get("rop_pc_start")
            rop_e = nb.get("rop_pc_end")
            rop_s_val = int(rop_s) if isinstance(rop_s, int) and rop_s >= 0 else None
            rop_e_val = int(rop_e) if isinstance(rop_e, int) and rop_e >= 0 else None
            blk_lines = _rop_range_to_lines(rop_s_val, rop_e_val, pcmap, positions_lines)
            ln = blk_lines[0] if blk_lines else _rop_word_to_line(rop_s_val, pcmap, positions_lines)
            bid_num = int(nb["bid"])
            raw_blk_spans = spans_by_sec_bid.get((is_cold, bid_num), [])
            dump_blk_ir = (method_dump.get("blocks") or {}).get(bid_num, []) if method_dump else []
            blk_spans = []
            ir_pos = 0
            for sp in raw_blk_spans:
                sp_copy = dict(sp)
                sp_op = sp_copy.get("op")
                if sp_op and dump_blk_ir:
                    found_ir = None
                    # First search forward in a local window, then to end
                    for j in range(ir_pos, min(len(dump_blk_ir), ir_pos + 16)):
                        if dump_blk_ir[j]["op"] == sp_op:
                            found_ir = dump_blk_ir[j]
                            ir_pos = j + 1
                            break
                    if found_ir is None:
                        for j in range(ir_pos, len(dump_blk_ir)):
                            if dump_blk_ir[j]["op"] == sp_op:
                                found_ir = dump_blk_ir[j]
                                ir_pos = j + 1
                                break
                    if found_ir is not None:
                        sp_copy["ssa"] = found_ir["ssa"]
                        sp_copy["vid"] = found_ir["id"]
                blk_spans.append(sp_copy)

            out_blocks.append({
                "bid": f"B{bid_num}",
                "section": sec_name,
                "role": str(nb.get("role") or ("cold_deopt" if is_cold else "body")),
                "loop_depth": int(nb.get("loop_depth") or 0),
                "off_start": s_off,
                "off_end": e_off,
                "rop_pc_start": rop_s_val,
                "rop_pc_end": rop_e_val,
                "line": ln,
                "lines": blk_lines,
                "raw_tags": [str(t) for t in (nb.get("annotations") or []) if t],
                "insns": blk_insns,
                "spans": blk_spans,
                "ssa_ir": [ir["ssa"] for ir in dump_blk_ir],
                "nguards": int(nb.get("nguards") or 0),
                "ncarry_in": int(nb.get("ncarry_in") or 0),
                "nsunk_copies": int(nb.get("nsunk_copies") or 0),
            })

        # Trailing instructions (if any) stay contiguous
        if cursor < n_ins:
            tail = insns[cursor:]
            out_blocks.append({
                "bid": f"{'C' if is_cold else ''}T{synth_idx}",
                "section": sec_name,
                "role": "epilogue",
                "loop_depth": 0,
                "off_start": tail[0]["off"],
                "off_end": tail[-1]["off_end"],
                "rop_pc_start": None,
                "rop_pc_end": None,
                "line": None,
                "raw_tags": [],
                "insns": tail,
                "spans": [],
                "nguards": 0,
                "ncarry_in": 0,
                "nsunk_copies": 0,
            })
        return out_blocks

    trace_meta_out = dict(raw_u.get("trace_meta") or {}) if raw_u.get("trace_meta") else None
    trace_exit_ir_map: dict[int, int] = {}
    trace_ir_list: list[dict[str, Any]] = []
    trace_entry_root_word: dict[int, int] = {}
    trace_entry_code_idx: dict[int, int] = {}
    trace_codes_map: dict[int, dict[str, Any]] = {}

    if x86_source == "method_jit" and raw_blocks:
        hot_blocks = partition_with_native_blocks(hot_insns, is_cold=False)
        cold_blocks = partition_with_native_blocks(cold_insns, is_cold=True)
        annotation_origin = "native_jit_blocks_and_ssa_ir" if method_dump else "native_jit_blocks_and_spans"
        source_mapping_quality = "compiler_block_rop_pcmap"
    elif x86_source == "trace_jit":
        hot_blocks = _partition_fallback_bbs(hot_insns, "TB")
        # Partition cold trace exit stubs by recorded exit stub_off when present
        t_exits = (raw_u.get("trace_meta") or {}).get("exits") or []
        if trace_dump and trace_dump.get("ir_insns"):
            trace_ir_list = trace_dump["ir_insns"]
            trace_codes_map = trace_dump.get("codes") or {}
            cur_root_w = int((raw_u.get("trace_meta") or {}).get("anchor") or 0)
            for ei, le in enumerate(trace_dump.get("log_entries") or []):
                if le["depth"] == 0 and le["code"] == 0:
                    cur_root_w = le["word"]
                trace_entry_root_word[ei] = cur_root_w
                trace_entry_code_idx[ei] = le["code"]
            trace_exit_ir_map = _align_trace_exits_to_ir(t_exits, trace_ir_list)
            if trace_meta_out is not None:
                if trace_dump.get("opt_stats"):
                    trace_meta_out["opt_stats"] = trace_dump["opt_stats"]
                callees = [
                    c["name"] for ci, c in sorted(trace_codes_map.items())
                    if ci > 0 and c.get("name")
                ]
                if callees:
                    trace_meta_out["inlined_callees"] = callees

        if cold_insns and t_exits:
            sorted_exits = sorted(
                [ex for ex in t_exits if isinstance(ex.get("stub_off"), int)],
                key=lambda ex: int(ex["stub_off"]),
            )
            cold_blocks = []
            c_idx = 0
            for idx_e, ex in enumerate(sorted_exits):
                s_off = int(ex["stub_off"])
                e_off = int(sorted_exits[idx_e + 1]["stub_off"]) if idx_e + 1 < len(sorted_exits) else (cold_insns[-1]["off_end"] + 1)
                while c_idx < len(cold_insns) and cold_insns[c_idx]["off"] < s_off:
                    c_idx += 1
                sub = []
                while c_idx < len(cold_insns) and cold_insns[c_idx]["off"] < e_off:
                    sub.append(cold_insns[c_idx])
                    c_idx += 1
                if not sub:
                    continue
                eid = int(ex.get("id", idx_e))
                w = ex.get("word")
                nf = int(ex.get("nframes", 1))
                ex_ssa_ir: list[str] = []
                ex_rop_op = None
                ex_root_w = int(w) if (isinstance(w, int) and nf <= 1) else None
                if eid in trace_exit_ir_map:
                    ir_op = trace_ir_list[trace_exit_ir_map[eid]]
                    ex_ssa_ir = [ir_op["ssa"]]
                    if ir_op.get("arm"):
                        ex_rop_op = f"py.{ir_op['arm']}"
                    if ir_op.get("entry_idx") is not None:
                        ex_root_w = trace_entry_root_word.get(ir_op["entry_idx"], ex_root_w)
                ln = _rop_word_to_line(ex_root_w, pcmap, positions_lines)
                cold_blocks.append({
                    "bid": f"Exit{eid}",
                    "section": "cold",
                    "role": "trace_exit_stub",
                    "loop_depth": 0,
                    "off_start": sub[0]["off"],
                    "off_end": sub[-1]["off_end"],
                    "rop_pc_start": ex_root_w,
                    "rop_pc_end": None,
                    "rop_op_override": ex_rop_op,
                    "line": ln,
                    "lines": [ln] if ln is not None else [],
                    "raw_tags": [f"exit count={ex.get('count', 0)}" + (" (linked)" if ex.get("linked") else "")],
                    "insns": sub,
                    "spans": [],
                    "ssa_ir": ex_ssa_ir,
                    "nguards": 0,
                    "ncarry_in": 0,
                    "nsunk_copies": 0,
                })
            if not cold_blocks:
                cold_blocks = _partition_fallback_bbs(cold_insns, "CB")
        else:
            cold_blocks = _partition_fallback_bbs(cold_insns, "CB")
        annotation_origin = "trace_jit_ir_and_exits" if trace_exit_ir_map else "trace_jit_exits_and_cfg"
        source_mapping_quality = "trace_ir_rop_pcmap" if trace_exit_ir_map else "trace_anchor_and_exit_words"
    else:
        hot_blocks = _partition_fallback_bbs(hot_insns, "BB")
        cold_blocks = _partition_fallback_bbs(cold_insns, "CB")
        annotation_origin = "decoded_cfg_only"
        source_mapping_quality = "unavailable"

    # Build address -> block ID lookup across hot + cold sections for exact branch target resolution
    all_blocks = hot_blocks + cold_blocks
    addr_to_bid: dict[int, tuple[str, bool]] = {}
    for blk in all_blocks:
        is_c = blk["section"] == "cold"
        for ins in blk["insns"]:
            addr_to_bid[ins["addr"]] = (blk["bid"], is_c)

    # First pass: resolve branch targets, classify instructions, attach exact spans, build preds/succs
    preds_map: dict[str, list[str]] = {b["bid"]: [] for b in all_blocks}
    succs_map: dict[str, list[str]] = {b["bid"]: [] for b in all_blocks}
    backedge_header_bids: set[str] = set()

    def _add_edge(src_bid: str, dst_bid: str) -> None:
        if dst_bid not in succs_map[src_bid]:
            succs_map[src_bid].append(dst_bid)
        if src_bid not in preds_map[dst_bid]:
            preds_map[dst_bid].append(src_bid)

    trace_frame_save_off = _detect_trace_frame_save_off(hot_blocks) if x86_source == "trace_jit" else None

    for sec_blocks in (hot_blocks, cold_blocks):
        for bi, blk in enumerate(sec_blocks):
            blk_spans = blk["spans"]
            blk_rop_op = blk.get("rop_op_override")
            if not blk_rop_op and blk["rop_pc_start"] is not None and blk["rop_pc_start"] in plans_by_pc:
                blk_rop_op = plans_by_pc[blk["rop_pc_start"]]["op"]
            frame_regs: set[str] | None = set() if (x86_source == "trace_jit" and blk["section"] == "hot") else None
            formatted_insns = []
            last_sp_idx = -1
            prev_raw_ins: dict[str, Any] | None = None
            for ins in blk["insns"]:
                # Match instruction to exact native span by half-open interval overlap
                matched_op = None
                matched_ssa = None
                matched_vid = None
                matched_sp_idx = -1
                for si, sp in enumerate(blk_spans):
                    sp_s = int(sp.get("off_start", -1))
                    sp_e = int(sp.get("off_end", -1))
                    if ins["off"] < sp_e and sp_s < ins["off_end"]:
                        matched_op = sp.get("op")
                        matched_ssa = sp.get("ssa")
                        matched_vid = sp.get("vid")
                        matched_sp_idx = si
                        break

                tgt_addr = ins["target_addr"]
                tgt_bid = None
                tgt_is_cold = False
                is_backedge = False
                if tgt_addr is not None:
                    resolved = addr_to_bid.get(tgt_addr)
                    if resolved is not None:
                        tgt_bid, tgt_is_cold = resolved
                        if blk["section"] == "hot" and not tgt_is_cold and tgt_addr <= ins["addr"]:
                            is_backedge = True
                            backedge_header_bids.add(tgt_bid)
                        _add_edge(blk["bid"], tgt_bid)
                    elif cold_addr and cold_addr <= tgt_addr < cold_addr + max(cold_bytes_total, 1):
                        tgt_is_cold = True

                cls = classify_insn(
                    ins,
                    matched_op,
                    tgt_is_cold,
                    is_backedge,
                    ssa_text=matched_ssa,
                    prev_ins=prev_raw_ins,
                    blk_rop_op=blk_rop_op,
                    x86_source=x86_source,
                    frame_regs=frame_regs,
                )
                if frame_regs is not None:
                    _update_trace_frame_regs(ins, frame_regs, trace_frame_save_off)
                prev_raw_ins = ins
                rec: dict[str, Any] = {
                    "off": ins["off"],
                    "text": ins["text"],
                    "cls": cls,
                }
                if matched_ssa:
                    if matched_sp_idx == last_sp_idx and matched_vid:
                        rec["op"] = f"↳ {matched_vid} ({matched_op})"
                    else:
                        rec["op"] = matched_ssa
                    rec["op_raw"] = matched_op
                elif matched_op:
                    rec["op"] = matched_op
                last_sp_idx = matched_sp_idx
                if tgt_bid is not None:
                    rec["tgt_bid"] = tgt_bid
                    if tgt_is_cold:
                        rec["tgt_cold"] = True
                elif tgt_is_cold and tgt_addr is not None:
                    rec["tgt_cold_off"] = tgt_addr - cold_addr
                if is_backedge:
                    rec["backedge"] = True
                formatted_insns.append(rec)

            # Fallthrough edge if last instruction is not unconditional jmp / ret
            if blk["insns"] and bi + 1 < len(sec_blocks):
                last_mn = blk["insns"][-1]["mnemonic"]
                if last_mn not in ("jmp", "ret", "ud2"):
                    _add_edge(blk["bid"], sec_blocks[bi + 1]["bid"])

            blk["formatted_insns"] = formatted_insns

    # Trace-JIT post-pass: attribute every hot trace block to its exact SSA IR slice,
    # Python source line(s), peel/steady-loop phase, inlined callee, and per-insn SSA!
    if x86_source == "trace_jit" and hot_blocks:
        t_exits_by_id = {
            int(ex.get("id", i)): ex
            for i, ex in enumerate((raw_u.get("trace_meta") or {}).get("exits") or [])
        }
        anchor_w = int((raw_u.get("trace_meta") or {}).get("anchor") or 0)
        prev_ir_idx = -1
        for bi, blk in enumerate(hot_blocks):
            fins = blk["formatted_insns"]
            # Find cold Exit{id} targets branched to from this hot block
            blk_exit_ids: list[int] = []
            for fi in fins:
                tb = fi.get("tgt_bid")
                if tb and tb.startswith("Exit"):
                    try:
                        blk_exit_ids.append(int(tb[4:]))
                    except ValueError:
                        pass

            if trace_ir_list and trace_exit_ir_map:
                mapped_eids = [eid for eid in blk_exit_ids if eid in trace_exit_ir_map]
                ir_slice: list[dict[str, Any]] = []
                if mapped_eids:
                    hi_ir = max(trace_exit_ir_map[eid] for eid in mapped_eids)
                    lo_ir = min(prev_ir_idx + 1, hi_ir)
                    ir_slice = trace_ir_list[lo_ir : hi_ir + 1]
                    prev_ir_idx = max(prev_ir_idx, hi_ir)
                elif any(fi.get("backedge") for fi in fins) and prev_ir_idx + 1 < len(trace_ir_list):
                    ir_slice = trace_ir_list[prev_ir_idx + 1 :]
                    prev_ir_idx = len(trace_ir_list) - 1

                if ir_slice:
                    blk["ssa_ir"] = [ir["ssa"] for ir in ir_slice]
                    # Root words -> Python source lines (handles inlined callees via caller call-site word!)
                    rwords: list[int] = []
                    arms: list[str] = []
                    callees_in_blk: list[str] = []
                    has_trace_loop = False
                    all_peeled = True
                    any_steady = False
                    for ir in ir_slice:
                        if ir["op"] == "trace.Loop":
                            has_trace_loop = True
                        if not ir.get("is_peeled", True):
                            all_peeled = False
                            any_steady = True
                        ei = ir.get("entry_idx")
                        if ei is not None:
                            rw = trace_entry_root_word.get(ei)
                            if rw is not None and rw not in rwords:
                                rwords.append(rw)
                            ci = trace_entry_code_idx.get(ei, 0)
                            if ci > 0 and ci in trace_codes_map:
                                cname = trace_codes_map[ci]["name"]
                                if cname and cname not in callees_in_blk:
                                    callees_in_blk.append(cname)
                            if ir.get("arm"):
                                a_lbl = f"py.{ir['arm']}"
                                if a_lbl not in arms:
                                    arms.append(a_lbl)
                        else:
                            if anchor_w not in rwords:
                                rwords.append(anchor_w)

                    blk_lines: list[int] = []
                    for rw in rwords:
                        ln = _rop_word_to_line(rw, pcmap, positions_lines)
                        if ln is not None and ln not in blk_lines:
                            blk_lines.append(ln)
                    if blk_lines:
                        blk["lines"] = blk_lines
                        # Prefer the last non-anchor line if entry prologue and first body op share a block
                        blk["line"] = blk_lines[-1] if len(blk_lines) > 1 else blk_lines[0]
                    if rwords:
                        blk["rop_pc_start"] = rwords[0]
                        blk["rop_pc_end"] = rwords[-1]
                    if arms:
                        blk["rop_op_override"] = " · ".join(arms[:3])
                    if has_trace_loop:
                        blk["raw_tags"].append("trace loop header")
                    for cn in callees_in_blk[:2]:
                        blk["raw_tags"].append(f"inlined {cn}")

                    # Per-instruction rich SSA attribution within this exit-bounded slice
                    # Build temp merged insn dicts carrying mnemonic + tgt_bid + cls
                    merged_for_match = [
                        {**raw_i, "tgt_bid": fi.get("tgt_bid"), "cls": fi.get("cls")}
                        for raw_i, fi in zip(blk["insns"], fins)
                    ]
                    off_to_ssa = _enrich_trace_block_insns(
                        merged_for_match, ir_slice, trace_exit_ir_map, trace_ir_list
                    )
                    for raw_i, fi in zip(blk["insns"], fins):
                        ssa_s = off_to_ssa.get(fi["off"])
                        if ssa_s:
                            fi["op"] = ssa_s
                            if fi["cls"] == "other" and "Frame." in ssa_s:
                                fcls = _classify_frame_access(raw_i, ssa_s, "trace_jit", None)
                                if fcls is not None:
                                    fi["cls"] = fcls
            else:
                # Fallback without trace dump: map directly from Exit{id}.word for root-frame exits
                blk_lines = []
                rwords = []
                for eid in blk_exit_ids:
                    ex = t_exits_by_id.get(eid)
                    if not ex:
                        continue
                    w = ex.get("word")
                    nf = int(ex.get("nframes", 1))
                    if isinstance(w, int) and nf <= 1:
                        if w not in rwords:
                            rwords.append(w)
                        ln = _rop_word_to_line(w, pcmap, positions_lines)
                        if ln is not None and ln not in blk_lines:
                            blk_lines.append(ln)
                if blk_lines:
                    blk["lines"] = blk_lines
                    blk["line"] = blk_lines[0]
                    blk["rop_pc_start"] = rwords[0]

        # Propagate line to small exit-less trace blocks (e.g. join/backedge blocks) from immediate neighbor
        for bi, blk in enumerate(hot_blocks):
            if blk.get("line") is None:
                for nb_i in (bi - 1, bi + 1):
                    if 0 <= nb_i < len(hot_blocks) and hot_blocks[nb_i].get("line") is not None:
                        blk["line"] = hot_blocks[nb_i]["line"]
                        blk["lines"] = list(hot_blocks[nb_i].get("lines") or [blk["line"]])
                        break

        # Authoritative CFG-based trace region & steady-state loop depth classification
        _classify_trace_regions(hot_blocks, cold_blocks, preds_map, succs_map)

    # Build final block objects with ALL honest tags (never capped at 4!)
    def finalize_blocks(sec_blocks: list[dict[str, Any]]) -> list[dict[str, Any]]:
        res = []
        for blk in sec_blocks:
            tags: list[dict[str, str]] = []
            seen_t: set[str] = set()

            def add_t(tag: str, kind: str, detail: str, source: str) -> None:
                if tag in seen_t:
                    return
                seen_t.add(tag)
                tags.append({"tag": tag, "kind": kind, "detail": detail, "source": source})

            # Native compiler block annotations (with honest f64 relabeling!)
            for raw_t in blk["raw_tags"]:
                htag, hdet = _honest_native_tag(raw_t, blk["insns"], blk["spans"])
                src = "native_jit" if x86_source == "method_jit" else "trace_jit"
                add_t(htag, _tag_kind(htag), hdet, src)

            # Trace region tag (peeled / loop / adapter / exit)
            blk_region = blk.get("region")
            if blk_region == "peeled":
                add_t("peeled", "trace", "Peeled trace prefix (depth=0)", "derived")
            elif blk_region == "loop":
                add_t("loop", "loop", "Steady-state trace loop body (depth>=1)", "derived")
            elif blk_region == "adapter":
                add_t("adapter", "trace", "Trace reentry adapter stub (depth=0)", "derived")
            elif blk_region == "exit":
                add_t("exit", "cold", "Cold trace exit stub (depth=0)", "derived")

            if blk["role"] and blk["role"] not in (
                "body", "cold", "cold_deopt", "objdump_block", "trace_block", "gap",
                "trace_peeled", "trace_loop", "trace_loop_header", "trace_reentry_adapter",
            ):
                r_lbl = blk["role"].replace("_", " ")
                add_t(r_lbl, _tag_kind(r_lbl), f"Block role: {blk['role']}", "native_jit" if x86_source == "method_jit" else "derived")

            fins = blk["formatted_insns"]
            if blk["bid"] in backedge_header_bids:
                add_t("loop header", "loop", "Target of backward branch", "derived")
            if any(x.get("backedge") for x in fins):
                add_t("loop backedge", "loop", "Closes loop back to header", "derived")

            guards = sum(1 for x in fins if x["cls"] == "guard")
            if guards:
                add_t("branch to cold", "guard", f"{guards} conditional branch(es) to cold section", "derived")
            calls = sum(1 for x in fins if x["cls"] == "call")
            if calls:
                add_t("call", "call", f"{calls} call instruction(s)", "derived")
            ctrs = sum(1 for x in fins if x["cls"] == "counter")
            if ctrs:
                add_t("counter", "loop", f"{ctrs} loop/trace iteration counter op(s)", "derived")
            rc_ops = sum(1 for x in fins if x["cls"] in ("rc_inc", "rc_dec"))
            if rc_ops:
                add_t("rc ops", "frame", f"{rc_ops} refcount increment/decrement mutation(s)", "derived")
            fslot_st = sum(1 for x in fins if x["cls"] == "frame_slot_st")
            if fslot_st:
                add_t("frame slot store", "frame", f"{fslot_st} Frame.slots[...] value-slot store(s)", "derived")
            fhdr_st = sum(1 for x in fins if x["cls"] == "frame_hdr_st")
            if fhdr_st:
                add_t("frame header store", "frame", f"{fhdr_st} Frame header metadata store(s)", "derived")
            fpa = sum(1 for x in fins if x["cls"] == "fp_arith")
            if fpa:
                add_t("fp arith", "opt", f"{fpa} scalar floating-point arithmetic instruction(s)", "derived")
            fpc = sum(1 for x in fins if x["cls"] == "fp_cmp")
            if fpc:
                add_t("fp cmp", "opt", f"{fpc} floating-point comparison instruction(s)", "derived")

            rop_op_name = blk.get("rop_op_override")
            if not rop_op_name and blk["rop_pc_start"] is not None and blk["rop_pc_start"] in plans_by_pc:
                rop_op_name = plans_by_pc[blk["rop_pc_start"]]["op"]

            # Unique native SSA ops in this block (for inline IR disclosure!)
            span_ops_summary: list[str] = []
            for sp in blk["spans"]:
                ssa_s = sp.get("ssa")
                op_s = sp.get("op")
                if ssa_s:
                    span_ops_summary.append(ssa_s)
                elif op_s:
                    slot = sp.get("slot", -1)
                    s_txt = f"{op_s} (slot {slot})" if isinstance(slot, int) and slot >= 0 else str(op_s)
                    span_ops_summary.append(s_txt)

            blk_lines_final = blk.get("lines") or ([blk["line"]] if blk.get("line") is not None else [])
            blk_ssa_ir = blk.get("ssa_ir") or []

            blk_out: dict[str, Any] = {
                "bid": blk["bid"],
                "section": blk["section"],
                "role": blk["role"],
                "loop_depth": blk["loop_depth"],
                "off_start": blk["off_start"],
                "off_end": blk["off_end"],
                "rop_pc_start": blk["rop_pc_start"],
                "rop_pc_end": blk["rop_pc_end"],
                "rop_op": rop_op_name,
                "line": blk["line"],
                "lines": blk_lines_final,
                "preds": preds_map.get(blk["bid"], []),
                "succs": succs_map.get(blk["bid"], []),
                "tags": tags,
                "span_ops": span_ops_summary,
                "ssa_ir": blk_ssa_ir[:80],
                "insns": fins,
            }
            if blk_region is not None:
                blk_out["region"] = blk_region
            res.append(blk_out)
        return res

    fin_hot = finalize_blocks(hot_blocks)
    fin_cold = finalize_blocks(cold_blocks)

    # Compute exact factual instruction summary metrics across full hot section & loop blocks
    def sum_cls(blks: list[dict[str, Any]]) -> dict[str, int]:
        c = {
            "blocks": len(blks),
            "insns": 0,
            "guards": 0,
            "calls": 0,
            "rc_inc": 0,
            "rc_dec": 0,
            "rc_checks": 0,
            "counter_ops": 0,
            "frame_st": 0,
            "frame_ld": 0,
            "frame_slot_st": 0,
            "frame_slot_ld": 0,
            "frame_hdr_st": 0,
            "frame_hdr_ld": 0,
            "fp_arith": 0,
            "fp_cmp": 0,
            "sse_total": 0,
        }
        for b in blks:
            for ins in b["insns"]:
                c["insns"] += 1
                cls = ins["cls"]
                if cls == "guard":
                    c["guards"] += 1
                elif cls == "call":
                    c["calls"] += 1
                elif cls == "rc_inc":
                    c["rc_inc"] += 1
                elif cls == "rc_dec":
                    c["rc_dec"] += 1
                elif cls == "rc_check":
                    c["rc_checks"] += 1
                elif cls == "counter":
                    c["counter_ops"] += 1
                elif cls == "frame_slot_st":
                    c["frame_slot_st"] += 1
                    c["frame_st"] += 1
                elif cls == "frame_slot_ld":
                    c["frame_slot_ld"] += 1
                    c["frame_ld"] += 1
                elif cls == "frame_hdr_st":
                    c["frame_hdr_st"] += 1
                    c["frame_st"] += 1
                elif cls == "frame_hdr_ld":
                    c["frame_hdr_ld"] += 1
                    c["frame_ld"] += 1
                elif cls == "frame_st":
                    c["frame_st"] += 1
                elif cls == "frame_ld":
                    c["frame_ld"] += 1
                elif cls == "fp_arith":
                    c["fp_arith"] += 1
                    c["sse_total"] += 1
                elif cls == "fp_cmp":
                    c["fp_cmp"] += 1
                    c["sse_total"] += 1
                elif cls == "fp_move":
                    c["sse_total"] += 1
        return c

    hot_metrics = sum_cls(fin_hot)
    loop_blks = [b for b in fin_hot if b["loop_depth"] > 0]
    if not loop_blks and x86_source != "trace_jit":
        # Check backedge-bounded blocks for fallback blocks without native loop_depth
        be_indices = [i for i, b in enumerate(fin_hot) if any(x.get("backedge") for x in b["insns"])]
        if be_indices:
            # Mark blocks inside innermost backedge loop
            hdr_bids = {x.get("tgt_bid") for i in be_indices for x in fin_hot[i]["insns"] if x.get("backedge")}
            hdr_indices = [i for i, b in enumerate(fin_hot) if b["bid"] in hdr_bids]
            if hdr_indices:
                lo_l = min(hdr_indices)
                hi_l = max(be_indices)
                loop_blks = fin_hot[lo_l : hi_l + 1]
                for lb in loop_blks:
                    if lb["loop_depth"] == 0:
                        lb["loop_depth"] = 1
    loop_metrics = sum_cls(loop_blks) if loop_blks else None

    # Contiguous size cap ONLY if huge (NEVER splicing disjoint slices!)
    completeness = "full"
    omitted_hot_prefix = 0
    omitted_hot_suffix = 0
    MAX_EXPORT_HOT_INSNS = 2600
    MAX_EXPORT_COLD_INSNS = 900

    export_hot = fin_hot
    if hot_metrics["insns"] > MAX_EXPORT_HOT_INSNS:
        # Pick contiguous block window containing the deepest loop (or starting at 0)
        completeness = "contiguous_window"
        focus_indices = [i for i, b in enumerate(fin_hot) if b["loop_depth"] > 0]
        start_i = max(0, (focus_indices[0] - 8) if focus_indices else 0)
        kept = []
        total_i = 0
        end_i = start_i
        for i in range(start_i, len(fin_hot)):
            b = fin_hot[i]
            if total_i + len(b["insns"]) > MAX_EXPORT_HOT_INSNS and kept:
                break
            kept.append(b)
            total_i += len(b["insns"])
            end_i = i + 1
        omitted_hot_prefix = start_i
        omitted_hot_suffix = len(fin_hot) - end_i
        export_hot = kept

    export_cold = []
    cold_ins_kept = 0
    omitted_cold_blocks = 0
    for cb in fin_cold:
        if cold_ins_kept + len(cb["insns"]) > MAX_EXPORT_COLD_INSNS and export_cold:
            omitted_cold_blocks += 1
            continue
        export_cold.append(cb)
        cold_ins_kept += len(cb["insns"])
    if omitted_cold_blocks > 0 and completeness == "full":
        completeness = "full_hot_partial_cold"

    # Build Python source lines with genuine block-level counts (NO fabricated proportional x86 line mapping!)
    block_count_by_line: dict[int, int] = {}
    rop_count_by_line: dict[int, int] = {}
    for p in plans:
        if p.get("line") is not None:
            rop_count_by_line[p["line"]] = rop_count_by_line.get(p["line"], 0) + 1
    for b in export_hot:
        b_lines = b.get("lines") or ([b["line"]] if b.get("line") is not None else [])
        for ln in b_lines:
            block_count_by_line[ln] = block_count_by_line.get(ln, 0) + 1

    first_ln = int(raw_u.get("first_lineno") or 1)
    py_lines = [
        {
            "line": first_ln + i,
            "text": txt,
            "rop_count": rop_count_by_line.get(first_ln + i, 0),
            "block_count": block_count_by_line.get(first_ln + i, 0),
        }
        for i, txt in enumerate(raw_u.get("source_lines") or [])
    ]

    # Collect tag inventory across exported hot blocks for highlight-lens chips
    tag_counts: dict[str, dict[str, Any]] = {}
    for b in export_hot:
        for t in b["tags"]:
            entry = tag_counts.get(t["tag"])
            if entry is None:
                tag_counts[t["tag"]] = {"tag": t["tag"], "kind": t["kind"], "source": t["source"], "count": 1}
            else:
                entry["count"] += 1

    te_list = raw_u.get("trace_entries") or []
    linked_traces = sum(1 for t in te_list if t.get("linked") and t.get("has_trace"))
    blacklisted_traces = sum(1 for t in te_list if t.get("state") == 3)

    return {
        "unit_id": raw_u["unit_id"],
        "tier": tier,
        "x86_source": x86_source,
        "qualname": raw_u["qualname"],
        "name": raw_u["name"],
        "filename": raw_u["filename"],
        "first_lineno": first_ln,
        "selection_reason": raw_u.get("selection_reason") or "",
        "provenance": {
            "annotation_origin": annotation_origin,
            "source_mapping_quality": source_mapping_quality,
            "completeness": completeness,
            "omitted_hot_prefix_blocks": omitted_hot_prefix,
            "omitted_hot_suffix_blocks": omitted_hot_suffix,
            "omitted_cold_blocks": omitted_cold_blocks,
            "hot_truncated": bool(raw_u.get("hot_truncated")),
            "cold_truncated": bool(raw_u.get("cold_truncated")),
        },
        "summary": {
            "hot_bytes": hot_bytes_total,
            "cold_bytes": cold_bytes_total,
            "compiles": int(raw_u.get("compiles") or 0),
            "deopts": int(raw_u.get("deopts") or 0),
            "diverted": int(raw_u.get("diverted") or 0),
            "nwords": int(raw_u.get("nwords") or 0),
            "hot": hot_metrics,
            "loop": loop_metrics,
            "cold_blocks_total": len(fin_cold),
            "cold_insns_total": len(cold_insns),
            "traces_linked": linked_traces,
            "traces_blacklisted": blacklisted_traces,
            "native_stats": native_stats,
        },
        "trace_meta": trace_meta_out,
        "tag_inventory": sorted(tag_counts.values(), key=lambda x: (-x["count"], x["tag"])),
        "python": py_lines,
        "bytecode": raw_u.get("bytecode") or [],
        "rop": plans,
        "hot_blocks": export_hot,
        "cold_blocks": export_cold,
    }


def finalize_benchmark_profile(
    suite: str,
    name: str,
    raw_cap: dict[str, Any],
    commit: str,
    harness_cmd: str,
    digest_verified: bool | None = None,
    captured_digest: str | None = None,
    jit_dump_path: Path | None = None,
) -> dict[str, Any]:
    raw_units = raw_cap.get("raw_units") or []
    method_dumps, trace_dumps = parse_jit_dump_file(jit_dump_path, raw_units)
    units = []
    for ru in raw_units:
        uid = ru.get("unit_id", "")
        try:
            units.append(
                process_raw_unit(
                    ru,
                    method_dump=method_dumps.get(uid),
                    trace_dump=trace_dumps.get(uid),
                )
            )
        except Exception as exc:
            units.append({
                "unit_id": uid or "error",
                "tier": ru.get("tier", "unknown"),
                "qualname": ru.get("qualname", "unknown"),
                "error": f"Disassembly failed: {exc}",
            })

    valid_units = [u for u in units if "hot_blocks" in u]
    status = raw_cap.get("status", "failed")
    if status == "captured" and not valid_units:
        status = "partial"

    return {
        "schema_version": 4,
        "suite": suite,
        "name": name,
        "key": f"{suite}__{name}",
        "capture": {
            "status": status,
            "commit": commit,
            "captured_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "harness_command": harness_cmd,
            "discovered_compiled_count": raw_cap.get("discovered_compiled_count", 0),
            "runtime_compiled_codes": raw_cap.get("runtime_compiled_codes", 0),
            "digest_verified": digest_verified,
            "digest": captured_digest,
            "extra_meta": raw_cap.get("extra_meta") or {},
        },
        "telemetry": {
            "jit_stats": raw_cap.get("jit_stats") or {},
            "jit_stats_delta": raw_cap.get("jit_stats_delta") or {},
            "trace_summary": raw_cap.get("trace_summary") or {},
        },
        "compiled_functions": raw_cap.get("functions_table") or [],
        "units": valid_units,
    }


# ---------------------------------------------------------------------------
# Environment discovery & per-suite capture runners
# ---------------------------------------------------------------------------

def detect_commit(py_bin: Path) -> str:
    try:
        out = subprocess.check_output(
            [str(py_bin), "-c", "import sys; print(sys._git[2])"],
            text=True,
            timeout=10,
        ).strip()
        if out:
            return out
    except Exception:
        pass
    return "unknown"


def find_pyperf_venv_python(scratch: Path, target_commit: str) -> Path | None:
    venv_root = scratch / "pyperf-venvs" / "venv"
    if not venv_root.is_dir():
        return None
    candidates = sorted(venv_root.glob("cpython3.16-*/bin/python"), key=lambda p: p.stat().st_mtime, reverse=True)
    for cand in candidates:
        c = detect_commit(cand)
        if c == target_commit:
            return cand
    for cand in candidates:
        try:
            ok = subprocess.check_output(
                [str(cand), "-c", "import _testinternalcapi as ti; print(int(hasattr(ti,'jit_unit_annotations')))"],
                text=True,
                timeout=8,
            ).strip()
            if ok == "1":
                return cand
        except Exception:
            pass
    return None


def find_pyperf_benchmarks_dir() -> Path:
    out = subprocess.check_output(
        [
            "uv", "run", "--no-project", "--with", "pyperformance",
            "python3", "-c",
            "import pyperformance, pathlib; print(pathlib.Path(pyperformance.__file__).parent / 'data-files' / 'benchmarks')",
        ],
        text=True,
        stderr=subprocess.DEVNULL,
        timeout=20,
    ).strip()
    p = Path(out)
    if not (p / "MANIFEST").is_file():
        raise FileNotFoundError(f"pyperformance MANIFEST not found in {p}")
    return p


def load_pyperf_targets(bm_dir: Path) -> dict[str, tuple[Path, list[str]]]:
    """Parse pyperformance MANIFEST + pyproject.toml to get target -> (runscript, extra_opts)."""
    out_json = subprocess.check_output(
        [
            "uv", "run", "--no-project", "--with", "pyperformance",
            "python3", "-c",
            (
                "import json, pathlib, pyperformance._manifest as pm; "
                "d = pathlib.Path(pm.__file__).parent / 'data-files' / 'benchmarks'; "
                "m = pm.load_manifest(d / 'MANIFEST'); "
                "print(json.dumps({b.name: [str(b.runscript), list(b.extra_opts or ())] for b in m.benchmarks}))"
            ),
        ],
        text=True,
        stderr=subprocess.DEVNULL,
        timeout=20,
    )
    raw = json.loads(out_json)
    return {k: (Path(v[0]), list(v[1])) for k, v in raw.items()}


def build_inventory(
    scratch: Path,
    iter_tag: str,
    bm_dir: Path,
    pyperf_targets: dict[str, tuple[Path, list[str]]],
) -> list[dict[str, Any]]:
    tasks: list[dict[str, Any]] = []

    # 1. pyperformance (121 results from <iter>_pyperformance_tj95_bolt_on.json)
    pp_file = scratch / f"{iter_tag}_pyperformance_tj95_bolt_on.json"
    if not pp_file.exists():
        pp_file = scratch / "iter36_pyperformance_tj95_bolt_on.json"
    pp_raw = json.loads(pp_file.read_text(encoding="utf-8"))
    for b in pp_raw.get("benchmarks", []):
        name = b["metadata"]["name"]
        r0m = b["runs"][0].get("metadata", {}) if b.get("runs") else {}
        loops = int(r0m.get("loops") or b["metadata"].get("loops") or 1)
        if name in pyperf_targets:
            script, extra_args = pyperf_targets[name]
        elif name in PYPERF_RESULT_OVERRIDES:
            bdir_name, extra_args = PYPERF_RESULT_OVERRIDES[name]
            script = bm_dir / bdir_name / "run_benchmark.py"
        else:
            # Fallback heuristic
            script = bm_dir / f"bm_{name}" / "run_benchmark.py"
            extra_args = []
        tasks.append({
            "suite": "pyperformance",
            "name": name,
            "key": f"pyperformance__{name}",
            "script": str(script),
            "script_args": extra_args,
            "loops": loops,
        })

    # 2. apps16 (16 held-out apps)
    ho_run = DEFAULT_HO_DIR / "run.py"
    ho_benches: dict[str, tuple[str, list[str], str]] = {}
    if ho_run.is_file():
        ns: dict[str, Any] = {}
        src = ho_run.read_text(encoding="utf-8")
        # Extract BENCHES dict safely by AST or direct lookup
        ho_out = subprocess.check_output(
            [
                sys.executable, "-c",
                f"import importlib.util, json; spec=importlib.util.spec_from_file_location('horun', {str(ho_run)!r}); m=importlib.util.module_from_spec(spec); spec.loader.exec_module(m); print(json.dumps({{k: list(v) for k, v in m.BENCHES.items()}}))",
            ],
            text=True,
            timeout=10,
        )
        ho_benches = {k: (v[0], v[1], v[2]) for k, v in json.loads(ho_out).items()}

    a16_file = scratch / f"{iter_tag}_16_tj95_bolt_on.json"
    a16_names = sorted(json.loads(a16_file.read_text())["results"].keys()) if a16_file.exists() else list(APPS16_DEFAULT)
    for name in a16_names:
        bdir_name, argv, res_name = ho_benches.get(name, (f"bm_{name}", [], name))
        tasks.append({
            "suite": "apps16",
            "name": name,
            "key": f"apps16__{name}",
            "script": str(bm_dir / bdir_name / "run_benchmark.py"),
            "script_args": argv,
            "expected_result": res_name,
        })

    # 3. real8 (8 containerized apps)
    r8_file = scratch / f"{iter_tag}_fair_bolt_real8.json"
    r8_digests: dict[str, str] = {}
    if r8_file.exists():
        for item in json.loads(r8_file.read_text()).get("summary", []):
            r8_digests[item["benchmark"]] = item.get("digest", "")
    for name in REAL8_BENCHMARKS:
        tasks.append({
            "suite": "real8",
            "name": name,
            "key": f"real8__{name}",
            "expected_digest": r8_digests.get(name, ""),
        })

    # 4. showcase (5 containerized kernels)
    sc_file = scratch / f"{iter_tag}_jit_showcase.json"
    sc_digests: dict[str, str] = {}
    if sc_file.exists():
        for item in json.loads(sc_file.read_text()).get("summary", []):
            sc_digests[item["benchmark"]] = item.get("digest", "")
    for name in SHOWCASE_KERNELS:
        tasks.append({
            "suite": "showcase",
            "name": name,
            "key": f"showcase__{name}",
            "expected_digest": sc_digests.get(name, ""),
        })

    return tasks


def run_one_task(
    task: dict[str, Any],
    *,
    collector_dir: Path,
    pyperf_python: Path,
    pyjit_bin: Path,
    pyjit_prefix: Path,
    wheelhouse: Path,
    commit: str,
    timeout_host: int,
    timeout_docker: int,
) -> tuple[str, dict[str, Any], float]:
    t0 = time.monotonic()
    suite = task["suite"]
    name = task["name"]
    key = task["key"]

    with tempfile.TemporaryDirectory(prefix=f"pyjit-cap-{suite}-{name}-") as tmpd:
        out_raw = Path(tmpd) / "raw_cap.json"
        err_dump = Path(tmpd) / "jit_dump.err"
        harness_cmd = ""
        captured_digest: str | None = None
        digest_verified: bool | None = None

        def _tail_err() -> str:
            try:
                data = err_dump.read_bytes()
                return data[-600:].decode("utf-8", errors="replace")
            except Exception:
                return ""

        try:
            if suite == "pyperformance":
                script = task["script"]
                script_args = task["script_args"]
                harness_cmd = f"PYTHON_JIT=on PYTHON_TRACE=on PYTHON_JIT_ANNOTATE=1 {pyperf_python.name} {Path(script).parent.name}/run_benchmark.py {' '.join(script_args)}".strip()
                env = dict(os.environ)
                for k in list(env):
                    if k.startswith("PYTHON"):
                        del env[k]
                env["PYTHONHASHSEED"] = "0"
                env["PYTHON_JIT"] = "on"
                env["PYTHON_TRACE"] = "on"
                env["PYTHON_JIT_ANNOTATE"] = "1"
                env["PYTHON_TRACE_DUMP"] = "full"
                env["PYTHON_METHOD_DUMP"] = "all"
                env["PYTHONPATH"] = str(collector_dir)
                cmd = [
                    str(pyperf_python),
                    str(collector_dir / "pyjit_bench_driver.py"),
                    "--mode", "pyperformance",
                    "--result-name", name,
                    "--script", script,
                    "--script-args-json", json.dumps(script_args),
                    "--loops", str(task.get("loops", 1)),
                    "--out", str(out_raw),
                    "--collector-dir", str(collector_dir),
                ]
                with open(err_dump, "wb") as err_f:
                    proc = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=err_f, text=True, timeout=timeout_host, stdin=subprocess.DEVNULL)
                if proc.returncode != 0 or not out_raw.exists():
                    raise RuntimeError(f"rc={proc.returncode} stderr={_tail_err()}")

            elif suite == "apps16":
                script = task["script"]
                script_args = task["script_args"]
                ho_site = DEFAULT_HO_DIR / "site"
                harness_cmd = f"PYTHON_JIT=on PYTHON_TRACE=on PYTHON_JIT_ANNOTATE=1 python -S ho/run.py --only {name}"
                env = dict(os.environ)
                for k in list(env):
                    if k.startswith("PYTHON"):
                        del env[k]
                env["PYTHONHASHSEED"] = "0"
                env["PYTHON_JIT"] = "on"
                env["PYTHON_TRACE"] = "on"
                env["PYTHON_JIT_ANNOTATE"] = "1"
                env["PYTHON_TRACE_DUMP"] = "full"
                env["PYTHON_METHOD_DUMP"] = "all"
                env["PYTHONPATH"] = os.pathsep.join([str(collector_dir), str(ho_site)])
                cmd = [
                    str(pyjit_bin), "-S",
                    str(collector_dir / "pyjit_bench_driver.py"),
                    "--mode", "apps16",
                    "--result-name", name,
                    "--expected-result", task["expected_result"],
                    "--script", script,
                    "--script-args-json", json.dumps(script_args),
                    "--out", str(out_raw),
                    "--collector-dir", str(collector_dir),
                ]
                with open(err_dump, "wb") as err_f:
                    proc = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=err_f, text=True, timeout=timeout_host, stdin=subprocess.DEVNULL)
                if proc.returncode != 0 or not out_raw.exists():
                    raise RuntimeError(f"rc={proc.returncode} stderr={_tail_err()}")

            elif suite == "real8":
                uid, gid = os.getuid(), os.getgid()
                image = f"pyjit-bench-{name}:latest"
                harness_cmd = f"docker run --rm {image} /bench/bench.py --warmup 1 --iters 2"
                cmd = [
                    "docker", "run", "--rm",
                    "--user", f"{uid}:{gid}",
                    "--cap-drop=ALL",
                    "--security-opt=no-new-privileges:true",
                    "-v", f"{pyjit_prefix}:{pyjit_prefix}:ro",
                    "-v", f"{wheelhouse}:/wheelhouse:ro",
                    "-v", f"{collector_dir}:/collector:ro",
                    "-v", f"{tmpd}:/capture_out:rw",
                    "-e", "PYTHONHASHSEED=0",
                    "-e", "PYTHON_JIT=on",
                    "-e", "PYTHON_TRACE=on",
                    "-e", "PYTHON_JIT_ANNOTATE=1",
                    "-e", "PYTHON_TRACE_DUMP=full",
                    "-e", "PYTHON_METHOD_DUMP=all",
                    "-e", "PYTHONPATH=/collector",
                    "-e", "PYJIT_CAPTURE_OUT=/capture_out/raw_cap.json",
                    "-e", f"PYJIT_CAPTURE_BENCH={name}",
                    "-e", "PYJIT_CAPTURE_SUITE=real8",
                ]
                for k, v in SINGLE_THREAD_ENV.items():
                    cmd.extend(["-e", f"{k}={v}"])
                cmd.extend([
                    "--entrypoint", "/opt/pyjit-venv/bin/python",
                    image,
                    "/bench/bench.py", "--warmup", "1", "--iters", "2",
                ])
                with open(err_dump, "wb") as err_f:
                    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=err_f, text=True, timeout=timeout_docker, stdin=subprocess.DEVNULL)
                if proc.returncode != 0 or not out_raw.exists():
                    raise RuntimeError(f"rc={proc.returncode} stderr={_tail_err()}")
                lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
                if lines:
                    try:
                        rec = json.loads(lines[-1])
                        captured_digest = rec.get("digest")
                        exp = task.get("expected_digest")
                        if captured_digest and exp:
                            digest_verified = (captured_digest == exp)
                    except Exception:
                        pass

            elif suite == "showcase":
                uid, gid = os.getuid(), os.getgid()
                image = "pyjit-bench-ml_tabular_workflow:latest"
                harness_cmd = f"docker run --rm {image} /showcase/bench_showcase.py --kernel {name} --warmup 1 --iters 1"
                cmd = [
                    "docker", "run", "--rm",
                    "--user", f"{uid}:{gid}",
                    "--cap-drop=ALL",
                    "--security-opt=no-new-privileges:true",
                    "-v", f"{pyjit_prefix}:{pyjit_prefix}:ro",
                    "-v", f"{SHOWCASE_DIR}:/showcase:ro",
                    "-v", f"{collector_dir}:/collector:ro",
                    "-v", f"{tmpd}:/capture_out:rw",
                    "-e", "PYTHONHASHSEED=0",
                    "-e", "PYTHON_JIT=on",
                    "-e", "PYTHON_TRACE=on",
                    "-e", "PYTHON_JIT_ANNOTATE=1",
                    "-e", "PYTHON_TRACE_DUMP=full",
                    "-e", "PYTHON_METHOD_DUMP=all",
                    "-e", "PYTHONPATH=/collector",
                    "-e", "PYJIT_CAPTURE_OUT=/capture_out/raw_cap.json",
                    "-e", f"PYJIT_CAPTURE_BENCH={name}",
                    "-e", "PYJIT_CAPTURE_SUITE=showcase",
                ]
                for k, v in SINGLE_THREAD_ENV.items():
                    cmd.extend(["-e", f"{k}={v}"])
                cmd.extend([
                    "--entrypoint", "/opt/pyjit-venv/bin/python",
                    image,
                    "/showcase/bench_showcase.py", "--kernel", name, "--warmup", "1", "--iters", "1",
                ])
                with open(err_dump, "wb") as err_f:
                    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=err_f, text=True, timeout=timeout_docker, stdin=subprocess.DEVNULL)
                if proc.returncode != 0 or not out_raw.exists():
                    raise RuntimeError(f"rc={proc.returncode} stderr={_tail_err()}")
                lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
                if lines:
                    try:
                        rec = json.loads(lines[-1])
                        captured_digest = rec.get("digest")
                        exp = task.get("expected_digest")
                        if captured_digest and exp:
                            digest_verified = (captured_digest == exp)
                    except Exception:
                        pass

            raw_cap = json.loads(out_raw.read_text(encoding="utf-8"))
            profile = finalize_benchmark_profile(
                suite=suite,
                name=name,
                raw_cap=raw_cap,
                commit=commit,
                harness_cmd=harness_cmd,
                digest_verified=digest_verified,
                captured_digest=captured_digest,
                jit_dump_path=err_dump,
            )
        except Exception as exc:
            profile = {
                "schema_version": 4,
                "suite": suite,
                "name": name,
                "key": key,
                "capture": {
                    "status": "failed",
                    "commit": commit,
                    "captured_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
                    "harness_command": harness_cmd,
                    "error": str(exc)[:1000],
                },
                "telemetry": {"jit_stats": {}, "jit_stats_delta": {}, "trace_summary": {}},
                "compiled_functions": [],
                "units": [],
            }

    return key, profile, time.monotonic() - t0


def build_asm_index(asm_dir: Path, iter_tag: str, commit: str) -> dict[str, Any]:
    entries: dict[str, Any] = {}
    counts: dict[str, int] = {}
    by_suite: dict[str, dict[str, int]] = {}

    for p in sorted(asm_dir.glob("*__*.json")):
        try:
            doc = json.loads(p.read_text(encoding="utf-8"))
        except Exception:
            continue
        key = doc["key"]
        suite = doc["suite"]
        name = doc["name"]
        status = doc.get("capture", {}).get("status", "failed")
        counts[status] = counts.get(status, 0) + 1
        by_suite.setdefault(suite, {})
        by_suite[suite][status] = by_suite[suite].get(status, 0) + 1

        units = doc.get("units") or []
        top_u = units[0] if units else None
        jst = (doc.get("telemetry") or {}).get("jit_stats") or {}
        tst = (doc.get("telemetry") or {}).get("trace_summary") or {}

        entries[key] = {
            "key": key,
            "suite": suite,
            "name": name,
            "status": status,
            "url": f"/data/asm/{key}.json",
            "size_bytes": p.stat().st_size,
            "unit_count": len(units),
            "tiers": sorted({u.get("tier", "") for u in units if u.get("tier")}),
            "top_func": top_u.get("qualname") if top_u else None,
            "top_tier": top_u.get("tier") if top_u else None,
            "top_hot_bytes": top_u.get("summary", {}).get("hot_bytes") if top_u else 0,
            "top_cold_bytes": top_u.get("summary", {}).get("cold_bytes") if top_u else 0,
            "top_loop_insns": (top_u.get("summary", {}).get("loop") or {}).get("insns") if top_u else None,
            "top_hot_insns": (top_u.get("summary", {}).get("hot") or {}).get("insns") if top_u else 0,
            "top_guards": (top_u.get("summary", {}).get("hot") or {}).get("guards") if top_u else 0,
            "top_rc_ops": ((top_u.get("summary", {}).get("hot") or {}).get("rc_inc", 0) + (top_u.get("summary", {}).get("hot") or {}).get("rc_dec", 0)) if top_u else 0,
            "top_counter_ops": (top_u.get("summary", {}).get("hot") or {}).get("counter_ops", 0) if top_u else 0,
            "top_frame_st": (top_u.get("summary", {}).get("hot") or {}).get("frame_st") if top_u else 0,
            "top_frame_slot_st": (top_u.get("summary", {}).get("hot") or {}).get("frame_slot_st", 0) if top_u else 0,
            "top_frame_hdr_st": (top_u.get("summary", {}).get("hot") or {}).get("frame_hdr_st", 0) if top_u else 0,
            "compiles": int(jst.get("compiles") or 0),
            "codes": int(jst.get("codes") or 0),
            "total_hot_bytes": int(jst.get("hot_bytes") or 0),
            "total_cold_bytes": int(jst.get("cold_bytes") or 0),
            "traces": int(tst.get("roots_compiled") or 0),
            "trace_compile_ms": round(float(tst.get("compile_ms") or 0.0), 3),
        }

    return {
        "schema_version": 2,
        "iter_tag": iter_tag,
        "commit": commit,
        "generated_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "total": len(entries),
        "status_counts": counts,
        "by_suite": by_suite,
        "entries": entries,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Capture JIT telemetry, native annotations & x86-64 across all 150 benchmarks")
    parser.add_argument("--iter", dest="iter_tag", default="iter36")
    parser.add_argument("--data-dir", type=Path, default=DEFAULT_SCRATCH)
    parser.add_argument("--python", type=Path, default=DEFAULT_PYJIT_BIN)
    parser.add_argument("--pyperf-venv-python", type=Path, default=None)
    parser.add_argument("--pyjit-prefix", type=Path, default=DEFAULT_PYJIT_PREFIX)
    parser.add_argument("--wheelhouse", type=Path, default=DEFAULT_WHEELHOUSE)
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_CAPTURE_CACHE)
    parser.add_argument("--suites", nargs="*", choices=("pyperformance", "apps16", "real8", "showcase"), default=None)
    parser.add_argument("--only", nargs="*", default=None, help="Filter by <suite>__<name> or <name>")
    parser.add_argument("--host-jobs", type=int, default=4)
    parser.add_argument("--docker-jobs", type=int, default=2)
    parser.add_argument("--timeout-host", type=int, default=35)
    parser.add_argument("--timeout-docker", type=int, default=90)
    parser.add_argument("--force", action="store_true", help="Re-capture even if cached JSON exists")
    args = parser.parse_args()

    commit = detect_commit(args.python)
    pyperf_py = args.pyperf_venv_python or find_pyperf_venv_python(args.data_dir, commit) or args.python
    bm_dir = find_pyperf_benchmarks_dir()
    pyperf_targets = load_pyperf_targets(bm_dir)

    print(f"[capture] iter={args.iter_tag} commit={commit}", flush=True)
    print(f"[capture] pyjit_bin={args.python}", flush=True)
    print(f"[capture] pyperf_venv_python={pyperf_py}", flush=True)
    print(f"[capture] pyperf_benchmarks={bm_dir}", flush=True)

    tasks = build_inventory(args.data_dir, args.iter_tag, bm_dir, pyperf_targets)
    if args.suites:
        suite_set = set(args.suites)
        tasks = [t for t in tasks if t["suite"] in suite_set]
    if args.only:
        only_set = set(args.only)
        tasks = [t for t in tasks if t["key"] in only_set or t["name"] in only_set]

    asm_dir = args.out_dir / "asm"
    asm_dir.mkdir(parents=True, exist_ok=True)

    if not args.force:
        todo = []
        skipped = 0
        for t in tasks:
            dest = asm_dir / f"{t['key']}.json"
            if dest.exists():
                try:
                    existing = json.loads(dest.read_text(encoding="utf-8"))
                    if existing.get("schema_version", 0) >= 4 and existing.get("capture", {}).get("commit") == commit and existing.get("capture", {}).get("status") in ("captured", "no_compiled_units"):
                        skipped += 1
                        continue
                except Exception:
                    pass
            todo.append(t)
        if skipped:
            print(f"[capture] reusing {skipped} cached captures matching commit {commit}; running {len(todo)} tasks", flush=True)
        tasks = todo

    host_tasks = [t for t in tasks if t["suite"] in ("pyperformance", "apps16")]
    docker_tasks = [t for t in tasks if t["suite"] in ("real8", "showcase")]

    t_all = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="pyjit-collector-mod-") as cdir_str:
        cdir = Path(cdir_str)
        (cdir / "pyjit_collector.py").write_text(COLLECTOR_HOOK_SOURCE, encoding="utf-8")
        (cdir / "sitecustomize.py").write_text(SITECUSTOMIZE_SOURCE, encoding="utf-8")
        (cdir / "pyjit_bench_driver.py").write_text(BENCH_DRIVER_SOURCE, encoding="utf-8")
        # Ensure readable inside non-root Docker containers
        os.chmod(cdir, 0o755)
        for f in cdir.iterdir():
            os.chmod(f, 0o644)

        def _handle_result(key: str, profile: dict[str, Any], dt_s: float) -> None:
            dest = asm_dir / f"{key}.json"
            dest.write_text(json.dumps(profile, separators=(",", ":")), encoding="utf-8")
            st = profile["capture"]["status"]
            nu = len(profile.get("units") or [])
            top_fn = profile["units"][0]["qualname"] if nu else "-"
            comp = (profile.get("telemetry", {}).get("jit_stats") or {}).get("compiles", 0)
            sz_kb = dest.stat().st_size / 1024
            err = f" ERR={profile['capture'].get('error', '')[:80]}" if st == "failed" else ""
            print(f"  [{st:17s}] {key:42s} units={nu} comp={comp:4d} {sz_kb:6.1f}KiB {dt_s:4.1f}s top={top_fn}{err}", flush=True)

        if host_tasks:
            print(f"\n[capture] Running {len(host_tasks)} host tasks (jobs={args.host_jobs})...", flush=True)
            with concurrent.futures.ThreadPoolExecutor(max_workers=args.host_jobs) as ex:
                futs = [
                    ex.submit(
                        run_one_task, t,
                        collector_dir=cdir,
                        pyperf_python=pyperf_py,
                        pyjit_bin=args.python,
                        pyjit_prefix=args.pyjit_prefix,
                        wheelhouse=args.wheelhouse,
                        commit=commit,
                        timeout_host=args.timeout_host,
                        timeout_docker=args.timeout_docker,
                    )
                    for t in host_tasks
                ]
                for fut in concurrent.futures.as_completed(futs):
                    _handle_result(*fut.result())

        if docker_tasks:
            print(f"\n[capture] Running {len(docker_tasks)} container tasks (jobs={args.docker_jobs})...", flush=True)
            with concurrent.futures.ThreadPoolExecutor(max_workers=args.docker_jobs) as ex:
                futs = [
                    ex.submit(
                        run_one_task, t,
                        collector_dir=cdir,
                        pyperf_python=pyperf_py,
                        pyjit_bin=args.python,
                        pyjit_prefix=args.pyjit_prefix,
                        wheelhouse=args.wheelhouse,
                        commit=commit,
                        timeout_host=args.timeout_host,
                        timeout_docker=args.timeout_docker,
                    )
                    for t in docker_tasks
                ]
                for fut in concurrent.futures.as_completed(futs):
                    _handle_result(*fut.result())

    index = build_asm_index(asm_dir, args.iter_tag, commit)
    index_path = args.out_dir / "asm_index.json"
    index_path.write_text(json.dumps(index, separators=(",", ":")), encoding="utf-8")

    elapsed = time.monotonic() - t_all
    print(f"\n[capture] DONE in {elapsed:.1f}s! Index: {index_path} ({index_path.stat().st_size / 1024:.1f} KiB)", flush=True)
    print(f"[capture] Status counts: {index['status_counts']}", flush=True)
    print(f"[capture] By suite: {index['by_suite']}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
