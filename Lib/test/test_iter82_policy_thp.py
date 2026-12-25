"""Tests for Iter 82 Track 82B:
1. Linux 2 MiB THP backing for JIT hot chunks (core/memory.c, core/platform/linux.c):
   - Small allocations (< THP_MIN_PAGES) stay on 4 KiB pages (no 2 MiB RSS waste).
   - Crossing THP_MIN_PAGES immediately re-backs hot Chunk 0 as a 2 MiB THP
     (AnonHugePages >= 2048 kB in /proc/self/smaps without waiting for khugepaged)
     while preserving exact placed code bytes and strict W^X.
   - Subsequent fresh hot chunks pre-advise MADV_HUGEPAGE before first write.
2. Small-helper warmup cap & Band-1/2 effort/promotion balance (core/policy.c):
   - Small helpers (<= 48 words) with call sites / generic fallbacks are no longer
     starved to 16,384-32,768 warmup under Band 1/2 pressure.
   - Hot active-loop kernels downgraded to effort=compact during a compile burst
     promote cleanly once the burst settles.
3. MJ_VITER_ENUM viability & Band-1/2 trace-counter hygiene (method/plan.c, codegen.c):
   - Non-numeric OOP enumerate() loops retain Method-JIT MJ_VITER_ENUM under
     PYTHON_TRACE=on while compact numeric enumerate() loops remain trace-eligible.
   - Non-numeric loops under Band 1/2 preserve exact parity across off/on/always.
"""

import ast
import os
import platform
import re
import struct
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")

IS_AARCH64 = platform.machine().lower() in ("aarch64", "arm64")


def _returns_code(n, pad_to=0):
    if IS_AARCH64:
        u = n & 0xFFFFFFFF
        insns = [
            0xD2800000 | ((u & 0xFFFF) << 5),
            0xF2A00000 | (((u >> 16) & 0xFFFF) << 5),
            0xD65F03C0,
        ]
        code = struct.pack(f"<{len(insns)}I", *insns)
        if len(code) < pad_to:
            pad_insns = (pad_to - len(code)) // 4
            code += struct.pack("<I", 0xD503201F) * pad_insns
            code += b"\x00" * (pad_to - len(code))
        return code
    code = b"\x48\xc7\xc0" + struct.pack("<i", n) + b"\xc3"
    if len(code) < pad_to:
        code += b"\x90" * (pad_to - len(code))
    return code


def _thp_sysfs_allows_madvise():
    path = "/sys/kernel/mm/transparent_hugepage/enabled"
    if not os.path.exists(path):
        return False
    try:
        text = open(path).read()
    except OSError:
        return False
    return "[always]" in text or "[madvise]" in text


def _jit_smaps_summary():
    info = _testinternalcapi.jit_memory_info()
    lo = info["reservation"]
    hi = lo + info["reservation_size"]
    vmas = []
    with open("/proc/self/smaps") as f:
        lines = f.readlines()
    for i, line in enumerate(lines):
        m = re.match(r"([0-9a-f]+)-([0-9a-f]+) (\S+)", line)
        if not m:
            continue
        start = int(m[1], 16)
        if lo <= start < hi and m[3][0] != "-":
            sz = rss = ahp = 0
            for detail in lines[i + 1 : i + 25]:
                if detail.startswith("Size:"):
                    sz = int(detail.split()[1])
                elif detail.startswith("Rss:"):
                    rss = int(detail.split()[1])
                elif detail.startswith("AnonHugePages:"):
                    ahp = int(detail.split()[1])
                elif re.match(r"[0-9a-f]+-[0-9a-f]+ ", detail):
                    break
            vmas.append((start, m[3], sz, rss, ahp))
    return vmas


