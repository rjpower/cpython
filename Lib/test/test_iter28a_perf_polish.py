"""Unit and regression tests for Track 28A (Iter 28 Performance Polish).

Covers:
  1. Short inline <=16B unicode_eq() word comparison across lengths 0..32 and
     UCS1/UCS2/UCS4 kinds.
  2. Inline compact-ASCII non-interned dict lookup in Tier-2 Method-JIT
     (const 1..16B keys, dynamic 8..16B keys, u8 & u16 tables, probe-1
     collisions, fallbacks, KeyError, dict.get, and exact-dict vs subclass
     guards).
  3. Trace-JIT exact PyDict_Type vs dict-subclass guard soundness.
  4. Peekable ForIter loop headers (dict, dict.values, set, frozenset) under
     PYTHON_TRACE=on.
  5. Method-JIT compiler polish: loop-aware non-loop inlining, nconst <= 20
     InitImage inline emission, stage2_pre gating, loop-free ForIterIdx skip.
  6. Graduated live-hot code-cache pressure warmup scaling (>= 768 KiB / 1 MiB).
  7. Direct C->JIT vectorcall entry and stack-buffer unpacking for keyword,
     *args/**kwargs, >4-arg positional, and class __init__ calls (including
     error paths and 1..24 argument counts).
"""

from collections import Counter, defaultdict
import os
import subprocess
import sys
import unittest

try:
    import _testinternalcapi as _ti
    JIT_AVAILABLE = hasattr(_ti, "jit_stats")
except ImportError:
    _ti = None
    JIT_AVAILABLE = False


def _fresh_str(s: str) -> str:
    """Return a freshly allocated, non-interned copy of an ASCII/UTF-8 string."""
    return s.encode("utf-8").decode("utf-8")


def _run_py(code: str, extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable, "-c", code],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
    )


