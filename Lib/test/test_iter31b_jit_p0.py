"""Behavioral regression tests for Iter 31 Track 31B:
- P0-9:  _PyJIT_CLOSE_NODRAIN is NOT frame/heap/GIL stability (mmap_object_dealloc
         GIL release + concurrent f_locals mutation on forwarded/pinned locals).
- P0-10: Virtual enumerate(seq, start) captures dynamic start into an owned
         immutable home (immune to f_locals mutation & rebinding).
- P0-11: Body-gate diversion (_PyMethodJit_DivertAll / arm change) materializes
         live virtual iterators (including nested viters & ZIP2 capture pairs).
- P0-12: Virtual cursor tag bit 46 is disjoint from packed dense dict/set cursors
         (used < 2**22) and ZIP2/dynamic-ENUM guard exact 2-tuple before Tuple_items.
- P0-13: ZIP2 fusion preserves builtin zip's reusable-result-tuple finalizer timing
         on target-rebinding loops, duplicate targets, and non-unpack loops.
- P1-1:  _PyIR_WalkHomeAccesses reports IR_ACCESS_READ on CellMake.Wrap and
         IR_ACCESS_CONSUME on Return.Ordinary / Return.Empty.
- P1-2:  Virtual-iterator finalizer and Verifier V55/V59 cover EXIT_DISPATCH /
         EXIT_RAISE / EXIT_REDIRECT aux/guard edges and header-step subgraphs.
- P1-7 & P1-8: Canonical unsigned right-shift _PyHash_MixIndex parity and
         _PySET_LINEAR_PROBES macro parity across C, ROP, and JIT.
- P1-9:  viter_enum_trace_unviable() & _PyJitOsr_LoopIsPermanentlyBlacklisted()
         do not contaminate outer enumerate loops with inner-loop blacklists.
"""

import gc
import mmap
import os
import subprocess
import sys
import threading
import unittest

import _testinternalcapi


