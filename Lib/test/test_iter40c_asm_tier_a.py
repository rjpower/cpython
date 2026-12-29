"""Behavioral and codegen regression tests for x86-64/Trace Tier-A codegen,
trace register pinning, fb.Tick stripping, and linked-exit profitability.
"""

import ctypes
import gc
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


class _Box:
    __slots__ = ("val", "limit", "flag")

    def __init__(self, val, limit=100, flag=0):
        self.val = val
        self.limit = limit
        self.flag = flag


class ConstantLeftCompareAndFoldingTests(unittest.TestCase):
    def test_constant_left_signed_boundaries(self):
        INT64_MIN = -(1 << 63)
        INT64_MAX = (1 << 63) - 1
        INT32_MIN = -(1 << 31)
        INT32_MAX = (1 << 31) - 1

        def cmp_all(x):
            # Constants deliberately on the LHS to exercise operand canonicalization
            # and condition-code reversal across signed and equality comparisons.
            r = 0
            if 0 < x:
                r += 1
            if 0 <= x:
                r += 2
            if 0 > x:
                r += 4
            if 0 >= x:
                r += 8
            if 0 == x:
                r += 16
            if 0 != x:
                r += 32
            if -1 < x:
                r += 64
            if 42 <= x:
                r += 128
            if -42 > x:
                r += 256
            if 100 >= x:
                r += 512
            return r

        samples = [
            INT64_MIN,
            -(1 << 62),
            INT32_MIN - 1,
            INT32_MIN,
            -43,
            -42,
            -41,
            -2,
            -1,
            0,
            1,
            41,
            42,
            43,
            99,
            100,
            101,
            INT32_MAX,
            INT32_MAX + 1,
            (1 << 62),
            INT64_MAX,
        ]

        def expected(x):
            return (
                (1 if 0 < x else 0)
                + (2 if 0 <= x else 0)
                + (4 if 0 > x else 0)
                + (8 if 0 >= x else 0)
                + (16 if 0 == x else 0)
                + (32 if 0 != x else 0)
                + (64 if -1 < x else 0)
                + (128 if 42 <= x else 0)
                + (256 if -42 > x else 0)
                + (512 if 100 >= x else 0)
            )

        # Warm up both method JIT and trace loops across all boundary values.
        for _ in range(300):
            for x in samples:
                self.assertEqual(cmp_all(x), expected(x))

    def test_constant_left_in_hot_trace_loop(self):
        def run_loop(xs):
            gt0 = 0
            ge0 = 0
            lt0 = 0
            eq0 = 0
            lt_ten = 0
            for x in xs:
                if 0 < x:
                    gt0 += 1
                if 0 <= x:
                    ge0 += 1
                if 0 > x:
                    lt0 += 1
                if 0 == x:
                    eq0 += 1
                if 10 > x:
                    lt_ten += 1
            return (gt0, ge0, lt0, eq0, lt_ten)

        data = [(-5 + (i % 17)) for i in range(400)]
        want = (
            sum(1 for x in data if 0 < x),
            sum(1 for x in data if 0 <= x),
            sum(1 for x in data if 0 > x),
            sum(1 for x in data if 0 == x),
            sum(1 for x in data if 10 > x),
        )
        for _ in range(40):
            self.assertEqual(run_loop(data), want)

    def test_unsigned_length_compares(self):
        def check_lens(items):
            nz = 0
            empty = 0
            small = 0
            big = 0
            for s in items:
                n = len(s)
                if 0 != n:
                    nz += 1
                if 0 == n:
                    empty += 1
                if 3 > n:
                    small += 1
                if 2 <= n:
                    big += 1
            return (nz, empty, small, big)

        items = [[], [1], [1, 2], [1, 2, 3], [1, 2, 3, 4]] * 80
        want = (320, 80, 240, 240)
        for _ in range(40):
            self.assertEqual(check_lens(items), want)

    def test_flag_preservation_across_zero_dup_and_store(self):
        def classify(xs):
            out = 0
            for x in xs:
                z = 0
                if x == 0:
                    y = 0
                    out += y + 1
                elif x < 0:
                    y = 0
                    out += y + 10
                else:
                    out += z + 100
            return out

        xs = [-3, -1, 0, 1, 5, 0, -2, 7] * 60
        want = sum(1 if x == 0 else (10 if x < 0 else 100) for x in xs)
        for _ in range(40):
            self.assertEqual(classify(xs), want)

    def test_pinned_local_not_bypassed_by_load_cmp_fold(self):
        def mutating_local(n):
            acc = 0
            local = 0
            for i in range(n):
                local = i & 3
                if local == 0:
                    acc += 1
                elif local == 2:
                    acc += 5
                local = 99
                if 99 == local:
                    acc += 10
            return acc

        want = sum((1 if (i & 3) == 0 else (5 if (i & 3) == 2 else 0)) + 10 for i in range(400))
        for _ in range(40):
            self.assertEqual(mutating_local(400), want)

    def test_field_load_cmp_fold_and_const_stores(self):
        def step(boxes):
            hits = 0
            for b in boxes:
                if b.val == 0:
                    b.flag = 0
                    hits += 1
                elif 0 < b.val:
                    b.flag = -1
                    hits += 2
                else:
                    b.flag = 0x7FFFFFFF
                    hits += 4
                if b.val < b.limit:
                    hits += 8
            return hits

        boxes = [_Box((i % 5) - 2, limit=2) for i in range(300)]
        for _ in range(30):
            res = step(boxes)
            self.assertEqual(res, 60 * (1 + 2 + 2 + 4 + 4) + 240 * 8)
            self.assertEqual(boxes[0].flag, 0x7FFFFFFF)
            self.assertEqual(boxes[2].flag, 0)
            self.assertEqual(boxes[3].flag, -1)


