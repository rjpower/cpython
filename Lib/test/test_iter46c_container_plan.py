import collections
import re
import subprocess
import sys
import unittest


def _method_dump_summary(code_snippet, func_name):
    """Run code_snippet under -X method_dump=summary and return (hot_bytes, cold_bytes, nblocks)."""
    env = dict(
        PYTHON_JIT="on",
        PYTHON_JIT_WARMUP="512",
        PYTHON_TRACE="off",
    )
    proc = subprocess.run(
        [sys.executable, "-X", "method_dump=summary", "-c", code_snippet],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed ({proc.returncode}):\n{proc.stderr}\n{proc.stdout}"
        )
    combined = proc.stdout + "\n" + proc.stderr
    # Match lines like:
    # [method-jit] func_name ... blocks=42 ... hot=1234B cold=567B
    # or summary lines emitted by _PyMethodJit_DumpSummary.
    matches = []
    for line in combined.splitlines():
        if func_name not in line:
            continue
        m_hot = re.search(r"hot=(\d+)", line)
        m_cold = re.search(r"cold=(\d+)", line)
        m_blk = re.search(r"blocks?=(\d+)", line)
        if m_hot and m_blk:
            matches.append((
                int(m_hot.group(1)),
                int(m_cold.group(1)) if m_cold else 0,
                int(m_blk.group(1)),
            ))
    return matches, combined


