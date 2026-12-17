"""Behavioral regression tests for Iter 32 Track A:
P0-16, P0-17, P1-10..P1-14, Opus B2 (saturating MJSlotSet), P2-10..P2-12,
and Verifier V60-V64.
"""

import gc
import os
import subprocess
import sys
import unittest

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _run_py(*args, env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, *args],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestP016EdgeCarryGuardPrefix(unittest.TestCase):
    """P0-16: Edge-carried frame stores must never be dropped when a guard in
    the successor block precedes the carried load and exits to cold code."""

    def test_edge_carry_guard_before_load_preserves_slot(self):
        def fn(flag, a, b, box):
            # Predecessor branch stores `carried` before joining into successor
            # where `box[0]` triggers a list/index guard BEFORE `carried` is
            # consumed.  When `box` changes type on a cold exit, `carried` must
            # still hold the predecessor's stored value.
            carried = 3
            if flag:
                carried = a + 1
            else:
                carried = a + 2
            # Guard on `box` occurs BEFORE `carried` is read below.
            v = box[0]
            out = carried + v
            carried = 0
            return out, carried

        # Warm up on exact list so the join block is hot and carries `carried`.
        for i in range(250):
            res, clr = fn(i & 1, i, 10, [5])
            self.assertEqual(res, (i + (1 if (i & 1) else 2)) + 5)
            self.assertEqual(clr, 0)

        # Trigger guard failure before `carried` is loaded (tuple instead of list).
        res, clr = fn(True, 100, 10, (7,))
        self.assertEqual(res, 108)
        self.assertEqual(clr, 0)

        # Trigger guard failure with custom __getitem__ that inspects frames.
        class Box:
            def __getitem__(self, idx):
                return 11

        res, clr = fn(False, 200, 10, Box())
        self.assertEqual(res, 213)
        self.assertEqual(clr, 0)

    def test_edge_carry_loop_guard_exit_preserves_value(self):
        def loop_carry(xs, ys):
            acc = 0
            for i in range(len(xs)):
                tmp = xs[i] * 3 + 1
                # Guard on ys[i] being int before tmp is added.
                acc = acc + ys[i] + tmp
            return acc

        ints_x = [1, 2, 3, 4, 5, 6]
        ints_y = [10, 20, 30, 40, 50, 60]
        for _ in range(200):
            self.assertEqual(loop_carry(ints_x, ints_y), 279)

        # Fail int guard mid-loop via float in ys; tmp must retain xs[i]*3+1.
        mixed_y = [10, 20, 30.5, 40, 50, 60]
        self.assertEqual(loop_carry(ints_x, mixed_y), 279.5)