class StorePlannerAndSlotDSETests(unittest.TestCase):
    def test_zero_run_coalescing_odd_even_singleton_and_long(self):
        # Exercises singleton (1), even (2, 14), odd (3), and long (>16) zeroed
        # frame-slot flushes across calls and guard exits.
        def flush_many(n, trigger_exit=False):
            acc = 0
            # Declare 22 locals that are initially unbound in early branches
            # and written selectively so flush emits runs of zeroed slots.
            for i in range(n):
                s = f"v{i % 7}"
                acc += len(s)
                if trigger_exit and i == n - 1:
                    return acc
            if False:
                (
                    u0, u1, u2, u3, u4, u5, u6, u7, u8, u9,
                    u10, u11, u12, u13, u14, u15, u16, u17, u18, u19,
                ) = range(20)
                return u0 + u1 + u2 + u3 + u4 + u5 + u6 + u7 + u8 + u9 + u10 + u11 + u12 + u13 + u14 + u15 + u16 + u17 + u18 + u19
            return acc

        for _ in range(30):
            self.assertEqual(flush_many(400), 800)
        # Guard exit must observe intact live locals and raise UnboundLocalError
        # if a dead local were read.
        self.assertEqual(flush_many(400, trigger_exit=True), 800)

    def test_flush_unbound_local_stays_unbound_after_simd_zero(self):
        def maybe_read_unbound(n, read_dead):
            total = 0
            for i in range(n):
                s = f"{i}"
                total += len(s)
                if read_dead and i == n - 1:
                    return d5
            if False:
                d0 = d1 = d2 = d3 = d4 = d5 = d6 = d7 = d8 = d9 = 1
                return d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + d9
            return total

        for _ in range(30):
            self.assertEqual(maybe_read_unbound(200, False), 490)
        with self.assertRaises(UnboundLocalError):
            maybe_read_unbound(200, True)

    def test_slot_definite_init_dse_fstrings(self):
        # Multi-part f-strings allocate a core.Slot array and immediately
        # populate every element, exercising definite-init zero-fill DSE.
        def build_lines(n):
            out = []
            for i in range(n):
                a = i % 11
                b = (i * 3) % 13
                c = (i * 7) % 17
                d = a + b
                out.append(f"op {a} {b} {c} {d} {i + 1} end")
            return out

        for _ in range(30):
            lines = build_lines(300)
            self.assertEqual(len(lines), 300)
            self.assertEqual(lines[0], "op 0 0 0 0 1 end")
            self.assertEqual(lines[12], "op 1 10 16 11 13 end")
            self.assertEqual(lines[-1], "op 2 0 2 2 300 end")
        gc.collect()