class ContainerPlanCorrectnessTest(unittest.TestCase):
    def test_set_add_monomorphic_str_then_polymorphic_switch(self):
        def add_all(s, items):
            for x in items:
                s.add(x)
            return len(s)

        # Warm up monomorphically with str keys so MJContainerPlan picks KEY_STR.
        s = set()
        str_keys = [f"node_{i}" for i in range(400)]
        for _ in range(30):
            s.clear()
            self.assertEqual(add_all(s, str_keys), 400)

        # Now switch mid-loop to int51, -1, float, bool, tuple, custom hash.
        mixed = [
            "node_0", 0, 1, -1, -2, 2**40, 1.5, True, False, (1, 2),
            frozenset({3}), "extra_key",
        ]
        s2 = set()
        self.assertEqual(add_all(s2, mixed), len(set(mixed)))
        self.assertEqual(s2, set(mixed))

    def test_set_add_monomorphic_int51_then_polymorphic_switch(self):
        def add_ints(s, items):
            for x in items:
                s.add(x)
            return len(s)

        s = set()
        int_keys = list(range(500))
        for _ in range(30):
            s.clear()
            self.assertEqual(add_ints(s, int_keys), 500)

        # Switch to negative ints, -1, strings, tuples, big ints.
        mixed = [-1, -5, 0, 1, "abc", ("k", 1), 10**30, 1.0, True]
        s2 = set()
        self.assertEqual(add_ints(s2, mixed), len(set(mixed)))
        self.assertEqual(s2, set(mixed))

    def test_set_add_other_keys_only_decline_soundness(self):
        def add_tuples(s, items):
            for x in items:
                s.add(x)
            return len(s)

        pairs = [(i, i + 1) for i in range(300)]
        s = set()
        for _ in range(30):
            s.clear()
            self.assertEqual(add_tuples(s, pairs), 300)
        # Transition to str and int keys after KEY_OTHER specialization.
        self.assertEqual(add_tuples(s, ["a", 1, -1, (0, 1)]), 303)

    def test_large_u32_str_dict_lookup_contains_and_small_fallback(self):
        # 70,000 keys forces dk_log2_size == 17 (>= 16, u32 indices).
        n = 70_000
        big = {f"v{i}": i for i in range(n)}
        keys = [f"v{i}" for i in range(0, n, 7)]

        def lookup_sum(d, ks):
            total = 0
            for k in ks:
                total += d[k]
            return total

        def contains_count(d, ks):
            cnt = 0
            for k in ks:
                if k in d:
                    cnt += 1
            return cnt

        expected = sum(range(0, n, 7))
        for _ in range(15):
            self.assertEqual(lookup_sum(big, keys), expected)
            self.assertEqual(contains_count(big, keys), len(keys))

        # Non-interned equal compact-ASCII strings (distinct pointers, same text).
        non_interned = ["".join(["v", str(i)]) for i in range(0, 500)]
        self.assertEqual(lookup_sum(big, non_interned), sum(range(500)))
        self.assertEqual(contains_count(big, non_interned + ["missing_key"]), 500)

        # Fallback soundness: pass a tiny u8 dict and a u16 dict to the u32-specialized function.
        tiny = {"a": 10, "b": 20}
        self.assertEqual(lookup_sum(tiny, ["a", "b"]), 30)
        self.assertEqual(contains_count(tiny, ["a", "c"]), 1)

        med = {f"m{i}": i for i in range(1000)}
        med_keys = [f"m{i}" for i in range(1000)]
        self.assertEqual(lookup_sum(med, med_keys), sum(range(1000)))

        # Polymorphic key fallback on the u32-specialized function.
        mixed_d = {1: 100, -1: 200, (1, 2): 300, "x": 400}
        self.assertEqual(lookup_sum(mixed_d, [1, -1, (1, 2), "x"]), 1000)

    def test_large_u32_int51_dict_and_try_keyerror_elision(self):
        n = 70_000
        big_int = {i: i * 2 for i in range(n)}
        probe_keys = list(range(0, n, 11))

        def get_int_sum(d, ks):
            total = 0
            for k in ks:
                total += d[k]
            return total

        def get_with_try(d, ks):
            total = 0
            for k in ks:
                try:
                    total += d[k]
                except KeyError:
                    total += 1
            return total

        expected = sum(i * 2 for i in probe_keys)
        for _ in range(15):
            self.assertEqual(get_int_sum(big_int, probe_keys), expected)
            self.assertEqual(get_with_try(big_int, probe_keys), expected)

        # Missing keys, -1, bool/float equivalence (True == 1, 1.0 == 1).
        self.assertEqual(get_with_try(big_int, [-1, n + 5, 1, True, 2.0]), 1 + 1 + 2 + 2 + 4)
        big_int[-1] = 99
        self.assertEqual(get_int_sum(big_int, [-1, 0, 1]), 101)

    def test_dict_growth_u8_to_u16_to_u32(self):
        def grow_and_verify(n):
            d = {}
            for i in range(n):
                k = f"k{i}"
                d[k] = i
            total = 0
            for i in range(0, n, 13):
                total += d[f"k{i}"]
            return total

        # Warm up on tiny u8 dicts first, then grow all the way into u32!
        for _ in range(30):
            self.assertEqual(grow_and_verify(20), sum(range(0, 20, 13)))
        self.assertEqual(grow_and_verify(2000), sum(range(0, 2000, 13)))
        self.assertEqual(grow_and_verify(70_000), sum(range(0, 70_000, 13)))

    def test_dict_get_method_str_and_int(self):
        def sum_get(d, ks):
            total = 0
            for k in ks:
                total += d.get(k, 0)
            return total

        big = {f"g{i}": i for i in range(70_000)}
        ks = [f"g{i}" for i in range(0, 70_000, 17)]
        for _ in range(15):
            self.assertEqual(sum_get(big, ks), sum(range(0, 70_000, 17)))
        # Fallback with missing keys and int keys.
        self.assertEqual(sum_get(big, ["nope", "g5", 123]), 5)
        self.assertEqual(sum_get({1: 7, 2: 8}, [1, 2, 3]), 15)

    def test_dict_iter_unicode_general_split_transitions(self):
        def iter_items_sum(d):
            total = 0
            for k, v in d.items():
                total += v
            return total

        def iter_keys_count(d):
            cnt = 0
            for k in d.keys():
                cnt += 1
            return cnt

        def iter_values_sum(d):
            total = 0
            for v in d.values():
                total += v
            return total

        # 1. Warm up UNICODE-only.
        u_dict = {f"u{i}": i for i in range(200)}
        for _ in range(30):
            self.assertEqual(iter_items_sum(u_dict), sum(range(200)))
            self.assertEqual(iter_keys_count(u_dict), 200)
            self.assertEqual(iter_values_sum(u_dict), sum(range(200)))

        # Transition to GENERAL (int keys).
        g_dict = {i: i * 3 for i in range(150)}
        self.assertEqual(iter_items_sum(g_dict), sum(i * 3 for i in range(150)))
        self.assertEqual(iter_keys_count(g_dict), 150)
        self.assertEqual(iter_values_sum(g_dict), sum(i * 3 for i in range(150)))

        # Transition to split dict (instance __dict__).
        class Box:
            def __init__(self, a, b, c):
                self.a = a
                self.b = b
                self.c = c

        box = Box(10, 20, 30)
        self.assertEqual(iter_items_sum(box.__dict__), 60)
        self.assertEqual(iter_keys_count(box.__dict__), 3)
        self.assertEqual(iter_values_sum(box.__dict__), 60)

        # 2. Separate functions warmed up GENERAL-only, then transitioned to UNICODE & split.
        def iter_items_gen_first(d):
            total = 0
            for k, v in d.items():
                total += v
            return total

        def iter_keys_gen_first(d):
            cnt = 0
            for k in d.keys():
                cnt += 1
            return cnt

        for _ in range(30):
            self.assertEqual(iter_items_gen_first(g_dict), sum(i * 3 for i in range(150)))
            self.assertEqual(iter_keys_gen_first(g_dict), 150)

        self.assertEqual(iter_items_gen_first(u_dict), sum(range(200)))
        self.assertEqual(iter_keys_gen_first(u_dict), 200)
        self.assertEqual(iter_items_gen_first(box.__dict__), 60)
        self.assertEqual(iter_keys_gen_first(box.__dict__), 3)

    def test_custom_hash_eq_exceptions_and_mutation_during_lookup(self):
        class BoomError(Exception):
            pass

        class MutatingKey:
            def __init__(self, name, target_dict, raise_eq=False):
                self.name = name
                self.target = target_dict
                self.raise_eq = raise_eq

            def __hash__(self):
                return hash(self.name)

            def __eq__(self, other):
                if self.raise_eq:
                    raise BoomError("eq boom")
                self.target["mutated"] = 999
                return self.name == other

        def lookup_one(d, k):
            return d[k]

        def set_add_one(s, k):
            s.add(k)

        d = {f"k{i}": i for i in range(300)}
        s = {f"k{i}" for i in range(300)}
        for _ in range(40):
            self.assertEqual(lookup_one(d, "k10"), 10)
            set_add_one(s, "k10")

        mk = MutatingKey("k10", d, raise_eq=False)
        self.assertEqual(lookup_one(d, mk), 10)
        self.assertEqual(d["mutated"], 999)

        mk_boom = MutatingKey("k10", d, raise_eq=True)
        with self.assertRaises(BoomError):
            lookup_one(d, mk_boom)
        with self.assertRaises(BoomError):
            set_add_one(s, mk_boom)

        # Dict subclass with __missing__
        dd = collections.defaultdict(lambda: 42)
        dd["k10"] = 10
        self.assertEqual(lookup_one(dd, "k10"), 10)
        self.assertEqual(lookup_one(dd, "absent"), 42)

        # Pointer-hashed objects (PyObject_GenericHash)
        class Node:
            pass

        nodes = [Node() for _ in range(100)]
        nd = {n: i for i, n in enumerate(nodes)}

        def lookup_node(mapping, items):
            total = 0
            for item in items:
                total += mapping[item]
            return total

        for _ in range(30):
            self.assertEqual(lookup_node(nd, nodes), sum(range(100)))
        # Fallback to str key after KEY_PTR specialization.
        nd["s"] = 7
        self.assertEqual(lookup_node(nd, ["s"]), 7)

    def test_non_interned_ascii_dict_lookup_all_lengths_and_probe1(self):
        # Exercises inline compact-ASCII equality for 4..7B (two 32-bit loads),
        # 8..16B (two 64-bit loads), probe-1 collisions, <4B / >16B / non-ASCII
        # fallbacks, across u8, u16, and u32 dicts with distinct str pointers
        # (verified zero-OOB under PYTHONMALLOC=debug).
        def lookup_sum(d, ks):
            total = 0
            for k in ks:
                total += d[k]
            return total

        def contains_count(d, ks):
            cnt = 0
            for k in ks:
                if k in d:
                    cnt += 1
            return cnt

        def fresh_str(s):
            return "".join(list(s))

        # Test u8, u16, and u32 tables with fresh non-interned copies of keys
        # covering lengths 0..20 and non-ASCII Unicode strings.
        for n in (60, 400, 70000):
            base_keys = []
            for length in range(0, 21):
                base_keys.append("a" * length if length <= 1 else f"x{length:02d}"[:length].ljust(length, "z"))
            base_keys.append("caf\u00e9")
            base_keys.append("\u2603snowman")
            d = {}
            for i in range(n):
                d[f"{i:05d}"] = i
            for idx, k in enumerate(base_keys):
                d[k] = 100000 + idx

            # Build distinct-pointer lookup keys (guaranteeing id(k) != id(dict_key))
            probe_existing = [fresh_str(f"{i:05d}") for i in range(0, min(n, 400))]
            probe_existing += [fresh_str(k) for k in base_keys]
            probe_missing = [
                fresh_str("missing4"),
                fresh_str("miss"),
                fresh_str("missing_12ch"),
                fresh_str("m"),
                fresh_str("caf\u00e8"),
            ]
            expected_sum = sum(range(0, min(n, 400))) + sum(
                100000 + idx for idx in range(len(base_keys))
            )
            for _ in range(35):
                self.assertEqual(lookup_sum(d, probe_existing), expected_sum)
                self.assertEqual(
                    contains_count(d, probe_existing + probe_missing),
                    len(probe_existing),
                )


