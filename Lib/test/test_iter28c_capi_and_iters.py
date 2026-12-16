"""Tests for Track 28C-CApi:
- Lever 1: Inline C-API object fast paths, public scalar PyValue API, and
  value-native stdlib paths (_collections._count_elements, _struct.pack, _json.dumps).
- Lever 5: JIT-M zero-alloc virtual iterator lowering for enumerate, zip,
  adjacent-pair zip(s[:-1], s[1:]), enumerate(zip(s[:-1], s[1:])), and
  slice iteration s[start:stop].
"""

import builtins
import collections
import ctypes
import json
import math
import struct
import sys
import unittest


class TestPublicValueScalarAPI(unittest.TestCase):
    """Exercise exported PyValue public scalar API via ctypes.pythonapi."""

    def setUp(self):
        api = ctypes.pythonapi
        c_u64 = ctypes.c_uint64
        c_i64 = ctypes.c_int64
        c_dbl = ctypes.c_double
        c_int = ctypes.c_int
        c_ssize = ctypes.c_ssize_t
        c_obj = ctypes.py_object

        self.list_get_value = api.PyList_GetValue
        self.list_get_value.argtypes = [c_obj, c_ssize]
        self.list_get_value.restype = c_u64

        self.tuple_get_value = api.PyTuple_GetValue
        self.tuple_get_value.argtypes = [c_obj, c_ssize]
        self.tuple_get_value.restype = c_u64

        self.is_null = api._PyValue_IsNullPublic
        self.is_null.argtypes = [c_u64]
        self.is_null.restype = c_int

        self.is_object = api._PyValue_IsObjectPublic
        self.is_object.argtypes = [c_u64]
        self.is_object.restype = c_int

        self.is_inline_int = api._PyValue_IsInlineIntPublic
        self.is_inline_int.argtypes = [c_u64]
        self.is_inline_int.restype = c_int

        self.is_inline_float = api._PyValue_IsInlineFloatPublic
        self.is_inline_float.argtypes = [c_u64]
        self.is_inline_float.restype = c_int

        self.as_int64 = api.PyValue_AsInt64
        self.as_int64.argtypes = [c_u64, ctypes.POINTER(c_i64)]
        self.as_int64.restype = c_int

        self.as_double = api.PyValue_AsDouble
        self.as_double.argtypes = [c_u64]
        self.as_double.restype = c_dbl

        self.close_value = api.PyValue_Close
        self.close_value.argtypes = [c_u64]
        self.close_value.restype = None

    def _check_container(self, seq):
        getter = self.list_get_value if isinstance(seq, list) else self.tuple_get_value

        # Element 0: inline int
        v = getter(seq, 0)
        try:
            self.assertFalse(self.is_null(v))
            self.assertTrue(self.is_inline_int(v))
            self.assertFalse(self.is_object(v))
            out_i = ctypes.c_int64()
            self.assertEqual(self.as_int64(v, ctypes.byref(out_i)), 0)
            self.assertEqual(out_i.value, -42)
            self.assertEqual(self.as_double(v), -42.0)
        finally:
            self.close_value(v)

        # Element 1: inline float
        v = getter(seq, 1)
        try:
            self.assertFalse(self.is_null(v))
            self.assertTrue(self.is_inline_float(v))
            self.assertFalse(self.is_object(v))
            self.assertEqual(self.as_double(v), 3.25)
        finally:
            self.close_value(v)

        # Element 2: heap object (str)
        v = getter(seq, 2)
        try:
            self.assertFalse(self.is_null(v))
            self.assertTrue(self.is_object(v))
            self.assertFalse(self.is_inline_int(v))
            self.assertFalse(self.is_inline_float(v))
        finally:
            self.close_value(v)

        # Element 3: boxed big int (> 51 bits, fits int64)
        v = getter(seq, 3)
        try:
            self.assertFalse(self.is_null(v))
            self.assertTrue(self.is_object(v))
            out_i = ctypes.c_int64()
            self.assertEqual(self.as_int64(v, ctypes.byref(out_i)), 0)
            self.assertEqual(out_i.value, (1 << 55) + 7)
        finally:
            self.close_value(v)

        # Element 4: boxed nan float
        v = getter(seq, 4)
        try:
            self.assertFalse(self.is_null(v))
            self.assertTrue(math.isnan(self.as_double(v)))
        finally:
            self.close_value(v)

    def test_list_and_tuple_get_value(self):
        items = [-42, 3.25, "hello", (1 << 55) + 7, float("nan")]
        self._check_container(list(items))
        self._check_container(tuple(items))

    def test_list_and_tuple_borrow_compat_refcounts(self):
        # Exercise repeated reads of both heap objects and inline scalars.
        obj = "unique_string_for_refcount_check_" + str(id(self))
        lst = [obj, 123, 4.5, (1 << 70)]
        tup = tuple(lst)
        rc_before = sys.getrefcount(obj)
        for _ in range(200):
            v1 = self.list_get_value(lst, 0)
            v2 = self.tuple_get_value(tup, 0)
            self.close_value(v1)
            self.close_value(v2)
        self.assertEqual(sys.getrefcount(obj), rc_before)