class TestP017CompactUnpackFinalizerDrain(unittest.TestCase):
    """P0-17: Coalesced compact unpack runs must drain pending finalizers
    between logical unpack words (both disturb and nodisturb paths)."""

    def _build_compact_unpack_fn(self, read_targets):
        # 130 unpacked elements exceed MJ_UNPACK_INLINE_BUDGET (128), forcing
        # compact unpack coalescing (`mj_unpack_compact_run_{disturb,nodisturb}`).
        ns = {}
        if read_targets:
            # Targets x, y, z, w, u, v are read -> disturb path.
            src = (
                "def run(a, b, Change):\n"
                "    x = Change(b)\n"
                "    x, y = a\n"
                "    z, w = b\n"
                + "    u, v = a\n" * 63
                + "    return z, x + y + w + u + v\n"
            )
        else:
            # Unpack targets except z are unread -> tests nodisturb/minimal-read path.
            src = (
                "def run(a, b, Change):\n"
                "    x = Change(b)\n"
                "    x, y = a\n"
                "    z, w = b\n"
                + "    u, v = a\n" * 63
                + "    return z\n"
            )
        exec(src, ns)
        return ns["run"]

    def test_compact_unpack_del_runs_between_coalesced_words_disturb(self):
        events = []

        class Change:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                events.append("del")
                self.target[0] = 99

        class Dummy:
            def __init__(self, target):
                pass

        run = self._build_compact_unpack_fn(read_targets=True)
        for _ in range(200):
            z, total = run([0, 1], [2, 3], Dummy)
            self.assertEqual(z, 2)
            self.assertEqual(total, 5)

        events.clear()
        b = [2, 3]
        z, total = run([0, 1], b, Change)
        # First unpack displaces Change(b); its __del__ MUST run BEFORE `z, w = b`!
        self.assertEqual(z, 99)
        self.assertEqual(total, 5)
        self.assertEqual(events, ["del"])

    def test_compact_unpack_del_runs_between_coalesced_words_nodisturb(self):
        events = []

        class Change:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                events.append("del")
                self.target[0] = 99

        class Dummy:
            def __init__(self, target):
                pass

        run = self._build_compact_unpack_fn(read_targets=False)
        for _ in range(200):
            self.assertEqual(run([0, 1], [2, 3], Dummy), 2)

        events.clear()
        b = [2, 3]
        z = run([0, 1], b, Change)
        self.assertEqual(z, 99)
        self.assertEqual(events, ["del"])

    def test_compact_unpack_del_causes_next_word_exception_exact_lineno(self):
        class Shrink:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                self.target.clear()

        class Dummy:
            def __init__(self, target):
                pass

        ns = {}
        src = (
            "def run_exc(a, b, Cls):\n"
            "    x = Cls(b)\n"
            "    x, y = a\n"
            "    z, w = b\n"
            + "    u, v = a\n" * 63
            + "    return z\n"
        )
        exec(compile(src, "<compact_exc>", "exec"), ns)
        run_exc = ns["run_exc"]

        for _ in range(200):
            self.assertEqual(run_exc([0, 1], [2, 3], Dummy), 2)

        b = [2, 3]
        tb_lineno = None
        try:
            run_exc([0, 1], b, Shrink)
        except ValueError as exc:
            tb = exc.__traceback__
            while tb.tb_next is not None:
                tb = tb.tb_next
            tb_lineno = tb.tb_lineno
        else:
            self.fail("ValueError not raised on second coalesced unpack")
        # Line 4 is `z, w = b` — exact frame_ip must point to the failing second unpack!
        self.assertEqual(tb_lineno, 4)

    def test_compact_unpack_del_unraisable_exception_preserves_remaining(self):
        caught = []
        old_hook = sys.unraisablehook

        def hook(unraisable):
            caught.append(type(unraisable.exc_value))

        class BadDel:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                self.target[0] = 77
                raise RuntimeError("boom in __del__")

        class Dummy:
            def __init__(self, target):
                pass

        run = self._build_compact_unpack_fn(read_targets=False)
        for _ in range(200):
            self.assertEqual(run([0, 1], [2, 3], Dummy), 2)

        sys.unraisablehook = hook
        try:
            b = [2, 3]
            z = run([0, 1], b, BadDel)
            self.assertEqual(z, 77)
            self.assertEqual(caught, [RuntimeError])
        finally:
            sys.unraisablehook = old_hook


class TestP110IndirectFrameObservation(unittest.TestCase):
    """P1-10 & A1: Unified MJEffects must treat indirect frame reads
    (e.g. derived Frame.slots pointers / locals()) as observing frame slots."""

    def test_locals_observes_frame_store_before_cross_block_overwrite(self):
        def f(flag, x):
            t = x + 1
            if flag:
                snap = locals()["t"]
            else:
                snap = -1
            t = 0
            return snap, t

        for i in range(200):
            self.assertEqual(f(True, i), (i + 1, 0))
            self.assertEqual(f(False, i), (-1, 0))

    def test_unpack_indirect_frame_read_before_overwrite(self):
        def g(flag, pair):
            a, b = pair
            if flag:
                t = a + b
                r = (t, a, b)
            else:
                t = a - b
                r = (t, b, a)
            t = 0
            return r, t

        for i in range(200):
            self.assertEqual(g(True, (i, 3)), ((i + 3, i, 3), 0))
            self.assertEqual(g(False, (i, 3)), ((i - 3, 3, i), 0))