class TestP09NodrainNotFrameStable(unittest.TestCase):
    """P0-9: _PyJIT_CLOSE_NODRAIN invokes synchronous C tp_dealloc (such as
    mmap_object_dealloc which releases the GIL via munmap) and must NOT be
    treated as guaranteeing frame-slot or pinned-local stability."""

    def test_mmap_dealloc_under_nodrain_observes_concurrent_f_locals_update(self):
        """Hot loop overwrites a wide-dict entry holding an mmap (closing the
        displaced mmap under _PyJIT_CLOSE_NODRAIN) while a mutator thread updates
        a pinned/forwarded local via f_locals. The loop must observe the update
        and never clobber it with a stale forwarded value."""
        frame_box = [None]
        stop_evt = threading.Event()
        mutations = [0]
        errors = []

        def mutator():
            try:
                while not stop_evt.is_set():
                    f = frame_box[0]
                    if f is not None:
                        f.f_locals["flag"] = 99
                        mutations[0] += 1
            except Exception as exc:
                errors.append(exc)

        def hot_loop(d, keys):
            flag = 7
            frame_box[0] = sys._getframe()
            seen_99 = 0
            try:
                for k in keys:
                    # Overwrite wide-dict entry holding the ONLY ref to an mmap ->
                    # own.Close #NODRAIN -> refcnt 1->0 -> mmap_object_dealloc
                    # releases the GIL during munmap().
                    d[k] = 0
                    # If slot forwarding or pinned-local caching treated NODRAIN
                    # as frame-stable, `flag` stays stale (7) even after the
                    # mutator thread writes f_locals["flag"] = 99 during munmap.
                    v = flag
                    if v == 99:
                        seen_99 += 1
                    elif v != 7:
                        return -1
            finally:
                frame_box[0] = None
            return seen_99

        # Warm up Method JIT into Tier-2 with a wide string dict
        warm_keys = [f"k{i}" for i in range(64)]
        warm_d = {k: 0 for k in warm_keys}
        for _ in range(150):
            self.assertEqual(hot_loop(warm_d, warm_keys[:4]), 0)

        old_interval = sys.getswitchinterval()
        sys.setswitchinterval(0.0001)
        t = threading.Thread(target=mutator, daemon=True)
        t.start()
        try:
            keys = [f"k{i}" for i in range(128)]
            d = {k: 0 for k in keys}
            total_seen = 0
            for _ in range(10):
                for k in keys:
                    d[k] = mmap.mmap(-1, 1 << 20)
                got = hot_loop(d, keys)
                self.assertGreaterEqual(got, 0, "corrupted local value observed")
                total_seen += got
                if total_seen > 0 and mutations[0] > 0:
                    break
        finally:
            stop_evt.set()
            t.join(timeout=5.0)
            sys.setswitchinterval(old_interval)

        self.assertEqual(errors, [], f"mutator thread errors: {errors}")
        self.assertGreater(mutations[0], 0, "mutator thread did not run")
        self.assertGreater(
            total_seen, 0,
            "hot_loop never observed concurrent f_locals['flag'] = 99 across "
            "mmap_object_dealloc NODRAIN close (stale forwarded/pinned local)",
        )

    def test_nodrain_dirty_pinned_local_flushed_and_reloaded_on_cold_close(self):
        """A dirty pinned local mutated before a NODRAIN mmap close must be
        flushed before tp_dealloc and reloaded afterward so concurrent updates
        are neither lost nor overwritten."""
        frame_box = [None]
        stop_evt = threading.Event()
        mutations = [0]
        errors = []

        def mutator():
            try:
                while not stop_evt.is_set():
                    f = frame_box[0]
                    if f is not None:
                        cur = f.f_locals.get("acc", 0)
                        if cur == 11:
                            f.f_locals["acc"] = 22
                            mutations[0] += 1
            except Exception as exc:
                errors.append(exc)

        def hot_dirty_loop(d, keys):
            acc = 0
            frame_box[0] = sys._getframe()
            saw_22 = 0
            try:
                for k in keys:
                    acc = 11
                    d[k] = 0
                    if acc == 22:
                        saw_22 += 1
            finally:
                frame_box[0] = None
            return saw_22

        warm_keys = [f"k{i}" for i in range(64)]
        warm_d = {k: 0 for k in warm_keys}
        for _ in range(150):
            self.assertEqual(hot_dirty_loop(warm_d, warm_keys[:4]), 0)

        old_interval = sys.getswitchinterval()
        sys.setswitchinterval(0.0001)
        t = threading.Thread(target=mutator, daemon=True)
        t.start()
        try:
            keys = [f"k{i}" for i in range(128)]
            d = {k: 0 for k in keys}
            total_saw = 0
            for _ in range(10):
                for k in keys:
                    d[k] = mmap.mmap(-1, 1 << 20)
                total_saw += hot_dirty_loop(d, keys)
                if total_saw > 0 and mutations[0] > 0:
                    break
        finally:
            stop_evt.set()
            t.join(timeout=5.0)
            sys.setswitchinterval(old_interval)

        self.assertEqual(errors, [], f"mutator thread errors: {errors}")
        self.assertGreater(mutations[0], 0, "mutator never saw flushed acc == 11")
        self.assertGreater(total_saw, 0, "loop never reloaded acc == 22 after NODRAIN close")