class TestStdlibValueNativePaths(unittest.TestCase):
    """Tests for _collections._count_elements, _struct.pack, _json.dumps."""

    def test_counter_strings_ints_tuples_floats(self):
        words = [f"tok_{i % 37}" for i in range(500)]
        c = collections.Counter(words)
        self.assertEqual(len(c), 37)
        self.assertEqual(sum(c.values()), 500)
        self.assertEqual(c["tok_0"], 14)

        # Tuple source (fast tuple iteration)
        c_tup = collections.Counter(tuple(words))
        self.assertEqual(c_tup, c)

        # Inline ints, negative ints, big ints, floats
        nums = [0, 1, -1, 1, 1.0, -0.0, 0.0, 1 << 70, 1 << 70]
        c_num = collections.Counter(nums)
        self.assertEqual(c_num[0], 3)
        self.assertEqual(c_num[1], 3)
        self.assertEqual(c_num[-1], 1)
        self.assertEqual(c_num[1 << 70], 2)

        # Pairs of strings (non-unicode dict keys)
        pairs = [(f"a{i % 5}", f"b{i % 7}") for i in range(200)]
        c_pairs = collections.Counter(pairs)
        self.assertEqual(sum(c_pairs.values()), 200)

    def test_counter_inline_int51_overflow(self):
        # Start near max inline int51 so incrementing promotes cleanly to boxed int.
        near_max = (1 << 50) - 2
        d = {"k": near_max}
        collections._count_elements(d, ["k", "k", "k", "k"])
        self.assertEqual(d["k"], near_max + 4)

    def test_counter_subclass_and_watched_dict_and_errors(self):
        events = []

        class MyDict(dict):
            def get(self, k, default=None):
                events.append(("get", k))
                return super().get(k, default)

            def __setitem__(self, k, v):
                events.append(("set", k, v))
                super().__setitem__(k, v)

        md = MyDict()
        collections._count_elements(md, ["a", "b", "a"])
        self.assertEqual(md, {"a": 2, "b": 1})
        self.assertGreaterEqual(len(events), 6)

        # Watched dict (module globals)
        ns = {}
        exec("x = 1", ns)
        collections._count_elements(ns, ["x", "y", "x"])
        self.assertEqual(ns["x"], 3)
        self.assertEqual(ns["y"], 1)

        with self.assertRaises(TypeError):
            collections.Counter([[]])
        with self.assertRaises(TypeError):
            collections._count_elements({}, 12345)

    def test_struct_pack_floats_and_ints(self):
        floats = [float(i) * 0.125 - 10.5 for i in range(200)]
        for fmt in ("<200d", ">200d", "=200d", "200d", "<200f", ">200f", "=200f"):
            packed = struct.pack(fmt, *floats)
            unpacked = struct.unpack(fmt, packed)
            for a, b in zip(floats, unpacked):
                self.assertEqual(a, b)

        # Special float values & int-as-float & custom __float__
        class FloatLike:
            def __float__(self):
                return 2.5

        specials = [0.0, -0.0, float("inf"), float("-inf"), float("nan"), 7, 1 << 55, FloatLike()]
        buf = struct.pack("<8d", *specials)
        res = struct.unpack("<8d", buf)
        self.assertEqual(res[0], 0.0)
        self.assertTrue(math.copysign(1.0, res[1]) < 0)
        self.assertTrue(math.isinf(res[2]) and res[2] > 0)
        self.assertTrue(math.isinf(res[3]) and res[3] < 0)
        self.assertTrue(math.isnan(res[4]))
        self.assertEqual(res[5], 7.0)
        self.assertEqual(res[6], float(1 << 55))
        self.assertEqual(res[7], 2.5)

        # Mixed format with ints, floats, bytes, Pascal string
        mixed = struct.pack("<iQhfd3s4p", -7, 123456789012, -300, 1.5, -2.25, b"abc", b"xy")
        self.assertEqual(
            struct.unpack("<iQhfd3s4p", mixed),
            (-7, 123456789012, -300, 1.5, -2.25, b"abc", b"xy"),
        )

        # Errors
        with self.assertRaises(struct.error):
            struct.pack("<2d", 1.0, "not_a_float")
        with self.assertRaises(struct.error):
            struct.pack("<2d", 1.0)
        with self.assertRaises(struct.error):
            struct.pack("<b", 1000)

    def test_json_dumps_floats_and_ints(self):
        floats = [float(i) * 0.25 - 5.0 for i in range(200)]
        floats.extend([-0.0, 1e-20, 1e20, 3.141592653589793])
        s_list = json.dumps(floats)
        s_tup = json.dumps(tuple(floats))
        self.assertEqual(s_list, s_tup)
        self.assertEqual(json.loads(s_list), floats)

        # Inline ints, big ints, mixed values
        mixed = [0, 1, -1, 42, -999999, 1 << 70, True, False, None, "hi", 1.5, [2, 3.5]]
        self.assertEqual(json.loads(json.dumps(mixed)), mixed)

        # NaN / Inf with allow_nan=True and allow_nan=False
        self.assertEqual(
            json.dumps([float("nan"), float("inf"), float("-inf")]),
            "[NaN, Infinity, -Infinity]",
        )
        with self.assertRaises(ValueError):
            json.dumps([1.0, float("nan")], allow_nan=False)
        with self.assertRaises(ValueError):
            json.dumps([1.0, float("inf")], allow_nan=False)

        # Non-ASCII separator
        s_u = json.dumps([1, 2.5, 3], separators=(",\u00a0", ": "))
        self.assertEqual(s_u, "[1,\u00a02.5,\u00a03]")


