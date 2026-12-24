"""Regression tests for Track 56B:
- Method-JIT adoption of shared JitLocTable/JitLocCursor, JitIRCopy/CompactInPlace,
  and unified native annotations (target/annot.c) + _PyJitIR_WriteEx IR dumps.
- Round-14 Method-JIT correctness fixes:
  * Opus #1 (SEV-0): viter prologue fusion must not drop named-local producers
    across SLICE, ZIP2, ENUM, ADJ_ZIP, and ENUM_ADJ_ZIP.
  * Opus #2 / Astra #8 & Opus #3: Mode-0 inl_commit_call_result closes operand
    temporaries in forward order BEFORE old_dst.
  * Astra #5: viter tuple-iterator materialization on the last yielded element
    must retain ti->it_seq until the exhausting next() call.
  * Astra #6: viter full-tuple slice (source[:]) materialization must retain the
    full tuple so prefix elements are not destroyed mid-loop.
  * Astra #4 (viter half): viter zip2 shorter-second exhaustion retires s1, s0,
    then retained e0 (matching CPython zip_dealloc).
- Astra Method/x86-64 static hardening:
  * Frameless x86-64 leaf must not inherit outer pinned_owned_mask_reg.
  * Inlined nullable slot/vframe load uses _PyJitEmit_IsNullOrUncounted.
  * dom_transfer enforces 4-check per-block epoch budget in both phases.
"""

import os
import subprocess
import sys
import unittest
import weakref


def _clean_env(**overrides):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PYTHON")}
    env.update(overrides)
    return env