class TracePinningAndScratchCacheTests(unittest.TestCase):
    def test_pinned_thread_frame_across_c_calls_and_guard_exits(self):
        def run_workload(n, fail_at=-1):
            d = {"a": 1, "b": 2, "c": 3}
            keys = ("a", "b", "c")
            items = []
            total = 0
            for i in range(n):
                k = keys[i % 3]
                v = d.get(k, 0)
                items.append(v + i)
                total += len(items) + min(v, 2) + max(i & 7, 1)
                if i == fail_at:
                    raise ValueError(f"stop:{total}")
            return total, len(items), items[-1]

        expected_total = 0
        for i in range(400):
            v = (1, 2, 3)[i % 3]
            expected_total += (i + 1) + min(v, 2) + max(i & 7, 1)

        for _ in range(25):
            self.assertEqual(run_workload(400), (expected_total, 400, 399 + 1))

        with self.assertRaisesRegex(ValueError, r"^stop:\d+$"):
            run_workload(400, fail_at=350)

    def test_high_spill_pressure_scratch_cache_soundness(self):
        # Forces many live values across C calls and loop iterations so values
        # spill to stack slots and immediately reload (testing scratch cache
        # hits and invalidation on writes/calls/backedges).
        def heavy_spills(n):
            a0 = 1
            a1 = 2
            a2 = 3
            a3 = 4
            a4 = 5
            a5 = 6
            a6 = 7
            a7 = 8
            a8 = 9
            a9 = 10
            a10 = 11
            a11 = 12
            buf = [0]
            for i in range(n):
                t0 = a0 + i
                t1 = a1 + t0
                t2 = a2 + t1
                t3 = a3 + t2
                t4 = a4 + t3
                t5 = a5 + t4
                t6 = a6 + t5
                t7 = a7 + t6
                t8 = a8 + t7
                t9 = a9 + t8
                t10 = a10 + t9
                t11 = a11 + t10
                buf[0] = t11 & 0xFFFF
                a0 = (t11 ^ len(buf)) & 0xFF
                a1 = (t0 + t1) & 0xFF
                a2 = (t2 + t3) & 0xFF
                a3 = (t4 + t5) & 0xFF
                a4 = (t6 + t7) & 0xFF
                a5 = (t8 + t9) & 0xFF
                a6 = (t10 + t11) & 0xFF
                a7 = (a0 + a6) & 0xFF
                a8 = (a1 + a5) & 0xFF
                a9 = (a2 + a4) & 0xFF
                a10 = (a3 + a7) & 0xFF
                a11 = (a8 + a9 + a10) & 0xFF
            return (a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, buf[0])

        # Compute reference via first run (before hot trace compilation)
        ref = heavy_spills(5)
        self.assertEqual(len(ref), 13)
        # Verify consistent deterministic output across warmup and compiled runs.
        first = heavy_spills(500)
        for _ in range(30):
            self.assertEqual(heavy_spills(500), first)


class TracePolicyAndFbTickTests(unittest.TestCase):
    def test_fb_tick_stripped_in_production_traces(self):
        code = """
class Box:
    def __init__(self, x):
        self.x = x

def run():
    boxes = [Box(i) for i in range(16)]
    total = 0
    for i in range(25000):
        b = boxes[i & 15]
        b.x = (b.x + 1) & 0xFFFF
        total += b.x
    return total

print(run())
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "on"
        r = subprocess.run(
            [sys.executable, "-S", "-X", "trace_dump=full", "-X", "trace_filter=run", "-c", code],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        self.assertEqual(r.returncode, 0, msg=r.stderr)
        combined = r.stdout + "\n" + r.stderr
        self.assertIn("trace", combined.lower())
        self.assertNotIn("fb.Tick", combined)

    def test_high_linked_exit_churn_loop_soundness(self):
        # A branchy loop where each iteration exits to a different side trace,
        # exercising linked-exit churn accounting and retirement under TRACE=on.
        def branchy(xs):
            acc = 0
            for x in xs:
                r = x & 7
                if r == 0:
                    acc += 1
                elif r == 1:
                    acc += 3
                elif r == 2:
                    acc += 7
                elif r == 3:
                    acc += 11
                elif r == 4:
                    acc += 13
                elif r == 5:
                    acc += 17
                elif r == 6:
                    acc += 19
                else:
                    acc += 23
            return acc

        xs = list(range(2000))
        weights = (1, 3, 7, 11, 13, 17, 19, 23)
        want = sum(weights[x & 7] for x in xs)
        for _ in range(25):
            self.assertEqual(branchy(xs), want)


@unittest.skipUnless(
    platform.machine() in ("x86_64", "AMD64") and shutil.which("objdump") is not None,
    "x86-64 objdump ASM inspection test",
)
class X86_64AsmInspectionTests(unittest.TestCase):
    def test_trace_asm_codegen_invariants(self):
        # Compile a representative hot trace with:
        # - 14 dead/zeroed frame slots flushed across f-string calls (SIMD movupd)
        # - constant-left comparisons (0 < x, 0 == x)
        # - object field comparisons (mem-operand cmp folding)
        # - C calls and loop reentry (pinned r12/r13 -> zero [rsp]/[rsp+8] reloads)
        inner = """
import ctypes, os, re, subprocess, tempfile, _testinternalcapi
_testinternalcapi.trace_configure(10, 10)

class Item:
    __slots__ = ("v",)
    def __init__(self, v):
        self.v = v