# ---- Module-level helpers for JIT-M virtual iterator tests ----

def _viter_enum_basic(seq):
    out = []
    for i, x in enumerate(seq):
        out.append((i, x))
    return out


def _viter_enum_const_start(seq):
    out = []
    for i, x in enumerate(seq, 10):
        out.append((i, x))
    return out


def _viter_enum_var_start(seq, start):
    out = []
    for i, x in enumerate(seq, start):
        out.append((i, x))
    return out


def _viter_zip2_unpack(a, b):
    out = []
    for x, y in zip(a, b):
        out.append((x, y))
    return out


def _viter_zip2_packed(a, b):
    out = []
    for p in zip(a, b):
        out.append(p)
    return out


def _viter_zip2_same_dst(a, b):
    last = None
    for _x, _x in zip(a, b):
        last = _x
    return last


def _viter_zip2_strict(a, b):
    out = []
    for x, y in zip(a, b, strict=True):
        out.append((x, y))
    return out


def _viter_adj_zip_counts(word):
    counts = {}
    for pair in zip(word[:-1], word[1:]):
        counts[pair] = counts.get(pair, 0) + 1
    return counts


def _viter_adj_zip_unpack(word):
    out = []
    for a, b in zip(word[:-1], word[1:]):
        out.append((a, b))
    return out


def _viter_enum_adj_zip(parts):
    best = None
    for i, pair in enumerate(zip(parts[:-1], parts[1:])):
        best = (i, pair[0], pair[1])
    return best