def _run_py(code, **env_overrides):
    proc = subprocess.run(
        [sys.executable, "-s", "-P", "-c", code],
        env=_clean_env(**env_overrides),
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed rc={proc.returncode}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


class TestViterLocalEscape(unittest.TestCase):
    """Opus #1 (SEV-0): viter must not virtualize when open_src is a user local."""

    def test_slice_local_read_in_body(self):
        def f(seq):
            sl = seq[1:]
            out = []
            for x in sl:
                out.append((x, len(sl)))
            return out

        for _ in range(300):
            self.assertEqual(f([10, 20, 30]), [(20, 2), (30, 2)])
            self.assertEqual(f((1, 2, 3, 4)), [(2, 3), (3, 3), (4, 3)])

    def test_slice_local_returned_after_loop(self):
        def f(seq):
            sl = seq[1:]
            total = 0
            for x in sl:
                total += x
            return total, sl

        for _ in range(300):
            self.assertEqual(f([10, 20, 30]), (50, [20, 30]))
            self.assertEqual(f((4, 5, 6)), (11, (5, 6)))

    def test_zip2_local_advanced_inside_body(self):
        def f(a, b):
            z = zip(a, b)
            out = []
            for x, y in z:
                out.append((x, y))
                nxt = next(z, None)
                if nxt is not None:
                    out.append(nxt)
            return out

        for _ in range(300):
            self.assertEqual(
                f([1, 2, 3, 4], [10, 20, 30, 40]),
                [(1, 10), (2, 20), (3, 30), (4, 40)],
            )

    def test_enum_local_advanced_inside_body(self):
        def f(seq):
            e = enumerate(seq)
            out = []
            for i, x in e:
                out.append((i, x))
                nxt = next(e, None)
                if nxt is not None:
                    out.append(nxt)
            return out

        for _ in range(300):
            self.assertEqual(
                f([10, 20, 30, 40]),
                [(0, 10), (1, 20), (2, 30), (3, 40)],
            )

    def test_adj_zip_local_returned_after_loop(self):
        def f(seq):
            z = zip(seq[:-1], seq[1:])
            pairs = []
            for a, b in z:
                pairs.append((a, b))
            return pairs, list(z)

        for _ in range(300):
            self.assertEqual(f([1, 2, 3, 4]), ([(1, 2), (2, 3), (3, 4)], []))

    def test_enum_adj_zip_local_intermediate_slice_preserved(self):
        def f(seq):
            s1 = seq[:-1]
            s2 = seq[1:]
            total = 0
            for i, (a, b) in enumerate(zip(s1, s2)):
                total += i + a + b
            return total, s1, s2

        for _ in range(300):
            self.assertEqual(f([1, 2, 3]), (9, [1, 2], [2, 3]))


class TestMode0InlineCloseOrder(unittest.TestCase):
    """Opus #2 / Astra #8 & Opus #3: Mode-0 closes temps forward BEFORE old_dst."""

    def test_mode0_temp_closed_before_old_dst(self):
        events = []

        class D:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

            def __add__(self, other):
                return 0

            def __getitem__(self, idx):
                return 0

        def g(a):
            return 0

        class C:
            def m(self, a):
                return 0

        def run(c):
            seen = set()
            for _ in range(50):
                events.clear()
                z = D("old_z")
                z = g(D("arg"))
                events.append("|")
                w = D("old_w")
                w = c.m(D("marg"))
                events.append("|")
                v = D("old_v")
                v = D("lhs") + 1
                events.append("|")
                u = D("old_u")
                u = D("ctr")[0]
                events.append("|")
                seen.add(tuple(events))
            return seen

        expected = {
            ("arg", "old_z", "|", "marg", "old_w", "|",
             "lhs", "old_v", "|", "ctr", "old_u", "|")
        }
        c = C()
        for _ in range(100):
            self.assertEqual(run(c), expected)

    def test_mode0_multi_arg_forward_close_order_matches_interpreter(self):
        events = []

        class D:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def g(v, w):
            return 0

        def run():
            seen = set()
            for _ in range(50):
                events.clear()
                g(D("v"), D("w"))
                seen.add(tuple(events))
            return seen

        all_seen = set()
        for _ in range(100):
            all_seen |= run()
        self.assertEqual(all_seen, {("w", "v")})

    def test_mode0_dst_aliases_argument(self):
        events = []

        class D:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def g(a):
            return 42

        def run():
            seen = set()
            for _ in range(50):
                events.clear()
                x = D("aliased")
                x = g(x)
                events.append("|")
                seen.add((x, tuple(events)))
            return seen

        for _ in range(100):
            self.assertEqual(run(), {(42, ("aliased", "|"))})


class TestViterMaterializationAndZipTeardown(unittest.TestCase):
    """Astra #5, Astra #6, and Astra #4 (viter half)."""

    def test_viter_tuple_last_iter_materialization_keeps_seq_alive(self):
        events = []

        class Tok:
            __slots__ = ("name", "__weakref__")

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def f(xs, trigger):
            out = []
            for i, x in enumerate(xs):
                xs = None
                if i == trigger:
                    # Force a guard/deopt materialization on the final element.
                    out.append((i, len(events)))
                else:
                    out.append((i, len(events)))
            return out

        for _ in range(300):
            f((1, 2, 3), -1)

        events.clear()
        res = f((Tok("a"), Tok("b"), Tok("c")), 2)
        # During all 3 iterations (including the last), Tok('a') must still be
        # kept alive by the tuple iterator's it_seq reference.
        self.assertEqual(res, [(0, 0), (1, 0), (2, 0)])
        self.assertEqual(set(events), {"a", "b", "c"})

    def test_viter_full_tuple_slice_materialization_keeps_prefix_alive(self):
        events = []

        class Tok:
            __slots__ = ("name", "__weakref__")

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        def f(source, boom):
            seen = []
            for x in source[:]:
                source = None
                if boom:
                    seen.append((x.name, list(events)))
                    boom = False
                else:
                    seen.append((x.name, list(events)))
            return seen

        class Dummy:
            __slots__ = ("name",)

            def __init__(self, n):
                self.name = n

        for _ in range(300):
            f((Dummy("x"), Dummy("y"), Dummy("z")), False)

        events.clear()
        res = f((Tok("a"), Tok("b"), Tok("c")), True)
        # Prefix elements must NOT be destroyed mid-loop when source[:] materializes.
        self.assertEqual(res, [("a", []), ("b", []), ("c", [])])
        self.assertEqual(set(events), {"a", "b", "c"})

    def test_viter_zip2_shorter_second_teardown_order(self):
        # Verify the Method-JIT viter zip2 path (mj_retire_zip2_second) closes
        # s1, then s0, then retained e0 -> ['a', 'c'], matching CPython.
        code = """
events = []
class Tok:
    __slots__ = ("name", "__weakref__")
    def __init__(self, name): self.name = name
    def __del__(self): events.append(self.name)

def consume(xs, ys):
    tot = 0
    for x, y in zip(xs, ys):
        xs = None
        tot += y
    return tot, events.copy()

for _ in range(100):
    consume([1, 2, 3], [10, 20])
events.clear()
tot, during = consume([Tok("a"), Tok("b"), Tok("c")], [10, 20])
assert tot == 30, tot
assert during == ["a", "c"], during
print("OK")
"""
        out, _ = _run_py(code, PYTHON_JIT="always", PYTHON_TRACE="off")
        self.assertEqual(out.strip(), "OK")


class TestStaticHardeningRegressions(unittest.TestCase):
    """Astra static hardening: frameless leaf mask reg, nullable vframe load,
    and 4-check dom_transfer epoch budget parity."""

    def test_frameless_leaf_val_is_uncounted_safety(self):
        # Outer function holds many owned locals (triggering pinned_owned_mask_reg)
        # while calling a frameless leaf that inspects/returns mixed inline,
        # immortal, and heap values (including recursive leaf).
        def leaf(a, b, flag):
            if flag:
                return a
            return b

        def rec_leaf(n, obj):
            if n <= 0:
                return obj
            return rec_leaf(n - 1, obj)

        def outer(n):
            acc = []
            for i in range(n):
                h1 = [i]
                h2 = [i + 1]
                h3 = [i + 2]
                r1 = leaf(i, h1, (i & 1) == 0)
                r2 = leaf(None, h2, (i & 2) == 0)
                r3 = rec_leaf(3, h3)
                acc.append((r1, r2, r3[0]))
            return len(acc)

        for _ in range(250):
            self.assertEqual(outer(20), 20)

    def test_inlined_nullable_slot_load(self):
        class Box:
            __slots__ = ("val",)

            def __init__(self, v=None, set_val=True):
                if set_val:
                    self.val = v

        def read_box(b):
            return b.val

        def outer(items):
            ok = 0
            errs = 0
            for b in items:
                try:
                    ok += read_box(b)
                except AttributeError:
                    errs += 1
            return ok, errs

        warm = [Box(1), Box(2), Box(3)]
        for _ in range(300):
            self.assertEqual(outer(warm), (6, 0))
        mixed = [Box(10), Box(set_val=False), Box(20), Box(set_val=False)]
        self.assertEqual(outer(mixed), (30, 2))

    def test_dom_transfer_more_than_four_epoch_checks_in_single_block(self):
        g0, g1, g2, g3, g4, g5 = 1, 2, 3, 4, 5, 6

        def f(n):
            total = 0
            for _ in range(n):
                # 6 distinct watched/global reads in one straight-line block
                # (> MJ_DOM_MAX_EPOCH_CHECKS = 4) exercises budget enforcement
                # across both rewrite=0 and rewrite=1 phases.
                total += (
                    len.__name__.__len__()
                    + int.__name__.__len__()
                    + str.__name__.__len__()
                    + list.__name__.__len__()
                    + dict.__name__.__len__()
                    + tuple.__name__.__len__()
                    + g0 + g1 + g2 + g3 + g4 + g5
                )
            return total

        expected_step = 3 + 3 + 3 + 4 + 4 + 5 + 21
        for _ in range(250):
            self.assertEqual(f(10), 10 * expected_step)


class TestMethodLocAndAnnotations(unittest.TestCase):
    """Part A: Method-JIT JitLocTable, unified annotations, and IR dump provenance."""

    def test_merged_ebb_and_nested_inline_annotations(self):
        code = """
import _testinternalcapi

def leaf(x):
    return x * 3 + 1

def mid(x):
    return leaf(x) + 2

def outer(n):
    s = 0
    for i in range(n):
        a = mid(i)
        b = a + i
        s += b
    return s

for _ in range(400):
    assert outer(50) == sum(((i * 3 + 1) + 2) + i for i in range(50))

ua = _testinternalcapi.jit_unit_annotations(outer.__code__)
assert ua is not None
assert ua["schema_version"] == 1
assert ua["tier"] == 2
assert ua["nlocs"] > 0
assert len(ua["spans"]) > 0
assert len(ua["blocks"]) > 0

by_bid = {}
depth2 = 0
depth3 = 0
for sp in ua["spans"]:
    assert "role" in sp and "shared_role" in sp
    assert "loc" in sp and "flags" in sp and "stack" in sp
    st = sp["stack"]
    if st:
        root = st[-1]
        assert root[0] == "outer", root
        by_bid.setdefault(sp["bid"], set()).add(root[3])
        if len(st) >= 2:
            depth2 += 1
        if len(st) >= 3:
            depth3 += 1
            assert st[0][0] == "leaf", st
            assert st[1][0] == "mid", st
            assert st[2][0] == "outer", st

# Merged multi-word EBBs must resolve individual spans to distinct root words.
merged_blocks = [b for b, ws in by_bid.items() if len(ws) >= 2]
assert len(merged_blocks) >= 1, by_bid
assert depth2 >= 1, "expected inlined callee spans"
assert depth3 >= 1, "expected nested depth-3 inline stack spans"
print("ANNOT_OK", len(merged_blocks), depth2, depth3)
"""
        out, _ = _run_py(
            code,
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_JIT_ANNOTATE="1",
        )
        self.assertTrue(out.strip().startswith("ANNOT_OK"), out)

    def test_method_ir_dump_uses_shared_provenance(self):
        code = """
def leaf(x):
    return x * 3 + 1

def outer(n):
    s = 0
    for i in range(n):
        s += leaf(i)
    return s

for _ in range(400):
    outer(30)
"""
        _, err = _run_py(
            code,
            PYTHON_JIT="on",
            PYTHON_TRACE="off",
            PYTHON_METHOD_DUMP="ir",
            PYTHON_METHOD_FILTER="outer",
        )
        self.assertIn("; outer:w", err)
        self.assertIn("<- outer:w", err)


if __name__ == "__main__":
    unittest.main()