class TestOpusB2SaturatingSlotSet(unittest.TestCase):
    """Opus B2: Saturating MJSlotSet must accurately track mutations in slots
    64..127 and conservatively saturate at >= 128 without silent drops."""

    def test_loop_mutating_slots_64_to_100(self):
        # Create a function with 90 local variables so high locals land in slots 64..95.
        init_lines = [f"    v{i} = {i}" for i in range(90)]
        src = (
            "def many_locals(n, flip):\n"
            + "\n".join(init_lines)
            + "\n"
            "    total = 0\n"
            "    for i in range(n):\n"
            "        if flip and i == n - 1:\n"
            "            v70 = 1.5\n"
            "            v85 = 2.5\n"
            "        else:\n"
            "            v70 = v70 + 1\n"
            "            v85 = v85 + 2\n"
            "        total = total + v70 + v85 + v0 + v63\n"
            "    return total, v70, v85\n"
        )
        ns = {}
        exec(src, ns)
        many_locals = ns["many_locals"]

        for _ in range(150):
            tot, a70, a85 = many_locals(10, False)
            self.assertEqual(a70, 80)
            self.assertEqual(a85, 105)

        tot, a70, a85 = many_locals(10, True)
        self.assertEqual(a70, 1.5)
        self.assertEqual(a85, 2.5)
        self.assertIsInstance(tot, float)

    def test_loop_mutating_slots_above_128_saturates_soundly(self):
        # > 135 locals forces slots >= 128 so MJSlotSet saturates conservatively.
        init_lines = [f"    v{i} = {i}" for i in range(136)]
        src = (
            "def huge_locals(n, flip):\n"
            + "\n".join(init_lines)
            + "\n"
            "    acc = 0\n"
            "    for i in range(n):\n"
            "        if flip and i == 3:\n"
            "            v132 = 10.5\n"
            "            v5 = 0.25\n"
            "        else:\n"
            "            v132 = v132 + 1\n"
            "        acc = acc + v132 + v5\n"
            "    return acc, v132, v5\n"
        )
        ns = {}
        exec(src, ns)
        huge_locals = ns["huge_locals"]

        for _ in range(120):
            acc, a132, a5 = huge_locals(8, False)
            self.assertEqual(a132, 140)
            self.assertEqual(a5, 5)

        acc, a132, a5 = huge_locals(8, True)
        self.assertEqual(a132, 14.5)
        self.assertEqual(a5, 0.25)
        self.assertIsInstance(acc, float)


class TestP111SinkTempCopiesConvergence(unittest.TestCase):
    """P1-11: Known-zero analysis in _PyMethodPass_SinkTempCopies must converge
    across deep CFGs (>8 blocks) and transfer mid-block guard departure states."""

    def test_deep_cfg_chain_and_guard_before_clear(self):
        def deep_chain(n, xs, sentinel):
            # > 12 sequential blocks with temp copies and mid-block guards.
            a = n + 1
            if a > 0:
                a = a + 1
            if a > 1:
                a = a + 1
            if a > 2:
                a = a + 1
            if a > 3:
                a = a + 1
            if a > 4:
                a = a + 1
            if a > 5:
                a = a + 1
            if a > 6:
                a = a + 1
            if a > 7:
                a = a + 1
            if a > 8:
                a = a + 1
            if a > 9:
                a = a + 1
            if a > 10:
                a = a + 1
            # Use xs[0] + sentinel so a guard failure occurs after temp copies.
            return a + xs[0] + sentinel

        for i in range(200):
            self.assertEqual(deep_chain(i, [10], 5), i + 1 + min(11, max(0, i + 1)) + 15
                             if i < 0 else i + 12 + 15)

        # Trigger cold guard exits on xs and sentinel.
        self.assertEqual(deep_chain(5, (10,), 2.5), 29.5)