def _viter_enum_adj_zip_all(parts):
    out = []
    for i, pair in enumerate(zip(parts[:-1], parts[1:])):
        out.append((i, pair))
    return out


def _viter_slice_1_to_end(seq):
    out = []
    for x in seq[1:]:
        out.append(x)
    return out


def _viter_slice_bounds(seq, start, stop):
    out = []
    for x in seq[start:stop]:
        out.append(x)
    return out


def _viter_enum_mutate(lst):
    out = []
    for i, x in enumerate(lst):
        out.append((i, x))
        if i == 0 and len(lst) < 5:
            lst.append(99)
    return out


def _viter_zip_mutate(a, b):
    out = []
    for x, y in zip(a, b):
        out.append((x, y))
        if len(a) > 2:
            a.pop()
    return out


def _viter_adj_zip_mutate(lst):
    out = []
    for pair in zip(lst[:-1], lst[1:]):
        out.append(pair)
        lst.clear()
    return out


def _viter_adj_zip_mutate_unique(n):
    # Unique list (refcnt == 1 at entry) mutated inside loop via local alias.
    lst = list(range(n))
    out = []
    for pair in zip(lst[:-1], lst[1:]):
        out.append(pair)
        lst.append(999)
    return out


def _viter_enum_adj_zip_mutate(lst):
    out = []
    for i, pair in enumerate(zip(lst[:-1], lst[1:])):
        out.append((i, pair))
        lst.append("mut")
    return out


def _viter_slice_mutate(lst):
    out = []
    for x in lst[1:]:
        out.append(x)
        lst.append("mut")
    return out


def _viter_break_continue_return(seq, stop_val):
    acc = []
    for i, x in enumerate(seq):
        if x == -1:
            continue
        if x == stop_val:
            break
        if x == -99:
            return ("early", i, acc)
        acc.append((i, x))
    return ("done", acc)