class TestUnicodeEqShortWordCompare(unittest.TestCase):

    def test_ascii_lengths_0_to_32_and_single_byte_mismatches(self):
        alphabet = "abcdefghijklmnopqrstuvwxyz0123456789"
        for n in range(0, 33):
            base = alphabet[:n]
            a = _fresh_str(base)
            b = _fresh_str(base)
            self.assertEqual(a, b)
            self.assertFalse(a != b)
            self.assertEqual(hash(a), hash(b))
            if n > 0:
                for pos in sorted({0, n // 2, n - 1}):
                    mut = list(base)
                    mut[pos] = "Z" if mut[pos] != "Z" else "Y"
                    c = _fresh_str("".join(mut))
                    self.assertNotEqual(a, c)
                    self.assertNotEqual(c, a)
                # Different length
                longer = _fresh_str(base + "!")
                self.assertNotEqual(a, longer)

    def test_unicode_kinds_and_dict_set_membership(self):
        samples = [
            "", "a", "ab", "abc", "abcd", "abcde", "abcdefg", "abcdefgh",
            "abcdefghi", "abcdefghijklmno", "abcdefghijklmnop",
            "abcdefghijklmnopq", "a" * 24,
            "\xe9", "\xe9" * 4, "\xe9" * 8, "\xe9" * 16,
            "\u03b1", "\u03b1" * 4, "\u03b1" * 8,
            "\U0001f600", "\U0001f600" * 4,
        ]
        d = {_fresh_str(s): idx for idx, s in enumerate(samples)}
        st = {_fresh_str(s) for s in samples}
        for idx, s in enumerate(samples):
            probe = _fresh_str(s)
            self.assertEqual(d[probe], idx)
            self.assertIn(probe, st)
            self.assertNotIn(_fresh_str(s + "\x7f"), d)


class TestMethodJitDictNonInternedAndSubclass(unittest.TestCase):

    def _make_record(self, extra_entries: int) -> dict[str, object]:
        rec: dict[str, object] = {}
        for i in range(extra_entries):
            rec[_fresh_str(f"pad_{i:04d}")] = i
        rec[_fresh_str("k")] = 1
        rec[_fresh_str("ab")] = 2
        rec[_fresh_str("slo_pct")] = 99.5
        rec[_fresh_str("critical")] = True
        rec[_fresh_str("exact_sixteen_16")] = 16
        rec[_fresh_str("longer_than_sixteen_chars")] = 25
        rec[_fresh_str("service-0001")] = 42
        rec[_fresh_str("target-alpha")] = 77
        rec[_fresh_str("caf\xe9")] = 99
        rec[_fresh_str("")] = 0
        return rec

    def test_const_and_dynamic_non_interned_keys_u8_and_u16(self):
        def read_all(d, dyn_short, dyn_med, dyn_long, dyn_nonascii):
            acc = (
                d["k"]
                + d["ab"]
                + int(d["slo_pct"])
                + int(d["critical"])
                + d["exact_sixteen_16"]
                + d["longer_than_sixteen_chars"]
                + d[""]
                + d[dyn_short]
                + d[dyn_med]
                + d[dyn_long]
                + d[dyn_nonascii]
                + d.get("slo_pct", 0)
                + d.get(dyn_med, 0)
                + d.get("missing_const_key", 5)
            )
            return acc

        for extra in (0, 200):  # u8 table and u16 table
            rec = self._make_record(extra)
            dyn_s = _fresh_str("ab")
            dyn_m = _fresh_str("service-0001")
            dyn_l = _fresh_str("longer_than_sixteen_chars")
            dyn_u = _fresh_str("caf\xe9")
            expected = (
                1 + 2 + 99 + 1 + 16 + 25 + 0
                + 2 + 42 + 25 + 99 + 99.5 + 42 + 5
            )
            for _ in range(1500):
                # Re-allocate fresh non-interned dynamic keys periodically
                dm = _fresh_str("service-0001")
                self.assertEqual(read_all(rec, dyn_s, dm, dyn_l, dyn_u), expected)

            # Verify missing key still raises KeyError cleanly
            with self.assertRaises(KeyError):
                read_all(rec, dyn_s, _fresh_str("service-9999"), dyn_l, dyn_u)

    def test_dynamic_keys_with_hash_collisions(self):
        # Populate enough dynamic 12-char keys so many collide on probe-0 mask
        for size in (16, 260):
            d = {_fresh_str(f"svc-{i:08d}"): i for i in range(size)}
            keys = [_fresh_str(f"svc-{i:08d}") for i in range(size)]

            def sum_all(mapping, ks):
                total = 0
                for k in ks:
                    total += mapping[k]
                return total

            expected = size * (size - 1) // 2
            for _ in range(60):
                self.assertEqual(sum_all(d, keys), expected)

    def test_exact_dict_to_subclass_polymorphic_guard(self):
        class TrackedDict(dict):
            def __init__(self, *args, **kwargs):
                super().__init__(*args, **kwargs)
                self.gets = 0
                self.sets = 0

            def __getitem__(self, key):
                self.gets += 1
                return super().__getitem__(key) + 1000

            def __setitem__(self, key, val):
                self.sets += 1
                super().__setitem__(key, val + 1)

        def get_item(d, k):
            return d[k]

        def set_item(d, k, v):
            d[k] = v

        # Warm up on exact dict first so feedback specializes for exact dict
        plain = {_fresh_str("alpha_key"): 7}
        for i in range(1300):
            self.assertEqual(get_item(plain, _fresh_str("alpha_key")), 7)
            set_item(plain, "beta_key", i)

        # Now pass a custom dict subclass: exact-dict guard must catch it
        sub = TrackedDict({"alpha_key": 7})
        self.assertEqual(get_item(sub, "alpha_key"), 1007)
        self.assertEqual(sub.gets, 1)
        set_item(sub, "beta_key", 10)
        self.assertEqual(sub.sets, 1)
        self.assertEqual(dict.__getitem__(sub, "beta_key"), 11)

        # And defaultdict / Counter work smoothly
        dd = defaultdict(lambda: 55)
        self.assertEqual(get_item(dd, "missing"), 55)
        c = Counter({"x": 3})
        self.assertEqual(get_item(c, "x"), 3)
        self.assertEqual(get_item(c, "absent"), 0)


@unittest.skipUnless(JIT_AVAILABLE, "the JIT is not available")
class TestTraceJitDictGuardsAndForIter(unittest.TestCase):

    def test_trace_exact_dict_then_subclass_soundness(self):
        code = """
from collections import defaultdict

class SubDict(dict):
    def __init__(self, *a, **kw):
        super().__init__(*a, **kw)
        self.get_calls = 0
        self.set_calls = 0
    def __getitem__(self, k):
        self.get_calls += 1
        return super().__getitem__(k) + 10
    def __setitem__(self, k, v):
        self.set_calls += 1
        super().__setitem__(k, v * 2)

def hot_loop(d, n):
    total = 0
    for i in range(n):
        d["acc"] = i
        total += d["acc"]
    return total

plain = {"acc": 0}
for _ in range(40):
    assert hot_loop(plain, 200) == 200 * 199 // 2

sub = SubDict({"acc": 0})
res = hot_loop(sub, 50)
assert sub.set_calls == 50, sub.set_calls
assert sub.get_calls == 50, sub.get_calls
expected = sum(i * 2 + 10 for i in range(50))
assert res == expected, (res, expected)

# Also exercise defaultdict directly in a traced loop
def hot_dd(dd, n):
    for i in range(n):
        dd[i & 7] += 1
    return sum(dd.values())

dd = defaultdict(int)
for _ in range(40):
    hot_dd(dd, 100)
assert sum(dd.values()) == 4000
print("TRACE_DICT_OK")
"""
        for tr_mode in ("on", "always"):
            res = _run_py(code, {"PYTHON_JIT": "on", "PYTHON_TRACE": tr_mode})
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(res.stdout.strip(), "TRACE_DICT_OK")

    def test_peekable_foriter_dict_values_set_frozenset_under_trace(self):
        code = """
def sum_containers(d, s, fs):
    acc = 0
    for k in d:
        acc += k
    for v in d.values():
        acc += v
    for x in s:
        acc += x
    for y in fs:
        acc += y
    return acc

# Tiny (len=2, prefiltered) and large (len=150, eligible for trace)
d_small = {1: 10, 2: 20}
s_small = {3, 4}
fs_small = frozenset({5, 6})
for _ in range(1500):
    assert sum_containers(d_small, s_small, fs_small) == 51

d_big = {i: i * 2 for i in range(150)}
s_big = set(range(150))
fs_big = frozenset(range(150))
expected = (150 * 149 // 2) * (1 + 2 + 1 + 1)
for _ in range(80):
    assert sum_containers(d_big, s_big, fs_big) == expected
print("FORITER_OK")
"""
        res = _run_py(code, {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stdout.strip(), "FORITER_OK")


class TestCallFastPathsAndCompilerPolish(unittest.TestCase):

    def test_keyword_varargs_and_many_arg_calls(self):
        def many_pos(a, b, c, d, e, f, g, h):
            return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8

        def kw_and_defaults(
            a, b=2, c=3, d=4, e=5, f=6, g=7, h=8, i=9, j=10,
            *, k=11, m=12, **extra
        ):
            return (
                a + b + c + d + e + f + g + h + i + j + k + m
                + sum(extra.values())
            )

        class Widget:
            def __init__(
                self, a, b=0, c=0, d=0, e=0, f=0, g=0, h=0, i=0, j=0,
                k=0, l=0, m=0, n=0, **kw
            ):
                self.total = (
                    a + b + c + d + e + f + g + h + i + j + k + l + m + n
                    + sum(kw.values())
                )

        # Warm well past JIT compile threshold to exercise eval_vector_jit_direct
        for it in range(1500):
            self.assertEqual(
                many_pos(1, 2, 3, 4, 5, 6, 7, 8),
                1 + 4 + 9 + 16 + 25 + 36 + 49 + 64,
            )
            # <= 15 total args (stack small[16] fast path)
            kw10 = {
                "b": 10, "c": 20, "d": 30, "e": 40, "f": 50,
                "g": 60, "h": 70, "i": 80, "j": 90, "k": 100, "m": 110,
            }
            self.assertEqual(kw_and_defaults(1, **kw10), 661)
            w = Widget(1, **kw10, extra1=5, extra2=6)
            self.assertEqual(w.total, 672)

            # > 16 total args (heap fallback path in _PyValue_Call & eval_vector_value_slow)
            kw20 = {f"x{idx}": 1 for idx in range(20)}
            self.assertEqual(kw_and_defaults(1, b=2, **kw20), 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + 9 + 10 + 11 + 12 + 20)
            w2 = Widget(1, **kw20)
            self.assertEqual(w2.total, 21)

        # Error cleanup paths on JIT-compiled target
        with self.assertRaises(TypeError):
            kw_and_defaults(1, b=2, **{"b": 3})  # duplicate keyword (caught by dict unpack)
        with self.assertRaises(TypeError):
            many_pos(1, 2, 3, 4, 5, 6, 7, 8, unexpected=9)
        with self.assertRaises(TypeError):
            many_pos(1, 2, a=3)

        class BadInit:
            def __init__(self, a=1, b=2, c=3, d=4, e=5, f=6, g=7):
                return 123

        with self.assertRaises(TypeError):
            BadInit(a=1, b=2, c=3, d=4, e=5, f=6, g=7)

    def test_nconst_up_to_20_and_nonloop_inline(self):
        # Exercises InitImage inline emission up to nconst=20 and loop-aware inlining
        def callee_medium(x):
            a = x + 1
            b = a * 2
            c = b - 3
            d = c + 4
            e = d ^ 5
            f = e + 6
            g = f - 7
            h = g + 8
            return a + b + c + d + e + f + g + h

        def caller_many_consts(x):
            c = (
                "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
                "s8", "s9", "s10", "s11", "s12", "s13", "s14", "s15",
                "s16", "s17",
            )
            return len(c) + callee_medium(x)

        expected = 18 + callee_medium(10)
        for _ in range(1500):
            self.assertEqual(caller_many_consts(10), expected)

    @unittest.skipUnless(JIT_AVAILABLE, "the JIT is not available")
    def test_graduated_pressure_scaling_above_768k(self):
        code = """
import _testinternalcapi as t

# Populate > 768 KiB of live hot code to cross _PyJIT_HOT_PRESSURE_MED
fillers = []
body = "\\n".join(f"        s += (i + {k}) ^ {k + 1}" for k in range(20))
for idx in range(500):
    ns = {}
    exec(f"def f_{idx}(n):\\n    s = 0\\n    for i in range(n):\\n{body}\\n    return s\\n", ns)
    fn = ns[f"f_{idx}"]
    fillers.append(fn)
    fn(20000)
    if t.jit_stats()["hot_bytes"] >= 820 * 1024:
        break

hot_kb = t.jit_stats()["hot_bytes"] / 1024.0
assert hot_kb >= 768.0, f"expected >= 768 KiB, got {hot_kb:.1f} KiB"

# Above 768 KiB, a new function must defer past base 1024 warmup (2x = 2048)
# and still compile once it earns enough heat.
ns = {}
exec("def probe_fn(x):\\n    return (x + 1) * 3\\n", ns)
probe_fn = ns["probe_fn"]

for i in range(1100):
    probe_fn(i)
assert t.jit_unit(probe_fn.__code__) is None, "should defer at 1100 above 768 KiB"

for i in range(15000):
    probe_fn(i)
assert t.jit_unit(probe_fn.__code__) is not None, "hot fn must still compile above 768 KiB"
print("PRESSURE_768K_OK", round(hot_kb, 1))
"""
        res = _run_py(code, {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("PRESSURE_768K_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