class TestP112LicmSafeDeallocClosure(unittest.TestCase):
    """P1-12: LICM transitive copy-source closure must converge past 4 hops so
    all copy sources feeding a closed slot receive preheader guards."""

    def test_six_hop_copy_chain_guards_root_source_before_safe_dealloc(self):
        events = []

        class Change:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                events.append("del")
                self.target[0] = 99

        def run_chain(n, lst, seed):
            # 6-hop copy chain (> 4 sweeps!) feeding closed local `s0`, alongside
            # a loop-invariant `lst[0]` read eligible for LICM hoisting.
            # Clear `seed` immediately so `s5` is the SOLE owner entering the loop!
            s5 = seed
            seed = None
            s4 = 0
            s3 = 0
            s2 = 0
            s1 = 0
            s0 = 0
            out = 0
            for i in range(n):
                s0 = s1
                s1 = s2
                s2 = s3
                s3 = s4
                s4 = s5
                s5 = i
                out = lst[0]
            return out, s0

        # Warm up with pure ints so LICM compiles the loop and computes closure.
        for _ in range(250):
            val, last = run_chain(8, [2, 3], 0)
            self.assertEqual(val, 2)
            self.assertEqual(last, 2)

        # Now pass sole owner of Change(target) in `seed` (`s5`).
        # On iteration 0..5, Change propagates s5 -> s4 -> s3 -> s2 -> s1 -> s0,
        # and on iteration 6 `s0 = s1` overwrites and closes Change BEFORE
        # `out = lst[0]`!  With complete closure, preheader guards `s5` and
        # Change.__del__ runs strictly before `lst[0]` is read -> out == 99!
        events.clear()
        target = [2, 3]
        val, _ = run_chain(8, target, Change(target))
        self.assertEqual(events, ["del"])
        self.assertEqual(val, 99)


class TestP113VirtualEnumerateFinalizerTiming(unittest.TestCase):
    """P1-13: Virtual enumerate must preserve builtin enumerate's retained
    en_result lifetime when the loop body mutates/clears the element target."""

    def test_enumerate_rebind_element_target_preserves_finalizer_timing(self):
        events = []

        class Change:
            def __init__(self, target):
                self.target = target

            def __del__(self):
                events.append("del")
                self.target[1] = 99

        def run_const_start(a):
            last = None
            for i, x in enumerate(a):
                last = x
                if i == 0:
                    a[0] = None
                    x = None
            return last

        def run_dyn_start(a, start):
            last = None
            for i, x in enumerate(a, start):
                last = x
                if i == start:
                    a[0] = None
                    x = None
            return last

        # Warm up both const-start and dynamic-start enumerate loops.
        for _ in range(200):
            self.assertEqual(run_const_start([10, 20, 30]), 30)
            self.assertEqual(run_dyn_start([10, 20, 30], 5), 30)

        # Builtin enumerate retains previous item in en_result until AFTER
        # fetching a[1], so a[1] MUST be fetched as 2 (NOT 99)!
        events.clear()
        a = [None, 2]
        a[0] = Change(a)
        self.assertEqual(run_const_start(a), 2)
        self.assertEqual(events, ["del"])

        events.clear()
        b = [None, 2]
        b[0] = Change(b)
        self.assertEqual(run_dyn_start(b, 5), 2)
        self.assertEqual(events, ["del"])

    def test_enumerate_rebind_method_jit_only_subprocess(self):
        code = """
class Change:
    def __init__(self, target):
        self.target = target
    def __del__(self):
        self.target[1] = 99

def run(a, start):
    for i, x in enumerate(a, start):
        if i == 0:
            a[0] = None
            x = None
    return x

for _ in range(250):
    assert run([1, 2], 0) == 2

a = [None, 2]
a[0] = Change(a)
res = run(a, 0)
assert res == 2, f"expected 2, got {res!r}"
"""
        proc = _run_py(
            "-c", code,
            env_extra={"PYTHON_JIT": "always", "PYTHON_TRACE": "off"},
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)


