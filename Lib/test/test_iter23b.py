"""Tests for Iter 23B: zero-alloc ForIter.Dict/DictItems/DictValues/Set/FrozenSet,
64-bit (a * b) & mask fusion, and unified container intrinsics."""

import collections
import sys
import unittest

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _det_bucket(s, mod):
    h = 2166136261
    for ch in s:
        h = ((h ^ ord(ch)) * 16777619) & 0xFFFFFFFF
    return h % mod


def _det_bucket_ref(s, mod):
    h = 2166136261
    for ch in s:
        h = ((h ^ ord(ch)) * 16777619) % (1 << 32)
    return h % mod


class TestZeroAllocDictSetIteration(unittest.TestCase):
    def test_dict_keys_items_values_unicode_and_general(self):
        def sum_keys_len(d):
            n = 0
            for k in d:
                n += 1
            return n

        def sum_items(d):
            s = 0
            for k, v in d.items():
                s += v
            return s

        def sum_values(d):
            s = 0
            for v in d.values():
                s += v
            return s

        du = {f"k{i}": i for i in range(40)}
        dg = {i: i * 3 for i in range(40)}
        dt = {(i, i + 1): i for i in range(25)}
        for _ in range(40):
            self.assertEqual(sum_keys_len(du), 40)
            self.assertEqual(sum_items(du), 780)
            self.assertEqual(sum_values(du), 780)
            self.assertEqual(sum_keys_len(dg), 40)
            self.assertEqual(sum_items(dg), 2340)
            self.assertEqual(sum_values(dg), 2340)
            self.assertEqual(sum_items(dt), 300)
            self.assertEqual(sum_keys_len({}), 0)
            self.assertEqual(sum_items({}), 0)
            self.assertEqual(sum_values({}), 0)

    def test_set_and_frozenset_iteration(self):
        def sum_set(st):
            s = 0
            for x in st:
                s += x
            return s

        def count_fset(fs):
            n = 0
            for x in fs:
                n += len(x)
            return n

        s_int = set(range(50))
        fs_str = frozenset(f"w{i}" for i in range(30))
        expected_fs = sum(len(x) for x in fs_str)
        for _ in range(40):
            self.assertEqual(sum_set(s_int), 1225)
            self.assertEqual(sum_set(set()), 0)
            self.assertEqual(count_fset(fs_str), expected_fs)
            self.assertEqual(count_fset(frozenset()), 0)

    def test_dict_size_changed_during_iteration(self):
        def mut_add_keys(d):
            for k in d:
                d["extra"] = 99

        def mut_del_items(d):
            for k, v in d.items():
                del d["b"]

        def mut_add_values(d):
            for v in d.values():
                d["extra"] = 99

        for fn in (mut_add_keys, mut_del_items, mut_add_values):
            for _ in range(35):
                d = {"a": 1, "b": 2, "c": 3}
                with self.assertRaisesRegex(RuntimeError, "changed size during iteration"):
                    fn(d)

    def test_dict_keys_changed_same_size(self):
        def mut_keys(d):
            n = 0
            for k in d:
                del d[k]
                d[f"new_{n}"] = n
                n += 1

        def mut_items(d):
            n = 0
            for k, v in d.items():
                del d[k]
                d[f"new_{n}"] = n
                n += 1

        def mut_values(d):
            keys = list(d.keys())
            n = 0
            for v in d.values():
                del d[keys[n]]
                d[f"new_{n}"] = n
                n += 1

        for fn in (mut_keys, mut_items, mut_values):
            for _ in range(35):
                d = {"a": 1, "b": 2}
                with self.assertRaisesRegex(RuntimeError, "keys changed during iteration"):
                    fn(d)

    def test_dict_value_mutation_allowed(self):
        def mut_vals(d):
            out = []
            for k, v in d.items():
                d["b"] = 99
                out.append((k, v))
            return out

        for _ in range(35):
            d = {"a": 1, "b": 2, "c": 3}
            self.assertEqual(mut_vals(d), [("a", 1), ("b", 99), ("c", 3)])

    def test_dict_resize_mid_iteration(self):
        def trigger_resize(d):
            for k in d:
                for i in range(20):
                    d[f"r{i}"] = i

        for _ in range(35):
            d = {"a": 1, "b": 2}
            with self.assertRaisesRegex(RuntimeError, "changed size during iteration"):
                trigger_resize(d)

    def test_split_dict_and_subclass(self):
        class Point:
            def __init__(self, x, y, z):
                self.x = x
                self.y = y
                self.z = z

        class SubDict(dict):
            def __iter__(self):
                return iter(["custom_a", "custom_b"])

        def collect_keys(d):
            out = []
            for k in d:
                out.append(k)
            return out

        def sum_items(d):
            s = 0
            for k, v in d.items():
                s += v
            return s

        for _ in range(35):
            p = Point(10, 20, 30)
            self.assertEqual(collect_keys(p.__dict__), ["x", "y", "z"])
            self.assertEqual(sum_items(p.__dict__), 60)
            sd = SubDict(a=1, b=2, c=3)
            self.assertEqual(collect_keys(sd), ["custom_a", "custom_b"])

    def test_nested_break_exception_and_generator_yield(self):
        def nested_sum(d):
            s = 0
            for k1, v1 in d.items():
                for k2, v2 in d.items():
                    if k2 == "stop":
                        break
                    s += v1 * v2
            return s

        def gen_items(d):
            for k, v in d.items():
                yield (k, v)

        def yield_from_dict(d):
            yield from d

        def break_mid_set(st, target):
            n = 0
            for x in st:
                n += 1
                if x == target:
                    break
            return n

        def raise_mid_dict(d):
            for k, v in d.items():
                if v == 2:
                    raise ValueError("boom")

        d = {"a": 1, "b": 2, "stop": 3, "c": 4}
        st = {10, 20, 30, 40}
        for _ in range(35):
            self.assertEqual(nested_sum(d), (1 + 2 + 3 + 4) * (1 + 2))
            self.assertEqual(list(gen_items(d)), list(d.items()))
            self.assertEqual(list(yield_from_dict(d)), list(d.keys()))
            self.assertGreaterEqual(break_mid_set(st, 20), 1)
            with self.assertRaises(ValueError):
                raise_mid_dict(d)

    def test_set_mutation_and_tombstones(self):
        def mut_set_add(st):
            for x in st:
                st.add(999)

        def mut_set_tombstone_same_size(st):
            seen = []
            for x in st:
                if not seen:
                    st.remove(2)
                    st.add(99)
                seen.append(x)
            return seen

        for _ in range(35):
            with self.assertRaisesRegex(RuntimeError, "Set changed size during iteration"):
                mut_set_add({1, 2, 3})
            res = mut_set_tombstone_same_size({1, 2, 3})
            self.assertGreaterEqual(len(res), 2)

    def test_sys_monitoring_observed_iteration(self):
        tool_id = sys.monitoring.DEBUGGER_ID
        branches = 0

        def on_branch(code, inst_offset, dest_offset):
            nonlocal branches
            branches += 1
            return sys.monitoring.DISABLE

        def loop_all(d, st):
            s = 0
            for k in d:
                s += 1
            for k, v in d.items():
                s += v
            for v in d.values():
                s += v
            for x in st:
                s += x
            return s

        d = {"a": 1, "b": 2, "c": 3}
        st = {4, 5, 6}
        sys.monitoring.use_tool_id(tool_id, "test_iter23b")
        try:
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.BRANCH_LEFT, on_branch)
            sys.monitoring.set_events(tool_id, sys.monitoring.events.BRANCH_LEFT)
            for _ in range(15):
                self.assertEqual(loop_all(d, st), 3 + 6 + 6 + 15)
        finally:
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.BRANCH_LEFT, None)
            sys.monitoring.free_tool_id(tool_id)