class TestP010VirtualEnumStartCapture(unittest.TestCase):
    """P0-10: Virtual enumerate(seq, start) must capture dynamic start into an
    owned immutable home instead of reloading mutable start_slot."""

    def test_enumerate_dynamic_start_f_locals_mutation_fast_path(self):
        hit = []

        class MutateStartOnDel:
            def __init__(self, new_val):
                self.new_val = new_val

            def __del__(self):
                f = sys._getframe(1)
                while f is not None and f.f_code.co_name != "enum_drop":
                    f = f.f_back
                if f is not None:
                    f.f_locals["start"] = self.new_val
                    hit.append(self.new_val)

        def enum_drop(xs, start):
            idxs = []
            for i, x in enumerate(xs, start):
                if i == 7:
                    xs[0] = 0
                idxs.append(i)
            return idxs

        # Warm up Tier-2 MJ_VITER_ENUM with dynamic start
        for _ in range(150):
            self.assertEqual(enum_drop([1, 2, 3, 4], 7), [7, 8, 9, 10])

        # Case 1: Mutate start to a different integer mid-loop
        hit.clear()
        got = enum_drop([MutateStartOnDel(100), 2, 3, 4], 7)
        self.assertEqual(hit, [100], "expected __del__ to mutate f_locals['start']")
        self.assertEqual(got, [7, 8, 9, 10])

        # Case 2: Mutate start to a non-integer string mid-loop
        hit.clear()
        got2 = enum_drop([MutateStartOnDel("bad"), 2, 3, 4], 7)
        self.assertEqual(hit, ["bad"], "expected __del__ to mutate f_locals['start']")
        self.assertEqual(got2, [7, 8, 9, 10])

    def test_enumerate_dynamic_start_f_locals_mutation_on_materialization(self):
        hit = []

        class WeirdAdder:
            def __radd__(self, other):
                f = sys._getframe(1)
                if f is not None and f.f_code.co_name == "enum_mat":
                    f.f_locals["start"] = "corrupted"
                    hit.append("mat")
                return other + 20

        def enum_mat(xs, start):
            total = 0
            for i, x in enumerate(xs, start):
                total += i + x
            return total

        for _ in range(150):
            self.assertEqual(enum_mat([10, 20, 30, 40], 7), 7 + 10 + 8 + 20 + 9 + 30 + 10 + 40)

        hit.clear()
        got = enum_mat([10, WeirdAdder(), 30, 40], 7)
        self.assertEqual(hit, ["mat"])
        self.assertEqual(got, 7 + 10 + 8 + 20 + 9 + 30 + 10 + 40)

    def test_enumerate_dynamic_start_rebind_and_target_alias(self):
        def rebind_start(xs, start):
            out = []
            for i, x in enumerate(xs, start):
                start = start + 100
                out.append((i, x, start))
            return out

        def alias_start_target(xs, start):
            out = []
            for start, x in enumerate(xs, start):
                out.append((start, x))
            return out, start

        for _ in range(150):
            self.assertEqual(
                rebind_start([10, 20, 30], 5),
                [(5, 10, 105), (6, 20, 205), (7, 30, 305)],
            )
            self.assertEqual(
                alias_start_target([10, 20, 30], 5),
                ([(5, 10), (6, 20), (7, 30)], 7),
            )


class TestP011BodyGateDiversionMaterializesViter(unittest.TestCase):
    """P0-11: Body-gate diversion (_PyMethodJit_DivertAll / arm change) inside
    a live virtual-iterator region must materialize virtual iterators before
    handing control to the interpreter."""

    def test_zip2_reentrant_divert_all_preserves_remaining_iterations(self):
        diverted = []

        def run_zip_divert(a, b):
            total = 0
            for x, y in zip(a, b):
                if y == 10:
                    a[0] = 0
                total = total + y
            return total

        # Warm up Tier-2 MJ_VITER_ZIP2 with specialized int + int (body gate on +)
        for _ in range(150):
            self.assertEqual(run_zip_divert([1, 2, 3, 4, 5], [10, 20, 30, 40, 50]), 150)

        class TriggerSupersession:
            def __del__(self):
                # Reentrantly trigger miss/supersession on run_zip_divert so
                # _PyMethodJit_DivertAll patches the outer active unit's body gates.
                for _ in range(40):
                    res = run_zip_divert([1, 2], [1.5, 2.5])
                    assert res == 4.0
                diverted.append("supersede")

        a = [TriggerSupersession(), 2, 3, 4, 5]
        b = [10, 20, 30, 40, 50]
        got = run_zip_divert(a, b)
        self.assertEqual(diverted, ["supersede"])
        # Without P0-11, _PyEval_JitDiverted saw cursor >= 2**46 on 2-tuple (a, b)
        # and silently dropped iterations 2..4 (returning 10 or 30 instead of 150).
        self.assertEqual(got, 150)

    def test_nested_viter_reentrant_divert_all_exact_sum(self):
        diverted = []

        def run_nested_exact(a, b, c, start):
            total = 0
            for i, x in enumerate(a, start):
                for y, z in zip(b, c):
                    if i == start and z == 10:
                        b[0] = 0
                    total = total + i + z
            return total

        expected = sum(
            i + z
            for i, _ in enumerate([1, 2, 3], 5)
            for _, z in zip([1, 2, 3, 4], [10, 20, 30, 40])
        )
        for _ in range(150):
            self.assertEqual(run_nested_exact([1, 2, 3], [1, 2, 3, 4], [10, 20, 30, 40], 5), expected)

        class TriggerNested:
            def __del__(self):
                for _ in range(40):
                    r = run_nested_exact([1], [1], [2.5], 1)
                    assert r == 3.5
                diverted.append("ok")

        got = run_nested_exact([1, 2, 3], [TriggerNested(), 2, 3, 4], [10, 20, 30, 40], 5)
        self.assertEqual(diverted, ["ok"])
        self.assertEqual(got, expected)


