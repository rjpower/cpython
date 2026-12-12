"""Soundness regression tests for Method JIT optimizer, PEA, and typed close."""

import gc
import textwrap
import unittest
from test.support import script_helper

import sys

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


def run_code(code, *, jit="on", trace="off", extra_args=()):
    args = [*extra_args, "-c", textwrap.dedent(code)]
    res = script_helper.assert_python_ok(
        *args,
        PYTHON_JIT=jit,
        PYTHON_TRACE=trace,
        __isolated=False,
    )
    return res.out.decode().strip(), res.err.decode()


@unittest.skipUnless(AVAILABLE, "the JIT is not available")
class TestMethodJitOptSoundness(unittest.TestCase):

    def test_heap_cse_invalidated_by_list_slot1_store(self):
        """P0-1: mem.Store64 at offset 8 (ob_item[1]) must invalidate heap CSE
        and must not poison st->rtp with non-type constants."""
        code = """
            def mutate_list_const(a, b):
                x = a[1]
                b[1] = 999
                y = a[1]
                b[1] = None
                z = a[1]
                b[1] = "fresh_" + str(x)
                w = a[1]
                return (x, y, z, w)

            def mutate_list_dynamic(a, b, v):
                x = a[1]
                b[1] = v
                y = a[1]
                return x, y

            for i in range(1200):
                lst = [10, i, 30]
                x, y, z, w = mutate_list_const(lst, lst)
                assert x == i, (i, x)
                assert y == 999, (i, y)
                assert z is None, (i, z)
                assert w == f"fresh_{i}", (i, w)

                lst2 = [1, i, 3]
                p, q = mutate_list_dynamic(lst2, lst2, i + 7)
                assert p == i and q == i + 7, (i, p, q)
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_heap_cse_invalidated_by_inline_values_slot1_store(self):
        """P0-1: inline-values slot 1 store (offset +8) must invalidate heap CSE
        on aliased instances and preserve exact type facts."""
        code = """
            class Box:
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            def swap_slot1_const(x, y):
                before = x.b
                y.b = 42
                mid = x.b
                y.b = None
                after = x.b
                y.b = "val_" + str(before)
                final = x.b
                return before, mid, after, final

            def swap_slot1_dyn(x, y, v):
                before = x.b
                y.b = v
                after = x.b
                return before, after

            for i in range(1200):
                b = Box(0, i)
                r0, r1, r2, r3 = swap_slot1_const(b, b)
                assert r0 == i, (i, r0)
                assert r1 == 42, (i, r1)
                assert r2 is None, (i, r2)
                assert r3 == f"val_{i}", (i, r3)

                b2 = Box(1, i)
                p, q = swap_slot1_dyn(b2, b2, i * 3 + 1)
                assert p == i and q == i * 3 + 1, (i, p, q)
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_pea_typed_close_bitmask_and_finalizer_drain(self):
        """P1-1: own.Close bitmask checks in PEA must handle typed close hints
        combined with _PyJIT_CLOSE_NODRAIN without dropping drain guards or
        leaking container type hints onto element closes."""
        code = """
            class Tracker:
                destroyed = 0
                def __del__(self):
                    Tracker.destroyed += 1

            def work(n, trigger_del):
                s = "abc_" + str(n)
                t = (n, n + 1)
                # Sunk temporary tuple/list alongside typed str/tuple closes
                pair = (s, t)
                lst = [Tracker() if trigger_del else n, s]
                a = pair[0]
                b = pair[1][1]
                k = len(lst)
                # Trigger close of lst holding Tracker while s/t have typed close hints
                lst = None
                return len(a) + b + k

            total = 0
            for i in range(1200):
                total += work(i, (i % 50) == 0)
            assert Tracker.destroyed == 24, Tracker.destroyed
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_pea_ob_size_rep_preservation(self):
        """P1-4: PEA folding of mem.Load64(obj, ob_size) preserves rep."""
        code = """
            def f_tuple(a, b, c):
                t = (a, b, c)
                n = len(t)
                if n == 3:
                    return t[0] + t[1] + t[2] + n
                return -1

            def f_list(a, b):
                xs = [a, b]
                n = len(xs)
                if n == 2:
                    return xs[0] + xs[1] + n
                return -1

            for i in range(1200):
                assert f_tuple(i, i + 1, i + 2) == 3 * i + 6
                assert f_list(i, i + 5) == 2 * i + 7
            print("OK")
        """
        for jit in ("on", "always"):
            out, _ = run_code(code, jit=jit, trace="off")
            self.assertEqual(out, "OK")

    def test_typed_close_freelist_tuples_and_unicode(self):
        """Verify typed close freelist stubs across 1/2/3-tuples, aliased elements,
        subclasses, short/medium ASCII strings, and finalizers."""
        code = """
            class MyTuple(tuple):
                pass

            class MyStr(str):
                pass

            class Fin:
                hits = 0
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    Fin.hits += 1

            def make_and_drop(i):
                o1 = [i]
                o2 = [i + 1]
                o3 = [i + 2]
                # 1-tuple, 2-tuple, 3-tuple with distinct & aliased objects
                t1 = (o1,)
                t2 = (o1, o2)
                t2_same = (o1, o1)
                t3 = (o1, o2, o3)
                t3_ab = (o1, o1, o2)
                t3_bc = (o1, o2, o2)
                t3_ac = (o1, o2, o1)
                t3_all = (o1, o1, o1)
                # 1/2/3-tuples with uncounted elements
                u1 = (i,)
                u2 = (i, i + 1)
                u3 = (i, i + 1, i + 2)
                # 1/2/3-tuples whose elements die with the tuple (refcnt == 1)
                d1 = (Fin(1),)
                d2 = (Fin(2), Fin(3))
                d3 = (Fin(4), Fin(5), Fin(6))
                # Short 48B (len <= 15) and 64B (len 16..31) ASCII strings
                s48 = "k" + str(i)
                s64 = "prefix_0123456789_" + str(i)
                sbig = "x" * 50 + str(i)
                res = (
                    t1[0][0] + t2[1][0] + t2_same[0][0]
                    + t3[2][0] + t3_ab[1][0] + t3_bc[2][0]
                    + t3_ac[2][0] + t3_all[2][0]
                    + u1[0] + u2[1] + u3[2]
                    + d1[0].v + d2[1].v + d3[2].v
                    + len(s48) + len(s64) + len(sbig)
                )
                return res

            for i in range(1000):
                _ = make_and_drop(i)
            assert Fin.hits == 6000, Fin.hits

            # Subclasses must not be mis-recycled into exact-type freelists
            for i in range(600):
                mt = MyTuple((i, i + 1))
                ms = MyStr("s" + str(i))
                assert type(mt) is MyTuple
                assert type(ms) is MyStr
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_unboxed_dict_items_unpack2(self):
        """Unboxed ForIter.DictItems + Unpack(2): combined unicode (mortal +
        immortal keys), combined general keys, deleted holes, empty dicts,
        split-table __dict__, aliased targets, finalizers, and RuntimeError."""
        code = """
            class Box:
                def __init__(self, a, b, c):
                    self.a = a
                    self.b = b
                    self.c = c

            class Fin:
                hits = 0
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    Fin.hits += 1

            def sum_items(d):
                total = 0
                keys = 0
                for k, v in d.items():
                    keys += len(k) if isinstance(k, str) else int(k)
                    total += v.v if isinstance(v, Fin) else v
                return keys, total

            def alias_items(d):
                last = None
                for x, x in d.items():
                    last = x
                return last

            def mutate_size(d):
                for k, v in d.items():
                    d["__extra__"] = v
                return k

            def mutate_keys(d):
                first = True
                for k, v in d.items():
                    if first:
                        del d[k]
                        d["__replacement__"] = v
                        first = False

            # Combined-Unicode (immortal literals + freshly-allocated mortal keys)
            d_uni = {"": 1, "a": 2, "bc": 3}
            for i in range(12):
                d_uni[f"dyn_{i}"] = i + 10
            # Delete several keys to introduce holes
            for i in (1, 3, 5, 7, 9):
                del d_uni[f"dyn_{i}"]

            # Combined-General (int/tuple keys -> 24-byte PyDictKeyEntry)
            d_gen = {i: i * 3 for i in range(15)}
            for i in range(0, 15, 3):
                del d_gen[i]

            # Empty dict
            d_empty = {}

            # Split-table __dict__
            b = Box(10, 20, 30)

            exp_uni = (sum(len(k) for k in d_uni), sum(d_uni.values()))
            exp_gen = (sum(d_gen.keys()), sum(d_gen.values()))
            exp_box = (3, 60)

            for i in range(600):
                assert sum_items(d_uni) == exp_uni
                assert sum_items(d_gen) == exp_gen
                assert sum_items(d_empty) == (0, 0)
                assert sum_items(b.__dict__) == exp_box
                assert alias_items(d_uni) == 21
                assert alias_items(d_empty) is None

                # Finalizer ownership across iterations
                if i % 20 == 0:
                    df = {f"k{j}": Fin(j) for j in range(4)}
                    assert sum_items(df) == (8, 6)
                    del df

            assert Fin.hits == 120, Fin.hits

            # Mutation during iteration must still raise RuntimeError
            for i in range(200):
                dm1 = {"a": 1, "b": 2}
                try:
                    mutate_size(dm1)
                    assert False, "expected RuntimeError on size change"
                except RuntimeError:
                    pass

                dm2 = {"a": 1, "b": 2}
                try:
                    mutate_keys(dm2)
                    assert False, "expected RuntimeError on keys change"
                except RuntimeError:
                    pass

            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_direct_dealloc_ref_tracer_and_deep_trashcan(self):
        """Direct r12 tp_dealloc bypass and unicode freelist stub must honor
        PyRefTracer and safely handle deep GC trashcan deallocation."""
        code = """
            import _testcapi

            def alloc_churn(n):
                acc = 0
                for i in range(n):
                    s1 = "x" + str(i)
                    s2 = "medium_string_0123456_" + str(i)
                    s3 = "long_" * 15 + str(i)
                    t = (s1, s2)
                    lst = [i, s3]
                    d = {s1: i}
                    acc += len(t) + len(lst) + len(d)
                return acc

            # Warm up JIT before enabling ref_tracer
            assert alloc_churn(400) == 2000
            _testcapi.start_counting_list_destroys()
            try:
                assert alloc_churn(200) == 1000
            finally:
                destroyed = _testcapi.stop_counting_list_destroys()
            assert destroyed >= 200, destroyed

            # Deeply nested container chain exercises trashcan / delete_later
            def build_and_drop_deep(depth):
                node = None
                for i in range(depth):
                    node = [node, i]
                node = None
                return depth

            for _ in range(5):
                assert build_and_drop_deep(3000) == 3000
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_inline_hot_retire_fixed_many_locals(self):
        """Lean inline RetireFixed for functions with 17..24 live locals,
        mixed counted/uncounted slots, finalizers, and chunk boundaries."""
        code = """
            class Fin:
                hits = 0
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    Fin.hits += 1

            def wide_frame(n, depth):
                a0 = n + 1
                a1 = n + 2
                a2 = n + 3
                a3 = "s" + str(n)
                a4 = "t" + str(n + 1)
                a5 = (a0, a1)
                a6 = (a2, a3)
                a7 = [a0, a4]
                a8 = Fin(a0)
                a9 = None
                a10 = True
                a11 = n * 2
                a12 = n * 3
                a13 = "u" + str(n + 2)
                a14 = (a3, a13)
                a15 = [a5, a6]
                a16 = a11 + a12
                a17 = "v" + str(a16)
                a18 = (a17, a14)
                a19 = len(a7) + len(a15) + len(a18) + a8.v
                if depth > 0:
                    return a19 + wide_frame(n + 1, depth - 1)
                return a19

            def make_closure_wide(bias):
                def inner(n):
                    b0 = n + bias
                    b1 = "a" + str(b0)
                    b2 = "b" + str(b0 + 1)
                    b3 = (b0, b1)
                    b4 = (b1, b2)
                    b5 = [b3, b4]
                    b6 = n + 1
                    b7 = n + 2
                    b8 = n + 3
                    b9 = n + 4
                    b10 = n + 5
                    b11 = "c" + str(b6)
                    b12 = "d" + str(b7)
                    b13 = (b11, b12)
                    b14 = Fin(b0)
                    b15 = None
                    b16 = False
                    b17 = len(b5) + len(b13) + b14.v + b8 + b9 + b10
                    return b17
                return inner

            cl = make_closure_wide(7)
            total = 0
            for i in range(400):
                # Depth 12 crosses datastack chunk boundaries
                total += wide_frame(i, 12 if (i % 40 == 0) else 0)
                total += cl(i)
            # 400 base + 10 * 12 recursive + 400 closure = 920 Fin objects
            assert Fin.hits == 920, Fin.hits
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_cross_block_rc_cancel_multi_temp_and_cases(self):
        """Cross-block RC elimination across sibling temp retires, diamond
        blocks, and non-releasing CASES/branch terminators."""
        code = """
            class Tag:
                hits = 0
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    Tag.hits += 1

            def multi_temp_branch(a, b, flag, d):
                # Multiple temporaries live across branch + sibling closes
                x = a
                y = b
                s = "k" + str(x.v)
                t = (x, y)
                if s in d:
                    res = d[s] + len(t) + y.v
                elif flag:
                    res = x.v + y.v + len(s)
                else:
                    res = y.v * 2 + len(t)
                return res

            d = {"k0": 100, "k2": 200, "k4": 300}
            acc = 0
            for i in range(1000):
                ta = Tag(i % 6)
                tb = Tag(i % 5)
                acc += multi_temp_branch(ta, tb, (i & 1) == 0, d)
            del ta, tb
            assert Tag.hits == 2000, Tag.hits
            assert acc > 0
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_inline_retire_intra_block_overwrite_and_osr_soundness(self):
        """Regression test for Hydrogen #13 P0-1a/P0-1b: inline RetireFixed
        must use facts valid at own.RetireFixed (not stale block-entry in_f),
        and must propagate no_ext_entry across intermediate blocks."""
        code = """
            class Fin:
                hits = 0
                def __init__(self, v):
                    self.v = v
                def __del__(self):
                    Fin.hits += 1

            # P0-1a minimal repro: tuple exact_tp in in_f overwritten by list
            def tuple_overwritten_by_list(a, b, cond):
                x = (a, b)
                if cond:
                    x = [1, a, b]
                    return 0
                return len(x)

            # P0-1a str variant: unicode exact_tp in in_f overwritten by list
            def str_overwritten_by_list(a, cond):
                s = "prefix_" + str(a)
                if cond:
                    s = [a, a + 1]
                    return 0
                return len(s)

            # P0-1a uncounted variant: int overwritten by counted Fin in return block
            def int_overwritten_by_counted(a, cond):
                x = a + 1
                if cond:
                    x = Fin(a)
                    return 0
                return x

            # P0-1b loop / OSR variant: producer_dom -> loop/intermediate -> return
            def loop_osr_tuple_then_return(n, flip):
                x = (n, n + 1)
                acc = 0
                for i in range(n):
                    acc += i
                    if flip and i == n - 1:
                        x = [acc, i]
                if acc >= 0:
                    return acc + len(x)
                return -1

            def loop_osr_str_then_return(n, flip):
                s = "v_" + str(n)
                acc = 0
                for i in range(n):
                    acc += i
                    if flip and i == n - 1:
                        s = [acc, i]
                return acc + len(s)

            for i in range(2000):
                cond = (i & 1) == 0
                assert tuple_overwritten_by_list(i, i + 1, cond) == (0 if cond else 2)
                assert str_overwritten_by_list(i, cond) == (0 if cond else len("prefix_" + str(i)))
                assert int_overwritten_by_counted(i, cond) == (0 if cond else i + 1)

            assert Fin.hits == 1000, Fin.hits

            for i in range(400):
                n = 10 + (i % 5)
                flip = (i % 3) == 0
                expected = (n * (n - 1)) // 2 + 2
                assert loop_osr_tuple_then_return(n, flip) == expected
                expected_s = (n * (n - 1)) // 2 + (2 if flip else len("v_" + str(n)))
                assert loop_osr_str_then_return(n, flip) == expected_s
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_dict_fast_borrow_pure_leaf_tuple_keys(self):
        """Pure-leaf tuple lookup in _PyDict_TryGetFastBorrow must match full
        Python dict equality/hashing across subclasses, floats, and re.sub."""
        code = """
            import collections
            import re
            import _testinternalcapi

            class MyInt(int):
                eq_calls = 0
                def __eq__(self, other):
                    MyInt.eq_calls += 1
                    return super().__eq__(other)
                def __hash__(self):
                    return super().__hash__()

            class CollideWithTuple:
                def __init__(self, target):
                    self.target = target
                def __hash__(self):
                    return hash(self.target)
                def __eq__(self, other):
                    return other == self.target

            NT = collections.namedtuple("NT", "a b c")

            d_leaf = {
                (str, "abc", 0): 10,
                (str, "def", None): 20,
                (int, "ghi", False): 30,
                (str, "flt", 1.0): 40,
                (str, "big", 10**40): 50,
            }
            mi = MyInt(7)
            d_sub = {(str, "mi", mi): 60}
            d_nt = {NT(str, "nt", 1): 70}
            d_col = {CollideWithTuple((str, "col", 2)): 80}

            def probe(d, t, s, k):
                return d[(t, s, k)]

            for i in range(600):
                assert probe(d_leaf, str, "abc", 0) == 10
                assert probe(d_leaf, str, "abc", False) == 10
                assert probe(d_leaf, str, "abc", re._zero_sentinel) == 10
                assert probe(d_leaf, str, "def", None) == 20
                assert probe(d_leaf, int, "ghi", 0) == 30
                assert probe(d_leaf, str, "flt", 1) == 40
                assert probe(d_leaf, str, "big", 10**40) == 50
                assert probe(d_sub, str, "mi", 7) == 60
                assert probe(d_nt, str, "nt", 1) == 70
                assert probe(d_col, str, "col", 2) == 80

            assert MyInt.eq_calls >= 600, MyInt.eq_calls

            # Verify re.sub hits _cache2 without per-call interpret bailout
            for _ in range(1500):
                assert re.sub(r"([&<>])", "_", "a&b") == "a_b"
            s0 = _testinternalcapi.jit_stats()["exits"]["interpret"]
            for _ in range(200):
                assert re.sub(r"([&<>])", "_", "a&b") == "a_b"
            s1 = _testinternalcapi.jit_stats()["exits"]["interpret"]
            assert s1 - s0 < 5, f"unexpected interpret exits in re.sub: {s1 - s0}"
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_foriter_dict_keys_values_inline(self):
        """Inline ForIter.Slot DictKeys/DictValues fast path must preserve exact
        semantics across unicode/general/split/tombstone dicts and mutation errors."""
        code = """
            import gc

            class Holder:
                def __init__(self, a, b, c):
                    self.a = a
                    self.b = b
                    self.c = c

            class TrackedDict(dict):
                closed = 0
                def __del__(self):
                    TrackedDict.closed += 1

            def sum_keys(d):
                total = 0
                for k in d:
                    total += len(k) if isinstance(k, str) else k
                return total

            def sum_vals(d):
                total = 0
                for v in d.values():
                    total += v
                return total

            def mutate_size(d):
                for k in d:
                    d["__extra__"] = 1

            def mutate_key_swap(d):
                for k in d:
                    del d[k]
                    d[k + "_new"] = 1

            d_uni = {f"k{i}": i for i in range(40)}
            d_gen = {i: i * 3 for i in range(40)}
            d_tomb = {i: i * 2 for i in range(40)}
            for i in range(0, 40, 3):
                del d_tomb[i]
            h = Holder(10, 20, 30)
            d_split = h.__dict__

            for _ in range(300):
                assert sum_keys(d_uni) == sum(len(k) for k in d_uni)
                assert sum_keys(d_gen) == sum(d_gen)
                assert sum_keys(d_tomb) == sum(d_tomb)
                assert sum_keys(d_split) == 3
                assert sum_keys({}) == 0
                assert sum_vals(d_uni) == sum(d_uni.values())
                assert sum_vals(d_gen) == sum(d_gen.values())
                assert sum_vals(d_tomb) == sum(d_tomb.values())
                assert sum_vals(d_split) == 60
                assert sum_vals({}) == 0

            # Non-dict ForIter.Slot fallback (set, reversed)
            assert sum_keys({1, 2, 3, 4}) == 10
            assert sum_keys(reversed([1, 2, 3])) == 6

            # Dict subclass finalizer on exhaustion
            TrackedDict.closed = 0
            for _ in range(20):
                assert sum_vals(TrackedDict(a=1, b=2)) == 3
            gc.collect()
            assert TrackedDict.closed == 20, TrackedDict.closed

            # Exact RuntimeError on size change and key-swap
            for _ in range(20):
                try:
                    mutate_size({"a": 1, "b": 2})
                    assert False
                except RuntimeError as e:
                    assert "size" in str(e)
                try:
                    mutate_key_swap({"a": 1, "b": 2})
                    assert False
                except RuntimeError as e:
                    assert "changed" in str(e)
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_foriter_list_tuple_unpack2_fusion(self):
        """Fused ForIter.List/Tuple + Unpack.Tuple(2) must preserve fallback,
        target aliasing, container mutation in __del__, and exact ValueError."""
        code = """
            def sum_pairs_list(pairs):
                total = 0
                for a, b in pairs:
                    total += a * 2 + b
                return total

            def sum_pairs_tuple(pairs):
                total = 0
                for a, b in pairs:
                    total += a * 2 + b
                return total

            def alias_targets(pairs):
                out = []
                for a, a in pairs:
                    out.append(a)
                return out

            pairs_l = [(i, i + 1) for i in range(40)]
            pairs_t = tuple(pairs_l)
            expected = sum(a * 2 + b for a, b in pairs_l)

            for _ in range(300):
                assert sum_pairs_list(pairs_l) == expected
                assert sum_pairs_tuple(pairs_t) == expected
                assert sum_pairs_list([]) == 0
                assert sum_pairs_tuple(()) == 0
                assert alias_targets([(1, 2), (3, 4)]) == [2, 4]

            # Fallback on non-2-tuple element (list element)
            assert sum_pairs_list([(1, 2), [3, 4], (5, 6)]) == 30
            assert sum_pairs_tuple(((1, 2), [3, 4], (5, 6))) == 30

            # Exact ValueError on wrong-length tuple
            for bad in ([(1, 2), (3, 4, 5)], [(1,)]):
                try:
                    sum_pairs_list(bad)
                    assert False
                except ValueError:
                    pass

            # Finalizer mutating container when overwriting loop var
            mutated = []
            class Bomb:
                def __init__(self, target):
                    self.target = target
                def __del__(self):
                    if self.target:
                        mutated.append(len(self.target))
                        self.target.clear()

            def run_bomb(pairs):
                seen = []
                for a, b in pairs:
                    seen.append(b)
                    if b == 10:
                        pairs[0] = (0, 0)
                return seen

            for _ in range(200):
                run_bomb([(0, 1), (2, 3)])
            lst = [(Bomb(None), 10), (1, 20), (2, 30)]
            lst[0][0].target = lst
            res = run_bomb(lst)
            assert res == [10, 20], res
            assert mutated == [3], mutated
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_inline_pushframe_large_and_odd_frames(self):
        """Inline frame.Allocate zeroing must zero all unwritten slots for small,
        medium, odd, and large (>12 slot) frames so GC and UnboundLocalError hold."""
        code = """
            import gc

            def make_callee(nlocals, nparams):
                params = ", ".join(f"p{i}" for i in range(nparams))
                body = [f"    if flag == -1: return l{nlocals - 1}"]
                for i in range(nlocals):
                    body.append(f"    l{i} = p0 + {i}")
                body.append("    if flag == 1: gc.collect()")
                body.append("    return " + " + ".join(f"l{i}" for i in range(nlocals)))
                src = f"def callee({params}, flag=0):\\n" + "\\n".join(body)
                ns = {"gc": gc}
                exec(src, ns)
                return ns["callee"]

            callees = [
                (make_callee(13, 1), 13, 1),
                (make_callee(14, 2), 14, 2),
                (make_callee(15, 3), 15, 3),
                (make_callee(25, 3), 25, 3),
                (make_callee(28, 7), 28, 7),
                (make_callee(41, 1), 41, 1),
            ]

            def driver(fn, nparams, flag):
                if nparams == 1:
                    return fn(5, flag)
                if nparams == 2:
                    return fn(5, 6, flag)
                if nparams == 3:
                    return fn(5, 6, 7, flag)
                return fn(5, 6, 7, 8, 9, 10, 11, flag)

            for fn, nlocals, nparams in callees:
                want = sum(5 + i for i in range(nlocals))
                for _ in range(250):
                    assert driver(fn, nparams, 0) == want
                assert driver(fn, nparams, 1) == want
                try:
                    driver(fn, nparams, -1)
                    assert False, f"expected UnboundLocalError for nlocals={nlocals}"
                except UnboundLocalError:
                    pass
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_inline_deque_append_fast_path(self):
        """Inline deque.append fast path must handle block growth (>64 items),
        maxlen trimming, subclasses, and iterator mutation state checks."""
        code = """
            import collections

            class MyDeque(collections.deque):
                pass

            def fill_unbounded(n):
                d = collections.deque()
                for i in range(n):
                    d.append(i)
                return d

            def fill_into(d, n):
                for i in range(n):
                    d.append(i)
                return d

            for _ in range(200):
                assert list(fill_unbounded(150)) == list(range(150))
                d_b = collections.deque(maxlen=4)
                assert list(fill_into(d_b, 20)) == [16, 17, 18, 19]
                d_z = collections.deque(maxlen=0)
                assert list(fill_into(d_z, 10)) == []
                d_s = MyDeque()
                assert list(fill_into(d_s, 10)) == list(range(10))

            # Verify state++ invalidates active deque iterators
            d = collections.deque([1, 2, 3])
            it = iter(d)
            assert next(it) == 1
            fill_into(d, 1)
            try:
                next(it)
                assert False
            except RuntimeError:
                pass
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")

    def test_inline_deque_append_spoofed_sys_modules(self):
        """Spoofing sys.modules['_collections'] or mutating _collections.deque
        must never trick the Method JIT deque.append fast path into treating an
        arbitrary class or list as a genuine dequeobject, and unloading
        _collections must not leave a dangling heap-type pointer."""
        code = """
            import collections
            import gc
            import sys
            import types

            # 1. Spoof sys.modules['_collections'] with a fake module exposing
            #    both a Python class and a C type (list) as 'deque'.
            real_mod = sys.modules["_collections"]
            try:
                fake_mod = types.ModuleType("_collections")

                class FakeDeque:
                    def __init__(self):
                        self.items = []
                    def append(self, x):
                        self.items.append(("fake", x))

                fake_mod.deque = FakeDeque
                sys.modules["_collections"] = fake_mod

                def push_fake(d, n):
                    for i in range(n):
                        d.append(i)
                    return d

                fd = FakeDeque()
                for _ in range(300):
                    fd.items.clear()
                    push_fake(fd, 10)
                    assert fd.items == [("fake", i) for i in range(10)]

                # Also spoof with built-in list (C METH_O append descriptor).
                fake_mod.deque = list

                def push_list(d, n):
                    for i in range(n):
                        d.append(i)
                    return d

                for _ in range(300):
                    lst = []
                    push_list(lst, 10)
                    assert lst == list(range(10))
            finally:
                sys.modules["_collections"] = real_mod

            # 2. Mutate the real _collections module's 'deque' attribute while
            #    keeping the genuine module in sys.modules: the JIT reads
            #    collections_state->deque_type (not module __dict__), so real
            #    deques still work and FakeDeque still runs its own append.
            real_deque = real_mod.deque
            try:
                class FakeDeque2:
                    def __init__(self):
                        self.log = []
                    def append(self, x):
                        self.log.append(x * 2)

                real_mod.deque = FakeDeque2

                def push_any(d, n):
                    for i in range(n):
                        d.append(i)
                    return d

                for _ in range(300):
                    rd = real_deque()
                    push_any(rd, 10)
                    assert list(rd) == list(range(10))
                fd2 = FakeDeque2()
                push_any(fd2, 5)
                assert fd2.log == [0, 2, 4, 6, 8]
            finally:
                real_mod.deque = real_deque

            # 3. Compile a hot genuine deque.append function, then remove
            #    _collections from sys.modules and GC; calling the compiled
            #    function afterwards must stay safe for both deques and others.
            def hot_push(d, n):
                for i in range(n):
                    d.append(i)
                return d

            for _ in range(300):
                d = collections.deque()
                hot_push(d, 20)
                assert list(d) == list(range(20))

            del sys.modules["_collections"]
            gc.collect()
            try:
                d2 = collections.deque()
                hot_push(d2, 20)
                assert list(d2) == list(range(20))
                lst2 = []
                hot_push(lst2, 5)
                assert lst2 == [0, 1, 2, 3, 4]
            finally:
                sys.modules["_collections"] = real_mod
            print("OK")
        """
        for jit in ("on", "always"):
            for trace in ("off", "on"):
                out, _ = run_code(code, jit=jit, trace=trace)
                self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()