class TestMulAndMask64(unittest.TestCase):
    def test_det_bucket_exact_and_no_interpret_exits(self):
        samples = [
            "enterprise:paid_search",
            "consumer:organic",
            "",
            "a" * 64,
            "fnv1a_32bit_hash_test_0123456789",
        ]
        for _ in range(40):
            for s in samples:
                self.assertEqual(_det_bucket(s, 16), _det_bucket_ref(s, 16))
        if _testinternalcapi is not None and hasattr(_testinternalcapi, "method_jit_stats"):
            before = _testinternalcapi.method_jit_stats()
            for _ in range(1000):
                self.assertEqual(
                    _det_bucket("enterprise:paid_search", 16),
                    _det_bucket_ref("enterprise:paid_search", 16),
                )
            after = _testinternalcapi.method_jit_stats()
            if after.get("compiled", 0) > 0:
                interp_exits = (
                    after["exits"].get("interpret", 0)
                    - before["exits"].get("interpret", 0)
                )
                self.assertEqual(interp_exits, 0)

    def test_mul_and_mask_boundaries_signed_commuted_and_live_temp(self):
        INT51_MIN = -(1 << 50)
        INT51_MAX = (1 << 50) - 1

        def mul_mask_u32(a, b):
            return (a * b) & 0xFFFFFFFF

        def mask_mul_nonpow2(a, b):
            return 0x555555555555 & (a * b)

        def mul_mask_50(a, b):
            return (a * b) & ((1 << 50) - 1)

        def mul_mask_zero(a, b):
            return (a * b) & 0

        def mul_mask_negative(a, b):
            return (a * b) & -1

        def mul_live_temp(a, b):
            t = a * b
            r = t & 0xFFFFFFFF
            return t, r

        vals = [
            0, 1, -1, 2, -2, 7, -15,
            0x7FFFFFFF, -0x80000000, 0xFFFFFFFF,
            16777619, -16777619,
            (1 << 30) - 1, -(1 << 30),
            INT51_MAX, INT51_MIN, INT51_MAX - 1, INT51_MIN + 1,
        ]
        for _ in range(30):
            for a in vals:
                for b in vals:
                    exact = a * b
                    self.assertEqual(mul_mask_u32(a, b), exact & 0xFFFFFFFF)
                    self.assertEqual(mask_mul_nonpow2(a, b), 0x555555555555 & exact)
                    self.assertEqual(mul_mask_50(a, b), exact & ((1 << 50) - 1))
                    self.assertEqual(mul_mask_zero(a, b), 0)
                    self.assertEqual(mul_mask_negative(a, b), exact & -1)
                    self.assertEqual(mul_live_temp(a, b), (exact, exact & 0xFFFFFFFF))