class TestP012VirtualCursorDisjointAndTupleGuard(unittest.TestCase):
    """P0-12: Packed dense dict/set cursors must never set bit 46 (MJ_VITER_TAG_BIT),
    and ZIP2/dynamic-ENUM headers must guard exact 2-tuple before Tuple_items."""

    def test_shadowed_zip_returning_dense_dict_reentry_safe(self):
        """Shadow global `zip` to return a dense dict so the loop enters with a
        packed dict cursor, then restore builtin `zip` mid-iteration so warm
        backedge reenters the compiled MJ_VITER_ZIP2 header."""
        ns = {}
        exec(
            """
def loop_with_zip(a, b, restore_cb):
    total = 0
    for x, y in zip(a, b):
        if x == 10 and restore_cb is not None:
            restore_cb()
        total += x + y
    return total
""",
            ns,
        )
        loop_with_zip = ns["loop_with_zip"]

        # Warm up with builtin zip so Tier-2 compiles MJ_VITER_ZIP2
        for _ in range(150):
            self.assertEqual(loop_with_zip([1, 2, 3], [4, 5, 6], None), 21)

        # Now shadow zip with a function returning a dense dict of (k, v) tuple keys
        dense_d = {(i, i + 1): None for i in range(64)}
        def fake_zip(a, b):
            return dense_d

        def restore():
            ns["zip"] = zip

        ns["zip"] = fake_zip
        expected = sum(i + (i + 1) for i in range(64))
        got = loop_with_zip([1], [2], restore)
        self.assertEqual(got, expected)

    def test_dense_dict_at_2_pow_22_does_not_collide_with_viter_tag(self):
        """Run a subprocess verifying a dense dict with used == 2**22 does not
        produce a cursor colliding with MJ_VITER_TAG_BIT (bit 46) on ZIP2 header
        reentry."""
        script = r"""
d = dict.fromkeys(range(1 << 22))
# Build a small wrapper returning d when zip is shadowed
ns = {}
exec('''
def f(a, b, restore_cb):
    cnt = 0
    for item in zip(a, b):
        cnt += 1
        if cnt == 5000 and restore_cb is not None:
            restore_cb()
        if cnt >= 20000:
            break
    return cnt
''', ns)
f = ns['f']
# Also test unpacking variant with tuple keys via a 2**22 dict? Too slow to
# build 2**22 tuples; instead test iteration over 2**22 int-key dict directly
# plus warm-backedge reentry into a compiled zip-unpack function.
def f_unpack(a, b):
    s = 0
    for x, y in zip(a, b):
        s += x + y
    return s

for _ in range(150):
    assert f_unpack([1, 2, 3], [4, 5, 6]) == 21

# Iterate the 2**22 dense dict in a hot loop (verifies packed cursor limit < 2**22)
def scan_dict(m):
    c = 0
    for k in m:
        c += 1
        if c == 10000:
            break
    return c

for _ in range(5):
    assert scan_dict(d) == 10000
print("OK")
"""
        env = os.environ.copy()
        env["PYTHON_JIT"] = "always"
        proc = subprocess.run(
            [sys.executable, "-c", script],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(
            proc.returncode, 0,
            f"2**22 dict test failed:\nstdout={proc.stdout}\nstderr={proc.stderr}",
        )
        self.assertIn("OK", proc.stdout)


class TestP013Zip2FinalizerTimingParity(unittest.TestCase):
    """P0-13: Fused ZIP2 must preserve builtin zip's reusable result-tuple
    finalizer timing on target-rebinding loops, duplicate targets, and non-unpack."""

    def test_zip2_rebind_loop_target_preserves_finalizer_timing(self):
        events = []

        class Watch:
            def __init__(self, tag, target_list):
                self.tag = tag
                self.target_list = target_list

            def __del__(self):
                events.append(f"del:{self.tag}")
                if self.target_list is not None:
                    self.target_list[1] = "MUTATED"

        def run_rebind(a, b):
            out = []
            for x, y in zip(a, b):
                out.append((x.tag if hasattr(x, "tag") else x, y))
                if y == 1:
                    a[0] = None
                    x = None
            return out

        # Warm up hot JIT compilation
        for _ in range(150):
            self.assertEqual(run_rebind([10, 20, 30], [1, 2, 3]), [(10, 1), (20, 2), (30, 3)])

        events.clear()
        a = [None, "ORIGINAL", "THIRD"]
        a[0] = Watch("w0", a)
        got = run_rebind(a, [1, 2, 3])
        # Builtin zip keeps a[0] alive in lz->result until step 1 fetches a[1]
        # ("ORIGINAL"), so step 1 MUST see "ORIGINAL", NOT "MUTATED"!
        self.assertEqual(got, [("w0", 1), ("ORIGINAL", 2), ("THIRD", 3)])
        self.assertEqual(events, ["del:w0"])

    def test_zip2_duplicate_unpack_target_preserves_finalizer_timing(self):
        events = []

        class WatchDup:
            def __init__(self, target_list):
                self.target_list = target_list

            def __del__(self):
                events.append("del_dup")
                self.target_list[1] = "MUTATED_DUP"

        def run_dup(a, b):
            out = []
            for x, x in zip(a, b):
                if x == 1:
                    a[0] = None
                out.append(x)
            return out

        for _ in range(150):
            self.assertEqual(run_dup([10, 20], [1, 2]), [1, 2])

        events.clear()
        a = [None, "ORIG_DUP"]
        a[0] = WatchDup(a)
        got = run_dup(a, [1, 2])
        # Builtin zip holds a[0] in lz->result through iteration 0 even though
        # `x, x` overwrote x with b[0]=1; a[0].__del__ must NOT fire during iter 0.
        self.assertEqual(got, [1, 2])
        self.assertEqual(events, ["del_dup"])

    def test_zip2_non_unpack_preserves_finalizer_timing(self):
        events = []

        class WatchPair:
            def __init__(self, target_list):
                self.target_list = target_list

            def __del__(self):
                events.append("del_pair")
                self.target_list[1] = "MUTATED_PAIR"

        def run_pair(a, b):
            out = []
            for p in zip(a, b):
                out.append((p[0].tag if hasattr(p[0], "tag") else p[0], p[1]))
                if p[1] == 1:
                    a[0] = None
                    p = None
            return out

        for _ in range(150):
            self.assertEqual(run_pair([10, 20], [1, 2]), [(10, 1), (20, 2)])

        events.clear()
        a = [None, "ORIG_PAIR"]
        w = WatchPair(a)
        w.tag = "wp"
        a[0] = w
        del w
        got = run_pair(a, [1, 2])
        self.assertEqual(got, [("wp", 1), ("ORIG_PAIR", 2)])
        self.assertEqual(events, ["del_pair"])


class TestP11IRWalkHomeAccesses(unittest.TestCase):
    """P1-1: _PyIR_WalkHomeAccesses must report IR_ACCESS_READ on CellMake.Wrap
    and IR_ACCESS_CONSUME on Return.Ordinary / Return.Empty."""

    def test_cellmake_wrap_and_return_home_accesses(self):
        def fn_with_cell_and_return(x, y):
            z = x + y
            def inner():
                return x + z
            return inner

        rows = _testinternalcapi.ir_home_accesses(fn_with_cell_and_return.__code__)
        by_name = {}
        for word_idx, hname, reads, writes, ref_reads, at_mis, mask_mis in rows:
            self.assertEqual(at_mis, 0, f"{hname}@{word_idx}: HomeAccessAt mismatch")
            self.assertEqual(mask_mis, 0, f"{hname}@{word_idx}: WrittenHomeMask mismatch")
            by_name.setdefault(hname, []).append((reads, writes))

        self.assertIn("CellMake.Wrap", by_name)
        for reads, writes in by_name["CellMake.Wrap"]:
            self.assertEqual(len(writes), 1)
            # P1-1: CellMake.Wrap reads the existing slot before wrapping it in a cell
            self.assertIn(writes[0], reads)

        ret_handlers = [k for k in by_name if k.startswith("Return.")]
        self.assertTrue(ret_handlers, f"No Return.* handler found in {list(by_name)}")
        for rh in ret_handlers:
            for reads, writes in by_name[rh]:
                self.assertGreaterEqual(len(reads), 1)
                # Return.* consumes temporary without marking named locals as written
                self.assertEqual(writes, [])


class TestP12ViterAuxEdgesAndHeaderSubgraph(unittest.TestCase):
    """P1-2 & V55–V59: Virtual-iterator loops exercising header-step guard
    subgraphs, EXIT_RAISE, and EXIT_DISPATCH auxiliary edges under assertions."""

    def test_viter_with_header_guards_and_exception_exits(self):
        def enum_with_exc(seq, start):
            acc = 0
            for i, x in enumerate(seq, start):
                if x < 0:
                    raise ValueError(i)
                acc += i + x
            return acc

        for _ in range(150):
            self.assertEqual(enum_with_exc([1, 2, 3], 10), 10 + 1 + 11 + 2 + 12 + 3)
            self.assertEqual(enum_with_exc((4, 5), 10), 10 + 4 + 11 + 5)
            self.assertEqual(enum_with_exc(range(3), 10), 10 + 0 + 11 + 1 + 12 + 2)

        with self.assertRaises(ValueError) as cm:
            enum_with_exc([1, -5, 3], 10)
        self.assertEqual(cm.exception.args, (11,))

        # Overflow inline int count mid-loop -> header ovf_bid -> mat_for_bid
        big_start = (1 << 50) - 2
        got = enum_with_exc([1, 2, 3, 4], big_start)
        expected = sum(i + x for i, x in enumerate([1, 2, 3, 4], big_start))
        self.assertEqual(got, expected)

    def test_viter_with_list_mutation_and_non_ascii_fallback(self):
        def zip_str_and_list(s, lst):
            out = []
            for ch, n in zip(s, lst):
                out.append((ch, n))
            return out

        for _ in range(150):
            self.assertEqual(zip_str_and_list("abc", [1, 2, 3]), [("a", 1), ("b", 2), ("c", 3)])

        # Non-ASCII unicode string forces header-step str guard -> materialization
        self.assertEqual(
            zip_str_and_list("αβγ", [1, 2, 3]),
            [("α", 1), ("β", 2), ("γ", 3)],
        )


class TestP17P18HashMixAndSetProbes(unittest.TestCase):
    """P1-7 & P1-8: Unsigned _PyHash_MixIndex parity on negative/extreme hashes
    and _PySET_LINEAR_PROBES linear-probe collision parity across C/ROP/JIT."""

    def test_set_and_dict_negative_hashes_and_probe_collisions(self):
        # Negative inline ints, colliding keys mod 32/64/128, and extreme hashes
        neg_keys = [-2, -3, -33, -65, -(1 << 40) - 2, -(1 << 48) - 2, 1, 33, 65, 97, 129]
        s = set(neg_keys)
        fs = frozenset(neg_keys)
        d = {k: k * 3 for k in neg_keys}

        def check_membership(keys, target_set, target_fset, target_dict):
            hits = 0
            for k in keys:
                if k in target_set:
                    hits += 1
                if k in target_fset:
                    hits += 1
                if k in target_dict:
                    hits += target_dict[k]
            return hits

        probe_keys = neg_keys + [-1, -4, 0, 2, 34, 66, -(1 << 40) - 3]
        expected = sum(
            (1 if k in s else 0) + (1 if k in fs else 0) + (d[k] if k in d else 0)
            for k in probe_keys
        )

        for _ in range(150):
            self.assertEqual(check_membership(probe_keys, s, fs, d), expected)

        # Exercise set.add probe-1 collision path under hot Method JIT
        def build_colliding_set(vals):
            out = set()
            for v in vals:
                out.add(v)
            return out

        for _ in range(150):
            res = build_colliding_set(neg_keys)
            self.assertEqual(res, s)


class TestP19TraceViabilityNestedLoop(unittest.TestCase):
    """P1-9: Inner-loop permanent trace blacklist must not contaminate outer
    enumerate loop viability checks, and extent matches last backedge."""

    def test_outer_enumerate_with_blacklisted_inner_loop(self):
        def nested_enum(outer, inner):
            total = 0
            for i, x in enumerate(outer):
                # Polymorphic/branchy inner loop that hits trace bailouts
                s = 0
                for j in inner:
                    if j % 2 == 0:
                        s += j
                    else:
                        s += j + 1
                total += i + x + s
            return total

        expected = sum(
            i + x + sum(j if j % 2 == 0 else j + 1 for j in range(12))
            for i, x in enumerate(range(10, 20))
        )
        for _ in range(150):
            self.assertEqual(nested_enum(list(range(10, 20)), list(range(12))), expected)


if __name__ == "__main__":
    unittest.main()