def _run_py(src, *, jit="on", trace="on", extra_args=(), extra_env=None, timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_ANNOTATE", None)
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter82LinuxHotChunkThp(unittest.TestCase):

    @unittest.skipUnless(
        os.path.exists("/proc/self/smaps"),
        "requires Linux /proc/self/smaps",
    )
    def test_hot_chunk_thp_threshold_and_wx_safety(self):
        # Run in an isolated jit=off subprocess so only our explicit placements
        # touch the JIT hot memory reservation.
        src = """
        import os, platform, re, struct
        import _testinternalcapi as t

        IS_A64 = platform.machine().lower() in ("aarch64", "arm64")

        def make_ret(n, pad_to):
            if IS_A64:
                u = n & 0xFFFFFFFF
                code = struct.pack(
                    "<3I",
                    0xD2800000 | ((u & 0xFFFF) << 5),
                    0xF2A00000 | (((u >> 16) & 0xFFFF) << 5),
                    0xD65F03C0,
                )
                pad_n = (pad_to - len(code)) // 4
                return code + struct.pack("<I", 0xD503201F) * pad_n + b"\\x00" * (pad_to - len(code) - 4 * pad_n)
            code = b"\\x48\\xc7\\xc0" + struct.pack("<i", n) + b"\\xc3"
            return code + b"\\x90" * (pad_to - len(code))

        def smaps_jit():
            info = t.jit_memory_info()
            lo, hi = info["reservation"], info["reservation"] + info["reservation_size"]
            total_ahp = 0
            has_wx = False
            with open("/proc/self/smaps") as f:
                lines = f.readlines()
            for i, line in enumerate(lines):
                m = re.match(r"([0-9a-f]+)-([0-9a-f]+) (\\S+)", line)
                if not m:
                    continue
                a = int(m[1], 16)
                if lo <= a < hi and m[3][0] != "-":
                    if "w" in m[3] and "x" in m[3]:
                        has_wx = True
                    for d in lines[i + 1 : i + 25]:
                        if d.startswith("AnonHugePages:"):
                            total_ahp += int(d.split()[1])
                            break
            return total_ahp, has_wx

        ps = t.jit_memory_info()["page_size"]
        placed = []
        try:
            # 1. Small workload (4 pages < THP_MIN_PAGES=64): zero 2 MiB THP bloat.
            for i in range(4):
                placed.append(t.jit_memory_place(make_ret(i + 10, ps)))
            small_ahp, small_wx = smaps_jit()

            # 2. Grow past THP_MIN_PAGES (64 hot pages = 256 KiB): Chunk 0
            # immediately re-backs as a 2 MiB THP while preserving all placed code.
            for i in range(4, 68):
                placed.append(t.jit_memory_place(make_ret(i + 10, ps)))
            chunk0_ahp, chunk0_wx = smaps_jit()
            calls_ok = all(
                t.jit_memory_call(addr) == i + 10
                for i, (addr, _) in enumerate(placed)
            )
        finally:
            for addr, sz in placed:
                t.jit_memory_free(addr, sz)
        print(repr((small_ahp, small_wx, chunk0_ahp, chunk0_wx, calls_ok)))
        """
        p = _run_py(src, jit="off", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        small_ahp, small_wx, chunk0_ahp, chunk0_wx, calls_ok = ast.literal_eval(
            p.stdout.strip()
        )
        self.assertFalse(small_wx)
        self.assertFalse(chunk0_wx)
        self.assertTrue(calls_ok, "placed functions must remain intact after THP promotion")
        self.assertEqual(small_ahp, 0, "tiny workloads must not waste 2 MiB THP RSS")
        if _thp_sysfs_allows_madvise():
            self.assertGreaterEqual(
                chunk0_ahp,
                2048,
                f"expected immediate 2 MiB AnonHugePages on Chunk 0, got {chunk0_ahp} kB",
            )


@cpython_only
class TestIter82PolicyWarmupAndPromotion(unittest.TestCase):

    def test_small_helper_with_calls_not_starved_under_storm(self):
        # A small (<= 48 words) helper with multiple call sites / polymorphic
        # fallback must compile promptly (within <= 4500 calls) even during a
        # Band 1/2 compile storm, instead of inflating to 16,384-32,768.
        src = """
        import _testinternalcapi as t

        def make_filler(idx):
            lines = [f"def filler_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"filler_{idx}"]

        def leaf_a(x):
            return x + 1

        def leaf_b(x):
            return x * 2

        def small_callee(x, fn1, fn2):
            return fn1(x) + fn2(x)

        d = {"k": 3}
        for idx in range(45):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break
        sb = t.jit_stats()["spend_band"]

        acc = 0
        compiled_at = -1
        for i in range(5000):
            acc += small_callee(i & 15, leaf_a, leaf_b)
            if compiled_at < 0 and t.jit_unit(small_callee.__code__) is not None:
                compiled_at = i + 1
                break
        u = t.jit_unit(small_callee.__code__)
        print(repr((acc, sb, compiled_at, u["nwords"] if u else -1)))
        """
        p = _run_py(src, jit="on", trace="off")
        self.assertEqual(p.returncode, 0, p.stderr)
        _, sb, compiled_at, nwords = ast.literal_eval(p.stdout.strip())
        self.assertGreaterEqual(sb, 1)
        self.assertGreater(compiled_at, 0, "small helper must not be starved in Band 1/2")
        self.assertLessEqual(compiled_at, 4500)
        self.assertLessEqual(nwords, 48)

    def test_hot_compact_active_loop_promotes_after_burst_settles(self):
        # A large active-loop kernel compiled at effort=compact during a burst
        # must promote cleanly once compilation settles and preserve exact parity.
        src = """
        import _testinternalcapi as t

        def make_filler(idx):
            lines = [f"def filler_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"filler_{idx}"]

        # Build a ~340-word active-loop kernel that hits giant COMPACT-first
        # stratification on initial compile under a storm, then settles.
        lines = ["def hot_loop_kernel(n, k):"]
        lines.append("    acc = 0")
        lines.append("    for i in range(n):")
        lines.append("        x = (i + k) & 31")
        for b in range(28):
            lines.append(f"        if x == {b}:")
            lines.append(f"            acc += i + {b + 1}")
        lines.append("    return acc")
        ns = {}
        exec("\\n".join(lines), ns)
        hot_loop_kernel = ns["hot_loop_kernel"]

        d = {"k": 2}
        for idx in range(45):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break

        res = 0
        for _ in range(40):
            res += hot_loop_kernel(64, 3)
        u1 = t.jit_unit(hot_loop_kernel.__code__)
        eff1 = u1["effort"] if u1 else None

        # Run hot entries with no other functions compiling -> should promote
        # above compact once countdown fires.
        for _ in range(9000):
            res += hot_loop_kernel(2, 3)
        u2 = t.jit_unit(hot_loop_kernel.__code__)
        eff2 = u2["effort"] if u2 else None
        print(repr((res, eff1, eff2, u2["compiles"] if u2 else 0)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, eff1, eff2, compiles = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertIn(eff1, ("compact", "normal", "full"))
        self.assertIn(eff2, ("normal", "full"))
        self.assertLessEqual(compiles, 3)


@cpython_only
class TestIter82ViterEnumAndTraceCounterHygiene(unittest.TestCase):

    def test_non_numeric_oop_enumerate_keeps_mj_viter_enum_under_trace_on(self):
        # An OOP enumerate() loop with no numeric/indexing payoff must keep
        # Method-JIT MJ_VITER_ENUM under PYTHON_TRACE=on while a compact
        # numeric enumerate() loop remains eligible for Trace-JIT.
        src = """
        import _testinternalcapi as t

        class Item:
            __slots__ = ("flag", "name")
            def __init__(self, flag, name):
                self.flag = flag
                self.name = name

        def oop_enum_scan(items, out):
            for idx, it in enumerate(items):
                if it.flag:
                    out.append(it.name)
            return len(out)

        def numeric_enum_dot(xs, ys):
            acc = 0.0
            for idx, x in enumerate(xs):
                acc += x * ys[idx]
            return acc

        items = [Item((i & 1) == 0, "a") for i in range(40)]
        r1 = 0
        for _ in range(80):
            r1 += oop_enum_scan(items, [])

        xs = [float(i) * 0.5 for i in range(120)]
        ys = [float(i) * 0.25 for i in range(120)]
        r2 = 0.0
        for _ in range(40):
            r2 = round(numeric_enum_dot(xs, ys), 4)

        oop_entries = t.trace_entries(oop_enum_scan.__code__)
        num_entries = t.trace_entries(numeric_enum_dot.__code__)
        num_traced = any(e[5] for e in num_entries)
        print(repr(((r1, r2), len(oop_entries), num_traced)))
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="on")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, oop_nentries, num_traced = ast.literal_eval(p_on.stdout.strip())
        self.assertEqual(got, want)
        self.assertEqual(
            oop_nentries,
            0,
            "non-numeric OOP enumerate() loop should stay on MJ_VITER_ENUM with 0 trace sites",
        )
        self.assertTrue(
            num_traced,
            "compact numeric enumerate() loop must still compile a Trace-JIT root",
        )

        p_always = _run_py(src, jit="always", trace="off")
        self.assertEqual(p_always.returncode, 0, p_always.stderr)
        self.assertEqual(ast.literal_eval(p_always.stdout.strip())[0], want)

    def test_band_storm_non_numeric_while_loop_parity(self):
        # Non-numeric while loops compiled during Band 1/2 skip hot
        # _PyTraceSlot entry-counter emission under PYTHON_TRACE=on and must
        # match interpreter results identically across off/on/always.
        src = """
        def make_filler(idx):
            lines = [f"def filler_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"filler_{idx}"]

        def scan_tokens(tokens, stop_set):
            idx = 0
            n = len(tokens)
            kept = []
            while idx < n:
                tok = tokens[idx]
                if tok not in stop_set:
                    kept.append(tok)
                idx += 1
            return len(kept)

        d = {"k": 1}
        for idx in range(30):
            make_filler(idx)(1100, d)

        tokens = [f"t{i & 7}" for i in range(60)]
        stop = {"t1", "t3", "t5"}
        total = 0
        for _ in range(120):
            total += scan_tokens(tokens, stop)
        print(total)
        """
        p_off = _run_py(src, jit="off", trace="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = p_off.stdout.strip()
        for jit, trace in (("on", "on"), ("on", "off"), ("always", "off"), ("on", "always")):
            with self.subTest(jit=jit, trace=trace):
                p = _run_py(src, jit=jit, trace=trace)
                self.assertEqual(p.returncode, 0, p.stderr)
                self.assertEqual(p.stdout.strip(), want)


if __name__ == "__main__":
    unittest.main()