def hot_trace(items):
    out = []
    hits = 0
    for i in range(len(items)):
        it = items[i]
        x = it.v
        if 0 < x:
            hits += 1
        if 0 == x:
            hits += 2
        a = i % 7
        b = (i * 3) % 11
        out.append(f"k={a}:{b}:{x}:{hits}")
    if False:
        d0 = d1 = d2 = d3 = d4 = d5 = d6 = d7 = d8 = d9 = d10 = d11 = d12 = d13 = 0
        return d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7 + d8 + d9 + d10 + d11 + d12 + d13
    return hits, len(out)

items = [Item((i % 5) - 1) for i in range(600)]
for _ in range(60):
    res = hot_trace(items)
assert res[1] == 600

perf_map = f"/tmp/perf-{os.getpid()}.map"
by_name = {}
with open(perf_map) as f:
    for line in f:
        parts = line.strip().split(None, 2)
        if len(parts) == 3:
            by_name[parts[2]] = (int(parts[0], 16), int(parts[1], 16))
try:
    os.unlink(perf_map)
except OSError:
    pass

trace_found = 0
zero_flush_pairs = 0
const_left_cmps = 0
rsp08_reloads = 0
movupd_count = 0
cmp_mem_imm_count = 0

with tempfile.NamedTemporaryFile(suffix=".bin") as tf:
    for name, (addr, size) in by_name.items():
        if "hot_trace" not in name or name.endswith(".cold"):
            continue
        is_trace = name.startswith("py::trace:")
        is_method = name.startswith("py::jit:")
        if not (is_trace or is_method):
            continue
        raw = ctypes.string_at(addr, size)
        tf.seek(0)
        tf.truncate()
        tf.write(raw)
        tf.flush()
        out = subprocess.check_output(
            ["objdump", "-D", "-b", "binary", "-m", "i386:x86-64", "-M", "intel", tf.name],
            text=True,
        )
        lines = [l for l in out.splitlines() if re.match(r"\\s*[0-9a-f]+:", l)]
        if is_trace:
            trace_found += 1
        for i, l in enumerate(lines):
            if re.search(r"\\bcmp\\s+(QWORD|DWORD|WORD|BYTE) PTR \\[.*\\],0x", l):
                cmp_mem_imm_count += 1
            if is_trace:
                if re.search(r"\\bmovupd\\b", l):
                    movupd_count += 1
                if re.search(r"\\bmov\\s+\\w+,QWORD PTR \\[rsp(\\+0x8)?\\]", l):
                    rsp08_reloads += 1
                if i + 1 < len(lines):
                    if (re.search(r"\\bmov\\s+r10d,0x0\\b", l)
                            and re.search(r"\\bmov\\s+QWORD PTR \\[.*\\],r10\\b", lines[i + 1])):
                        zero_flush_pairs += 1
            if i + 2 < len(lines):
                if (re.search(r"\\bmov\\s+r11d,0x0\\b", l)
                        and re.search(r"\\bmov\\s+r10,r11\\b", lines[i + 1])
                        and re.search(r"\\bcmp\\s+r10,", lines[i + 2])):
                    const_left_cmps += 1

print(
    f"STATS trace_found={trace_found} zero_flush_pairs={zero_flush_pairs} "
    f"const_left_cmps={const_left_cmps} rsp08_reloads={rsp08_reloads} "
    f"movupd_count={movupd_count} cmp_mem_imm_count={cmp_mem_imm_count}"
)
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "on"
        env["PYTHON_JIT_PERF_MAP"] = "1"
        r = subprocess.run(
            [sys.executable, "-c", inner],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(r.returncode, 0, msg=r.stdout + "\n" + r.stderr)
        m = re.search(
            r"STATS trace_found=(\d+) zero_flush_pairs=(\d+) const_left_cmps=(\d+) "
            r"rsp08_reloads=(\d+) movupd_count=(\d+) cmp_mem_imm_count=(\d+)",
            r.stdout,
        )
        self.assertIsNotNone(m, msg=r.stdout + "\n" + r.stderr)
        trace_found, zero_flush_pairs, const_left_cmps, rsp08_reloads, movupd_count, cmp_mem_imm_count = (
            int(g) for g in m.groups()
        )
        self.assertGreaterEqual(trace_found, 1)
        self.assertEqual(zero_flush_pairs, 0)
        self.assertEqual(const_left_cmps, 0)
        self.assertEqual(rsp08_reloads, 0)
        self.assertGreaterEqual(movupd_count, 1)
        self.assertGreaterEqual(cmp_mem_imm_count, 1)


if __name__ == "__main__":
    unittest.main()
