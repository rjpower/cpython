import os
import subprocess
import sys
import unittest

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _run_subprocess(code, *, jit="on", trace="on"):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    proc = subprocess.run(
        [sys.executable, "-c", code],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout.strip()


class TestWideIntDicts(unittest.TestCase):
    """Exercise integer-key dicts crossing 1-byte (<=128), 2-byte (<=32768),
    and 4-byte (>32768, dk_log2_size >= 16) index tables under JIT & C paths."""

    def test_u8_u16_u32_lookup_store_overwrite_get_contains(self):
        # Cross all three index widths:
        #   u8:  n <= 85  (dk_size <= 128)
        #   u16: n <= 21845 (dk_size <= 32768)
        #   u32: n > 21845 (dk_size >= 65536, dk_log2_size >= 16)
        def exercise(keys):
            d = {}
            # Empty-slot inserts through u8 -> u16 -> u32
            for idx, k in enumerate(keys):
                d[k] = idx
            assert len(d) == len(keys)

            # Lookup (d[k]), dict.get(k), dict.get(k, default), and `in`
            total = 0
            for idx, k in enumerate(keys):
                v = d[k]
                assert v == idx
                assert d.get(k) == idx
                assert d.get(k, -999) == idx
                assert k in d
                total += v

            # Overwrites across all widths
            for idx, k in enumerate(keys):
                d[k] = idx * 3 + 1
            for idx, k in enumerate(keys):
                assert d[k] == idx * 3 + 1
                assert d.get(k) == idx * 3 + 1

            # Missing keys (KeyError, dict.get, not in)
            missing = [-(i + 100000) for i in range(64)] + [0x10000000 + i for i in range(64)]
            for mk in missing:
                assert mk not in d
                assert d.get(mk) is None
                assert d.get(mk, -7) == -7
                try:
                    _ = d[mk]
                except KeyError:
                    pass
                else:
                    raise AssertionError(f"expected KeyError for {mk}")

            # Exact insertion order preserved
            assert list(d.keys()) == keys
            return total

        # Small (u8), medium (u16), and large (u32: 26,000 entries -> dk_size=65536)
        for n in (50, 500, 26000):
            keys = [(i * 7 + 3) for i in range(n)]
            expected = n * (n - 1) // 2
            self.assertEqual(exercise(keys), expected)

    def test_u32_delete_dummy_reuse_and_reinsert(self):
        # Cross into 4-byte index table, delete half (creating DKIX_DUMMY slots),
        # verify lookups/misses across dummy chains, then reinsert and verify order.
        n = 25000
        d = {}
        for i in range(n):
            k = ((i // 200) << 16) | (i % 200)
            d[k] = i
        self.assertEqual(len(d), n)

        deleted = []
        kept = []
        for i in range(n):
            k = ((i // 200) << 16) | (i % 200)
            if i % 2 == 0:
                del d[k]
                deleted.append(k)
            else:
                kept.append((k, i))

        self.assertEqual(len(d), len(kept))
        for k, v in kept:
            self.assertEqual(d[k], v)
            self.assertEqual(d.get(k), v)
            self.assertIn(k, d)
        for k in deleted[:500]:
            self.assertNotIn(k, d)
            self.assertIsNone(d.get(k))
            with self.assertRaises(KeyError):
                _ = d[k]

        # Reinsert deleted keys into dummy slots and verify exact new insertion order
        for idx, k in enumerate(deleted):
            d[k] = -idx - 10
        expected_order = [k for k, _ in kept] + deleted
        self.assertEqual(list(d.keys()), expected_order)
        for idx, k in enumerate(deleted):
            self.assertEqual(d[k], -idx - 10)

    def test_numeric_equality_bool_float_int_and_negative_boxed_keys(self):
        # Verify 1 == 1.0 == True, 0 == 0.0 == False, -1 == -1.0,
        # negative ints, >51-bit boxed ints, and custom __eq__/__hash__ keys
        # across u8, u16, and u32 tables.
        class SameHashAsOne:
            def __hash__(self):
                return 1
            def __eq__(self, other):
                return other == 1

        big1 = (1 << 60) + 123456789
        big2 = -(1 << 62) - 987654321
        big3 = (1 << 100) + 42

        for base_n in (16, 400, 24000):
            d = {}
            for i in range(2, base_n + 2):
                d[i] = i
            d[0] = "zero"
            d[1] = "one"
            d[-1] = "neg_one"
            d[-2] = "neg_two"
            d[big1] = "big1"
            d[big2] = "big2"
            d[big3] = "big3"

            # Lookup via equal float/bool/custom objects
            self.assertEqual(d[0.0], "zero")
            self.assertEqual(d[False], "zero")
            self.assertEqual(d.get(0.0), "zero")
            self.assertEqual(d.get(False), "zero")
            self.assertIn(False, d)
            self.assertIn(0.0, d)

            self.assertEqual(d[1.0], "one")
            self.assertEqual(d[True], "one")
            self.assertEqual(d[SameHashAsOne()], "one")
            self.assertEqual(d.get(1.0), "one")
            self.assertEqual(d.get(True), "one")
            self.assertIn(True, d)
            self.assertIn(1.0, d)

            self.assertEqual(d[-1.0], "neg_one")
            self.assertEqual(d[-2.0], "neg_two")
            self.assertEqual(d[big1], "big1")
            self.assertEqual(d[big2], "big2")
            self.assertEqual(d[big3], "big3")

            # Overwriting via equal float/bool preserves original key object and order
            d[1.0] = "one_float"
            self.assertEqual(d[1], "one_float")
            self.assertEqual(d[True], "one_float")
            d[True] = "one_bool"
            self.assertEqual(d[1], "one_bool")
            self.assertEqual(d[1.0], "one_bool")
            d[-1.0] = "neg_one_float"
            self.assertEqual(d[-1], "neg_one_float")

            # Verify reverse: store float key first, look up via inline int
            d2 = {1.0: "f1", 0.0: "f0", -1.0: "fm1"}
            for i in range(2, min(base_n, 2000) + 2):
                d2[i] = i
            self.assertEqual(d2[1], "f1")
            self.assertEqual(d2[0], "f0")
            self.assertEqual(d2[-1], "fm1")
            self.assertEqual(d2.get(1), "f1")
            self.assertIn(1, d2)
            self.assertIn(-1, d2)

    def test_constant_int_key_u32_lookup_and_store(self):
        # Exercise constant integer keys on a 4-byte-index dict
        def probe_const(d):
            a = d[0]
            b = d[1]
            c = d[10000]
            e = d.get(25000, -1)
            f = d.get(999999, -2)
            d[10000] = c + 1
            return a + b + c + e + f

        d = {i: i for i in range(25500)}
        for step in range(4):
            got = probe_const(d)
            self.assertEqual(got, 0 + 1 + (10000 + step) + 25000 - 2)
        self.assertEqual(d[10000], 10004)


class TestStructuredIntKeyContainers(unittest.TestCase):
    """Exercise structured integer keys (packed grid coords, power-of-two
    strides, negative strides) in both dict and set."""

    def test_packed_grid_keys_dict_and_set(self):
        # Mirrors A* / graph workloads: (r << 16) | c, (r << 12) | c, (r << 32) | c
        for shift in (12, 16, 20, 32):
            rows, cols = 160, 160
            keys = [(r << shift) | c for r in range(rows) for c in range(cols)]
            d = {}
            s = set()
            for idx, k in enumerate(keys):
                d[k] = idx
                s.add(k)

            self.assertEqual(len(d), len(keys))
            self.assertEqual(len(s), len(keys))
            self.assertEqual(list(d.keys()), keys)

            # Hot lookup loop for both dict and set
            hit_sum = 0
            for idx, k in enumerate(keys):
                assert k in s
                assert k in d
                v = d[k]
                assert v == idx
                assert d.get(k) == idx
                hit_sum += v
            self.assertEqual(hit_sum, len(keys) * (len(keys) - 1) // 2)

            # Non-members with colliding low bits
            for c in range(cols):
                miss = (999 << shift) | c
                self.assertNotIn(miss, s)
                self.assertNotIn(miss, d)
                self.assertIsNone(d.get(miss))

            # Set operations & frozenset parity
            even_set = {k for idx, k in enumerate(keys) if idx % 2 == 0}
            odd_set = frozenset(k for idx, k in enumerate(keys) if idx % 2 == 1)
            self.assertEqual(len(even_set | odd_set), len(keys))
            self.assertEqual(len(even_set & odd_set), 0)
            self.assertEqual(s - even_set, odd_set)
            self.assertEqual(s - odd_set, even_set)

    def test_power_of_two_and_negative_strides(self):
        for stride in (16, 64, 256, 4096, 65536, -64, -256, -4096):
            keys = [i * stride for i in range(4000)]
            d = {}
            s = set()
            for i, k in enumerate(keys):
                self.assertEqual(hash(k), -2 if k == -1 else k)
                d[k] = i
                s.add(k)
            self.assertEqual(len(d), len(keys))
            self.assertEqual(len(s), len(keys))
            self.assertEqual(list(d.keys()), keys)
            for i, k in enumerate(keys):
                self.assertIn(k, s)
                self.assertEqual(d[k], i)
                self.assertEqual(d.setdefault(k, -1), i)

            # Discard & pop half
            for i in range(0, len(keys), 2):
                s.discard(keys[i])
                self.assertEqual(d.pop(keys[i]), i)
            self.assertEqual(len(s), 2000)
            self.assertEqual(len(d), 2000)
            for i in range(1, len(keys), 2):
                self.assertIn(keys[i], s)
                self.assertEqual(d[keys[i]], i)

    def test_set_numeric_equality_and_custom_hash(self):
        s = {0, 1, -1, 1 << 16, (2 << 16) | 3}
        self.assertIn(0.0, s)
        self.assertIn(False, s)
        self.assertIn(1.0, s)
        self.assertIn(True, s)
        self.assertIn(-1.0, s)
        s.add(1.0)
        s.add(True)
        s.add(0.0)
        s.add(False)
        s.add(-1.0)
        self.assertEqual(len(s), 5)
        self.assertEqual(hash(1), hash(1.0))
        self.assertEqual(hash(1), hash(True))
        self.assertEqual(hash(-1), hash(-1.0))


class TestInactiveOsrGateAndEnumerateRecovery(unittest.TestCase):
    """Verify truly inactive OSR gate on permanently blacklisted loops,
    per-root trace counters, and stranded enumerate() recovery under
    PYTHON_TRACE=on."""

    def test_blacklisted_loop_bypasses_osr_gate_and_preserves_semantics(self):
        if _testinternalcapi is None or not hasattr(_testinternalcapi, "trace_summary"):
            self.skipTest("_testinternalcapi.trace_summary unavailable")
        out = _run_subprocess("""
import _testinternalcapi as capi

# A loop with >10 branches is permanently blacklisted by the trace pre-admission
# policy under PYTHON_TRACE=on, which patches its OSR gate to bypass the dead
# backedge counter while preserving eval-breaker polling and local state.
def branchy_loop(n):
    acc = 0
    for i in range(n):
        m = i & 15
        if m == 0:
            acc += 1
        elif m == 1:
            acc += 2
        elif m == 2:
            acc += 3
        elif m == 3:
            acc += 4
        elif m == 4:
            acc += 5
        elif m == 5:
            acc += 6
        elif m == 6:
            acc += 7
        elif m == 7:
            acc += 8
        elif m == 8:
            acc += 9
        elif m == 9:
            acc += 10
        elif m == 10:
            acc += 11
        elif m == 11:
            acc += 12
        else:
            acc += 13
    return acc

expected = sum(
    (i & 15) + 1 if (i & 15) < 12 else 13
    for i in range(2000)
)
for _ in range(6):
    got = branchy_loop(2000)
    assert got == expected, (got, expected)

s = capi.trace_summary()
assert "gates_bypassed" in s, s.keys()
assert s["gates_bypassed"] >= 1, s
assert "root_stats" in s, s.keys()
print(f"OK:{s['gates_bypassed']}:{got}")
""", jit="always", trace="on")
        self.assertTrue(out.startswith("OK:"), out)

    def test_blacklisted_enumerate_loop_recovers_cleanly(self):
        out = _run_subprocess("""
# Structurally untraceable (>10 branches) enumerate() loop should recover
# Method-JIT virtual iteration under PYTHON_TRACE=on and produce exact results
# across repeated invocations, custom start values, and mutated/aliased lists.
def enum_branchy(seq, start=0):
    acc = 0
    for idx, val in enumerate(seq, start):
        m = val & 15
        if m == 0:
            acc += idx
        elif m == 1:
            acc += idx + 1
        elif m == 2:
            acc += idx + 2
        elif m == 3:
            acc += idx + 3
        elif m == 4:
            acc += idx + 4
        elif m == 5:
            acc += idx + 5
        elif m == 6:
            acc += idx + 6
        elif m == 7:
            acc += idx + 7
        elif m == 8:
            acc += idx + 8
        elif m == 9:
            acc += idx + 9
        elif m == 10:
            acc += idx + 10
        elif m == 11:
            acc += idx + 11
        else:
            acc += idx + 12
    return acc

data = list(range(1500))
exp0 = sum(i + ((v & 15) if (v & 15) < 12 else 12) for i, v in enumerate(data))
exp7 = sum((i + 7) + ((v & 15) if (v & 15) < 12 else 12) for i, v in enumerate(data))
for _ in range(6):
    assert enum_branchy(data) == exp0
    assert enum_branchy(data, 7) == exp7
# Also verify non-list iterables (tuple, generator) fall back cleanly
assert enum_branchy(tuple(data)) == exp0
assert enum_branchy((x for x in data), 7) == exp7
print("OK")
""", jit="always", trace="on")
        self.assertEqual(out, "OK")

    def test_per_root_counters_schema_and_values(self):
        if _testinternalcapi is None or not hasattr(_testinternalcapi, "trace_summary"):
            self.skipTest("_testinternalcapi.trace_summary unavailable")
        out = _run_subprocess("""
import _testinternalcapi as capi

def hot_sum(n):
    s = 0
    for i in range(n):
        s += i
    return s

for _ in range(5):
    assert hot_sum(2000) == 2000 * 1999 // 2

summary = capi.trace_summary()
assert "root_stats" in summary
assert len(summary["root_stats"]) >= 1
expected_keys = {
    "qualname", "filename", "anchor", "iterations",
    "record_ns", "mat_frames", "method_links",
    "side_eligible_exits", "hot_exit_word", "hot_exit_count",
}
found = False
for row in summary["root_stats"]:
    assert set(row.keys()) == expected_keys, row.keys()
    if row["qualname"] == "hot_sum":
        found = True
        assert row["iterations"] >= 1000
        assert row["record_ns"] >= 0
assert found, summary["root_stats"]
print("OK")
""", jit="always", trace="on")
        self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()