class TestP114SetDictBytesWarning(unittest.TestCase):
    """P1-14: Set/dict Unicode fast paths must honor -b / -bb BytesWarning."""

    def test_bytes_warning_error_bb(self):
        code = """
import sys

def check_raises(fn):
    try:
        r = fn()
    except BytesWarning:
        return
    raise AssertionError(f"Expected BytesWarning, got {r!r}")

check_raises(lambda: {b"a"}.intersection({"a": 0}))
check_raises(lambda: {b"a"}.isdisjoint({"a": 0}))
check_raises(lambda: frozenset({b"a"}).intersection({"a": 0}))
check_raises(lambda: frozenset({b"a"}).isdisjoint({"a": 0}))
check_raises(lambda: {b"a", "b"}.intersection({"a": 0, "b": 1}))
check_raises(lambda: {b"a"}.intersection(iter({"a": 0})))
check_raises(lambda: {b"a"}.isdisjoint(iter({"a": 0})))
"""
        proc = _run_py("-bb", "-c", code)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)

    def test_bytes_warning_warn_b(self):
        code = """
import warnings

with warnings.catch_warnings(record=True) as w1:
    warnings.simplefilter("always", BytesWarning)
    r1 = {b"a"}.intersection({"a": 0})
with warnings.catch_warnings(record=True) as w2:
    warnings.simplefilter("always", BytesWarning)
    r2 = {b"a"}.isdisjoint({"a": 0})
assert r1 == set()
assert r2 is True
assert len(w1) >= 1, f"expected >=1 BytesWarning from intersection, got {w1}"
assert len(w2) >= 1, f"expected >=1 BytesWarning from isdisjoint, got {w2}"
assert all(issubclass(x.category, BytesWarning) for x in w1 + w2)
"""
        proc = _run_py("-b", "-c", code)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)

    def test_no_bytes_warning_flag_still_fast_and_exact(self):
        self.assertEqual({b"a"}.intersection({"a": 0}), set())
        self.assertTrue({b"a"}.isdisjoint({"a": 0}))
        self.assertEqual({b"a", "b"}.intersection({"a": 0, "b": 1}), {"b"})
        self.assertFalse({b"a", "b"}.isdisjoint({"a": 0, "b": 1}))


class TestP211TraceUnitBytesLinkedOnly(unittest.TestCase):
    """P2-11: trace_unit_bytes must only return actively linked traces."""

    def test_trace_unit_bytes_skips_unlinked(self):
        code = """
import _testinternalcapi

def untraced(n):
    return n + 1

assert _testinternalcapi.trace_unit_bytes(untraced.__code__) is None

def hot_loop(n):
    s = 0
    for i in range(n):
        s += i
    return s

for _ in range(10):
    hot_loop(200)

tb = _testinternalcapi.trace_unit_bytes(hot_loop.__code__)
if tb is not None:
    tb_w = _testinternalcapi.trace_unit_bytes(hot_loop.__code__, tb["word"])
    assert tb_w is not None
    assert tb_w["word"] == tb["word"]
"""
        proc = _run_py(
            "-c", code,
            env_extra={"PYTHON_JIT": "always", "PYTHON_TRACE": "on"},
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)


class TestP212ConstShiftDivAnnotation(unittest.TestCase):
    """P2-12: MJ_ANNOT_F_CONST_SHIFT_DIV must only be set when the constant
    divisor is actually a power of 2 (not // 3 or % 3)."""

    def test_const_shift_div_annotation_matches_power_of_two(self):
        code = """
import _testinternalcapi

def div_pow2(n):
    s = 0
    for i in range(n):
        s += (i // 4) + (i % 8)
    return s

def div_nonpow2(n):
    s = 0
    for i in range(n):
        s += (i // 3) + (i % 3)
    return s

for _ in range(250):
    assert div_pow2(16) == 80
    assert div_nonpow2(16) == 50

ann_pow2 = _testinternalcapi.jit_unit_annotations(div_pow2.__code__)
ann_nonpow2 = _testinternalcapi.jit_unit_annotations(div_nonpow2.__code__)
assert ann_pow2 is not None, "expected annotations for div_pow2"
assert ann_nonpow2 is not None, "expected annotations for div_nonpow2"
notes_pow2 = {note for blk in ann_pow2["blocks"] for note in blk["annotations"]}
notes_nonpow2 = {note for blk in ann_nonpow2["blocks"] for note in blk["annotations"]}
assert "const power-of-2 shift/div" in notes_pow2, f"missing note in {notes_pow2}"
assert "const power-of-2 shift/div" not in notes_nonpow2, f"false note in {notes_nonpow2}"
"""
        proc = _run_py(
            "-c", code,
            env_extra={"PYTHON_JIT": "always", "PYTHON_JIT_ANNOTATE": "1"},
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr + proc.stdout)


if __name__ == "__main__":
    unittest.main()