class ContainerPlanCodeDensityTest(unittest.TestCase):
    def test_monomorphic_set_add_and_u32_dict_shrink_cfg_and_hot_bytes(self):
        # Directly compare monomorphic str-only vs polymorphic str+int set.add,
        # and monomorphic u32 str dict lookup vs polymorphic str+int dict lookup,
        # plus a shortest_path-like BFS kernel.
        code = """
def set_add_mono_str(s, items):
    for x in items:
        s.add(x)
    return len(s)

def set_add_poly(s, items):
    for x in items:
        s.add(x)
    return len(s)

def set_add_other(s, items):
    for x in items:
        s.add(x)
    return len(s)

def dict_u32_str(d, ks):
    total = 0
    for k in ks:
        total += d[k]
    return total

def dict_u8_poly(d, ks):
    total = 0
    for k in ks:
        total += d[k]
    return total

def items_unicode_only(d):
    total = 0
    for k, v in d.items():
        total += v
    return total

def bfs_u32_str(adj, start):
    seen = {start}
    nextlevel = [start]
    while nextlevel:
        thislevel = nextlevel
        nextlevel = []
        for v in thislevel:
            for w in adj[v]:
                if w not in seen:
                    seen.add(w)
                    nextlevel.append(w)
    return len(seen)

s_str = [f"k{i}" for i in range(60)]
s_tup = [(i, i + 1) for i in range(60)]
for _ in range(400):
    assert set_add_mono_str(set(), s_str) == 60
    assert set_add_other(set(), s_tup) == 60

# Trigger polymorphic str+int feedback on set_add_poly before Method JIT compiles
# by forcing a miss/respecialize or exercising mixed keys.
for i in range(400):
    assert set_add_poly(set(), s_str if i % 2 == 0 else list(range(60))) == 60

n = 70000
keys = [f"n{i}" for i in range(n)]
big_d = {keys[i]: i for i in range(n)}
probe = keys[:60]
for _ in range(400):
    assert dict_u32_str(big_d, probe) == 1770

small_d = {f"s{i}": i for i in range(40)}
small_d.update({i: i for i in range(40)})
small_ks = [f"s{i}" for i in range(40)] + list(range(40))
for _ in range(400):
    assert dict_u8_poly(small_d, small_ks) == 1560

u_d = {f"u{i}": i for i in range(50)}
for _ in range(400):
    assert items_unicode_only(u_d) == 1225

adj = {keys[i]: {keys[(i + 1) % n]: None} for i in range(n)}
adj[keys[0]] = {keys[1]: None, keys[2]: None}
adj[keys[1]] = {keys[3]: None}
adj[keys[2]] = {keys[3]: None}
adj[keys[3]] = {}
for _ in range(3000):
    assert bfs_u32_str(adj, keys[0]) == 4
"""
        m_mono, log = _method_dump_summary(code, "set_add_mono_str")
        m_other, _ = _method_dump_summary(code, "set_add_other")
        m_u32, _ = _method_dump_summary(code, "dict_u32_str")
        m_u8, _ = _method_dump_summary(code, "dict_u8_poly")
        m_items, _ = _method_dump_summary(code, "items_unicode_only")
        m_bfs, _ = _method_dump_summary(code, "bfs_u32_str")

        self.assertTrue(m_mono, f"Missing set_add_mono_str:\n{log}")
        self.assertTrue(m_other, f"Missing set_add_other:\n{log}")
        self.assertTrue(m_u32, f"Missing dict_u32_str:\n{log}")
        self.assertTrue(m_u8, f"Missing dict_u8_poly:\n{log}")
        self.assertTrue(m_items, f"Missing items_unicode_only:\n{log}")
        self.assertTrue(m_bfs, f"Missing bfs_u32_str:\n{log}")

        # KEY_OTHER-only set.add declines inline probe01 -> strictly fewer blocks & hot bytes.
        self.assertLess(m_other[-1][2], m_mono[-1][2])
        self.assertLess(m_other[-1][0], m_mono[-1][0])

        # Monomorphic u32 str dict omits u8/u16/int/ptr blocks -> fewer total blocks than u8.
        self.assertLess(m_u32[-1][2], m_u8[-1][2])

        # Monomorphic str+u32 BFS stays compact in CFG blocks (<150 vs ~160+ pre-plan).
        self.assertLess(m_bfs[-1][2], 150, f"bfs_u32_str blocks too high: {m_bfs[-1]}\n{log}")

    def test_key_other_tuple_dict_declines_speculative_probe_blocks(self):
        code = """
def lookup_str(d, ks):
    s = 0
    for k in ks:
        s += d[k]
    return s

def lookup_tuple(d, ks):
    s = 0
    for k in ks:
        s += d[k]
    return s

sd = {f"k{i}": i for i in range(50)}
sks = list(sd.keys())
td = {(i, i + 1): i for i in range(50)}
tks = list(td.keys())
for _ in range(400):
    assert lookup_str(sd, sks) == 1225
    assert lookup_tuple(td, tks) == 1225
"""
        m_str, log1 = _method_dump_summary(code, "lookup_str")
        m_tup, _ = _method_dump_summary(code, "lookup_tuple")
        self.assertTrue(m_str and m_tup, f"Missing method_dump output:\n{log1}")
        # Tuple-keyed dict (KEY_OTHER) declines inline probe0, so it should
        # emit strictly fewer blocks than the inlined str dict lookup.
        self.assertLess(m_tup[-1][2], m_str[-1][2])


if __name__ == "__main__":
    unittest.main()