def _viter_exception_in_loop(seq):
    out = []
    for i, x in enumerate(seq):
        if x == 0:
            raise ValueError(f"zero at {i}")
        out.append(100 // x)
    return out


def _viter_deopt_mid_loop(seq, flip_at):
    acc = 0
    for i, x in enumerate(seq):
        if i == flip_at:
            # Force type change in accumulator to exercise guard miss / side exit
            acc = float(acc) + 0.5
        acc = acc + x
    return acc


def _viter_nested(rows):
    total = 0
    for r, row in enumerate(rows):
        for a, b in zip(row[:-1], row[1:]):
            total += r + a + b
    return total


def _viter_eval_breaker_loop(seq):
    total = 0
    for i, pair in enumerate(zip(seq[:-1], seq[1:])):
        total += i + pair[0] + pair[1]
    return total


class TestJITVirtualIterators(unittest.TestCase):
    """Comprehensive tests for JIT-M zero-alloc virtual iterators."""

    def _warm_and_check(self, fn, cases):
        # Run enough iterations to ensure JIT-M tier-2 compilation triggers
        # and verify every single result matches exact Python semantics.
        for case in cases:
            args, expected = case[:-1], case[-1]
            for _ in range(30):
                self.assertEqual(fn(*args), expected)

    def test_enumerate_all_sequence_types(self):
        self._warm_and_check(_viter_enum_basic, [
            ([], []),
            ([10], [(0, 10)]),
            ([10, 20, 30], [(0, 10), (1, 20), (2, 30)]),
            ((1.5, "a", None), [(0, 1.5), (1, "a"), (2, None)]),
            ("", []),
            ("abc", [(0, "a"), (1, "b"), (2, "c")]),
            ("héllo🚀", [(0, "h"), (1, "é"), (2, "l"), (3, "l"), (4, "o"), (5, "🚀")]),
            (range(0), []),
            (range(5), [(0, 0), (1, 1), (2, 2), (3, 3), (4, 4)]),
            (range(10, 2, -3), [(0, 10), (1, 7), (2, 4)]),
            (range(1 << 70, (1 << 70) + 3), [(0, 1 << 70), (1, (1 << 70) + 1), (2, (1 << 70) + 2)]),
        ])
        # Generator fallback
        for _ in range(25):
            self.assertEqual(_viter_enum_basic(x * 2 for x in range(4)), [(0, 0), (1, 2), (2, 4), (3, 6)])

    def test_enumerate_start_and_overflow(self):
        self._warm_and_check(_viter_enum_const_start, [
            ([], []),
            (["a", "b"], [(10, "a"), (11, "b")]),
            ((1, 2, 3), [(10, 1), (11, 2), (12, 3)]),
            ("xy", [(10, "x"), (11, "y")]),
            (range(3), [(10, 0), (11, 1), (12, 2)]),
        ])
        near_max = (1 << 50) - 2
        self._warm_and_check(_viter_enum_var_start, [
            (["a", "b", "c"], -5, [(-5, "a"), (-4, "b"), (-3, "c")]),
            (["a", "b", "c", "d"], near_max, [
                (near_max, "a"),
                (near_max + 1, "b"),
                (near_max + 2, "c"),
                (near_max + 3, "d"),
            ]),
            (["a", "b"], 1 << 70, [(1 << 70, "a"), ((1 << 70) + 1, "b")]),
        ])

    def test_zip2_all_combinations(self):
        self._warm_and_check(_viter_zip2_unpack, [
            ([], [], []),
            ([1, 2, 3], [], []),
            ([], [1, 2, 3], []),
            ([1, 2], [10, 20, 30], [(1, 10), (2, 20)]),
            ([1, 2, 3], (10, 20), [(1, 10), (2, 20)]),
            ("abcd", range(3), [("a", 0), ("b", 1), ("c", 2)]),
            ("hé", [1, 2, 3], [("h", 1), ("é", 2)]),
            (range(5, 0, -2), (100, 200, 300, 400), [(5, 100), (3, 200), (1, 300)]),
        ])
        self._warm_and_check(_viter_zip2_packed, [
            ([1, 2, 3], ["a", "b"], [(1, "a"), (2, "b")]),
            ((1.5, 2.5), (3.5, 4.5), [(1.5, 3.5), (2.5, 4.5)]),
        ])
        self._warm_and_check(_viter_zip2_same_dst, [
            ([1, 2, 3], [10, 20, 30], 30),
            ([], [10], None),
        ])

    def test_zip_strict(self):
        for _ in range(30):
            self.assertEqual(_viter_zip2_strict([1, 2], [3, 4]), [(1, 3), (2, 4)])
        with self.assertRaises(ValueError):
            _viter_zip2_strict([1, 2], [3, 4, 5])
        with self.assertRaises(ValueError):
            _viter_zip2_strict([1, 2, 3], [4, 5])

    def test_adj_zip_and_enum_adj_zip(self):
        self._warm_and_check(_viter_adj_zip_counts, [
            ([], {}),
            (["a"], {}),
            (["a", "b"], {("a", "b"): 1}),
            (["a", "b", "a", "b"], {("a", "b"): 2, ("b", "a"): 1}),
            (("x", "y", "z"), {("x", "y"): 1, ("y", "z"): 1}),
            ("ababa", {("a", "b"): 2, ("b", "a"): 2}),
            ("héhé", {("h", "é"): 2, ("é", "h"): 1}),
            (range(4), {(0, 1): 1, (1, 2): 1, (2, 3): 1}),
        ])
        self._warm_and_check(_viter_adj_zip_unpack, [
            ([], []),
            ([1], []),
            ([1, 2], [(1, 2)]),
            ([1, 2, 3, 4], [(1, 2), (2, 3), (3, 4)]),
            ((10, 20, 30), [(10, 20), (20, 30)]),
            ("abcd", [("a", "b"), ("b", "c"), ("c", "d")]),
        ])
        self._warm_and_check(_viter_enum_adj_zip, [
            ([], None),
            (["a"], None),
            (["a", "b"], (0, "a", "b")),
            (["a", "b", "c", "d"], (2, "c", "d")),
            (("x", "y", "z"), (1, "y", "z")),
        ])
        self._warm_and_check(_viter_enum_adj_zip_all, [
            ([], []),
            ([1], []),
            ([1, 2], [(0, (1, 2))]),
            ([1, 2, 3, 4], [(0, (1, 2)), (1, (2, 3)), (2, (3, 4))]),
        ])

    def test_slice_iter(self):
        self._warm_and_check(_viter_slice_1_to_end, [
            ([], []),
            ([1], []),
            ([1, 2, 3], [2, 3]),
            ((10, 20, 30), [20, 30]),
            ("abcd", ["b", "c", "d"]),
            ("héllo", ["é", "l", "l", "o"]),
            (range(5), [1, 2, 3, 4]),
        ])
        self._warm_and_check(_viter_slice_bounds, [
            ([0, 1, 2, 3, 4], 1, 4, [1, 2, 3]),
            ([0, 1, 2, 3, 4], -3, -1, [2, 3]),
            ([0, 1, 2, 3, 4], 3, 1, []),
            ([0, 1, 2, 3, 4], -100, 100, [0, 1, 2, 3, 4]),
            ((10, 20, 30, 40), 1, -1, [20, 30]),
            ("abcdef", 2, 5, ["c", "d", "e"]),
        ])

    def test_mid_loop_mutation_semantics(self):
        # enumerate & zip MUST observe list mutation dynamically
        for _ in range(30):
            lst = [1, 2, 3]
            self.assertEqual(_viter_enum_mutate(lst), [(0, 1), (1, 2), (2, 3), (3, 99)])
            a = [1, 2, 3, 4]
            b = [10, 20, 30, 40]
            self.assertEqual(_viter_zip_mutate(a, b), [(1, 10), (2, 20)])

        # adj_zip, enum_adj_zip, slice_iter MUST preserve slice snapshot semantics
        # (including len==2, len>=3 shared, and len>=3 unique!)
        for _ in range(30):
            for n in (0, 1, 2, 3, 5):
                src = list(range(n))
                expected = list(zip(src[:-1], src[1:]))
                self.assertEqual(_viter_adj_zip_mutate(src), expected)
                self.assertEqual(_viter_adj_zip_mutate_unique(n), expected)

                src2 = list(range(n))
                expected2 = list(enumerate(zip(src2[:-1], src2[1:])))
                self.assertEqual(_viter_enum_adj_zip_mutate(src2), expected2)

                src3 = list(range(n))
                expected3 = list(src3[1:])
                self.assertEqual(_viter_slice_mutate(src3), expected3)

    def test_shadowed_globals_and_builtins(self):
        # 1. Shadowing in module globals AFTER JIT compilation
        ns = {}
        exec(
            "def f_enum(s):\n"
            "    return [(i, x) for i, x in enumerate(s)]\n"
            "def f_zip(a, b):\n"
            "    return [(x, y) for x, y in zip(a, b)]\n"
            "def f_adj(s):\n"
            "    return [p for p in zip(s[:-1], s[1:])]\n",
            ns,
        )
        f_enum, f_zip, f_adj = ns["f_enum"], ns["f_zip"], ns["f_adj"]
        for _ in range(35):
            self.assertEqual(f_enum([10, 20]), [(0, 10), (1, 20)])
            self.assertEqual(f_zip([1, 2], [3, 4]), [(1, 3), (2, 4)])
            self.assertEqual(f_adj([1, 2, 3]), [(1, 2), (2, 3)])

        # Now shadow globals!
        ns["enumerate"] = lambda seq: [(999, x) for x in seq]
        ns["zip"] = lambda a, b: [("shadowed", (a, b))]
        self.assertEqual(f_enum([10, 20]), [(999, 10), (999, 20)])
        self.assertEqual(f_zip([1, 2], [3, 4]), [("shadowed", ([1, 2], [3, 4]))])
        self.assertEqual(f_adj([1, 2, 3]), [("shadowed", ([1, 2], [2, 3]))])

        # Delete shadows -> back to builtin behavior
        del ns["enumerate"]
        del ns["zip"]
        self.assertEqual(f_enum([10, 20]), [(0, 10), (1, 20)])
        self.assertEqual(f_zip([1, 2], [3, 4]), [(1, 3), (2, 4)])
        self.assertEqual(f_adj([1, 2, 3]), [(1, 2), (2, 3)])

        # 2. Shadowing in builtins AFTER JIT compilation
        orig_zip = builtins.zip
        orig_enum = builtins.enumerate
        try:
            builtins.zip = lambda a, b: [("b_zip", (len(a), len(b)))]
            builtins.enumerate = lambda s: [("b_enum", len(s))]
            self.assertEqual(f_enum([10, 20]), [("b_enum", 2)])
            self.assertEqual(f_zip([1, 2], [3, 4]), [("b_zip", (2, 2))])
            self.assertEqual(f_adj([1, 2, 3]), [("b_zip", (2, 2))])
        finally:
            builtins.zip = orig_zip
            builtins.enumerate = orig_enum

        self.assertEqual(f_enum([10, 20]), [(0, 10), (1, 20)])
        self.assertEqual(f_zip([1, 2], [3, 4]), [(1, 3), (2, 4)])

    def test_control_flow_exceptions_deopt_nested_and_trace(self):
        for _ in range(30):
            self.assertEqual(
                _viter_break_continue_return([1, -1, 2, 5, 9], 5),
                ("done", [(0, 1), (2, 2)]),
            )
            self.assertEqual(
                _viter_break_continue_return([1, -99, 2], 5),
                ("early", 1, [(0, 1)]),
            )
            self.assertEqual(_viter_exception_in_loop([1, 2, 4]), [100, 50, 25])
            with self.assertRaisesRegex(ValueError, "zero at 2"):
                _viter_exception_in_loop([1, 2, 0, 4])

            # Side exit / deopt mid-loop
            self.assertEqual(_viter_deopt_mid_loop([1, 2, 3, 4, 5], 2), 15.5)

            # Nested virtual-iter loops
            rows = [[1, 2, 3], [4, 5], [6], [7, 8, 9, 10]]
            expected = sum(
                r + a + b
                for r, row in enumerate(rows)
                for a, b in zip(row[:-1], row[1:])
            )
            self.assertEqual(_viter_nested(rows), expected)

        # Eval-breaker / tracing mid-loop materialization
        seq = list(range(200))
        expected = sum(i + a + b for i, (a, b) in enumerate(zip(seq[:-1], seq[1:])))
        for _ in range(30):
            self.assertEqual(_viter_eval_breaker_loop(seq), expected)

        traced_lines = []

        def tracer(frame, event, arg):
            if event == "line":
                traced_lines.append(frame.f_lineno)
            return tracer

        sys.settrace(tracer)
        try:
            res = _viter_eval_breaker_loop(seq[:10])
        finally:
            sys.settrace(None)
        expected_10 = sum(i + a + b for i, (a, b) in enumerate(zip(seq[:9], seq[1:10])))
        self.assertEqual(res, expected_10)
        self.assertGreater(len(traced_lines), 5)

    def test_refcount_stability(self):
        a = [f"s_{i}" for i in range(10)]
        b = [f"t_{i}" for i in range(6)]
        rc_a0 = sys.getrefcount(a[0])
        rc_a9 = sys.getrefcount(a[9])
        rc_b0 = sys.getrefcount(b[0])
        rc_a = sys.getrefcount(a)
        rc_b = sys.getrefcount(b)

        for _ in range(40):
            _viter_enum_basic(a)
            _viter_zip2_unpack(a, b)
            _viter_zip2_unpack(b, a)
            _viter_adj_zip_counts(a)
            _viter_enum_adj_zip(a)
            _viter_slice_1_to_end(a)

        self.assertEqual(sys.getrefcount(a[0]), rc_a0)
        self.assertEqual(sys.getrefcount(a[9]), rc_a9)
        self.assertEqual(sys.getrefcount(b[0]), rc_b0)
        self.assertEqual(sys.getrefcount(a), rc_a)
        self.assertEqual(sys.getrefcount(b), rc_b)


if __name__ == "__main__":
    unittest.main()