class TestUnifiedContainerIntrinsics(unittest.TestCase):
    def test_set_add_method_and_bound(self):
        def add_loop(st, xs):
            for x in xs:
                st.add(x)

        def add_bound(st, xs):
            add = st.add
            for x in xs:
                add(x)

        for _ in range(35):
            s1 = set()
            add_loop(s1, list(range(30)) + [f"s{i}" for i in range(30)])
            self.assertEqual(len(s1), 60)
            s2 = set()
            add_bound(s2, list(range(30)) + [f"s{i}" for i in range(30)])
            self.assertEqual(s1, s2)

    def test_dict_u8_last_slot_and_u16_u32_probe(self):
        # Exercises Neon #23 F9 (slot == size - 1 on fresh 8-slot u8 dict),
        # u16 (256..32768 slots), and u32 (>= 65536 slots).
        def probe_and_store(d, keys):
            s = 0
            for k in keys:
                d[k] = k
            for k in keys:
                if k in d:
                    s += d.get(k, -1) + d[k]
            return s

        def probe_str(d, keys):
            s = 0
            for k in keys:
                d[k] = len(k)
            for k in keys:
                if k in d:
                    s += d.get(k, 0) + d[k]
            return s

        for _ in range(35):
            # Fresh 8-slot dicts hitting slot 7 (7 & 7 == 7 == size - 1)
            d_last = {}
            self.assertEqual(probe_and_store(d_last, [7, 15, 23, 0, 1]), 2 * (7 + 15 + 23 + 0 + 1))
            # u16 dict (512 slots)
            d_u16 = {}
            ks16 = list(range(300))
            self.assertEqual(probe_and_store(d_u16, ks16), 2 * sum(ks16))
            # String u8 + u16
            ds = {}
            sk = [f"k_{i}" for i in range(250)]
            self.assertEqual(probe_str(ds, sk), 2 * sum(len(x) for x in sk))

        # u32 string dict (> 65536 slots)
        big_keys = [f"big_{i}" for i in range(45000)]
        d_u32 = {k: i for i, k in enumerate(big_keys)}

        def lookup_big(d, ks):
            s = 0
            for k in ks:
                s += d[k]
            return s

        sample_big = big_keys[:200]
        for _ in range(30):
            self.assertEqual(lookup_big(d_u32, sample_big), sum(range(200)))

    def test_deque_append_intrinsic(self):
        def fill_deque(n):
            dq = collections.deque()
            for i in range(n):
                dq.append(i)
            return len(dq), dq[-1]

        for _ in range(35):
            self.assertEqual(fill_deque(100), (100, 99))


if __name__ == "__main__":
    unittest.main()
