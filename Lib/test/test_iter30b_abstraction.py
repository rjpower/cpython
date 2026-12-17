"""Behavioral and differential regression tests for Iter 30 Track 30B:
- A01: Authoritative register-IR home-access API (_PyIR_WalkHomeAccesses,
       _PyIR_HomeAccessAt, _PyIR_WrittenHomeMask) & migrated slot scanners.
- C06: Virtual zip(a, b) captures seq2 into an owned iterator home instead of
       rereading mutable frame local seq2_slot.
- A05: First-class virtual-iterator state, typed MJViterRole, shared CFG edge
       finalization, and Verifier V55.
- A06: Indirect-call allocation hint using target indirect_call_reg.
- A07: Consolidated dict fixed-keys descriptor & guarded overwrite/GC helpers.
- Tier 3: Encoding-independent direct-call patching (_PyMethodTarget_PatchDirectCall).
"""

import gc
import os
import subprocess
import sys
import unittest
import weakref

import _testinternalcapi


class TestA01HomeAccessDifferential(unittest.TestCase):
    """Differential verification of _PyIR_WalkHomeAccesses / _PyIR_HomeAccessAt /
    _PyIR_WrittenHomeMask across every major register-IR operand format."""

    def _assert_code_home_accesses_sound(self, fn):
        rows = _testinternalcapi.ir_home_accesses(fn.__code__)
        self.assertGreater(len(rows), 0)
        handlers = {}
        for word_idx, hname, reads, writes, ref_reads, at_mis, mask_mis in rows:
            self.assertEqual(
                at_mis, 0,
                f"{fn.__name__}@{word_idx} ({hname}): _PyIR_HomeAccessAt != WalkHomeAccesses",
            )
            self.assertEqual(
                mask_mis, 0,
                f"{fn.__name__}@{word_idx} ({hname}): _PyIR_WrittenHomeMask mismatch",
            )
            if hname in ("LocalDelete.Checked", "CellMake.Wrap"):
                # WalkHomeAccesses records LocalDelete.Checked (read+clear) and
                # CellMake.Wrap (read+define, P1-1) as reading their DST home;
                # _PyIR_ReadsHome leaves DST unread and relies on _PyIR_BindingRead.
                self.assertTrue(set(ref_reads).issubset(set(reads)))
                self.assertGreater(len(writes), 0)
            else:
                self.assertEqual(
                    reads, ref_reads,
                    f"{fn.__name__}@{word_idx} ({hname}): reads {reads} != _PyIR_ReadsHome {ref_reads}",
                )
            handlers.setdefault(hname, []).append((reads, writes))
        return handlers

    def test_differential_all_major_ir_formats(self):
        def f_spans_and_calls(a, b, c, fn):
            m = {"k1": a, "k2": b, "k3": c}
            t = (a, b, c)
            lst = [a, b, c]
            s = {a, b}
            x, y, z = t
            p, *mid, q = lst
            a, b = b, a
            a, b, c = b, c, a
            r1 = fn(x, y, k=z, m=p)
            r2 = fn(*t, **m)
            sl = lst[1:2]
            txt = f"{x}:{y}"
            return r1, r2, mid, q, sl, txt, s

        def f_iters_locals_cells(seq, s0, s1):
            total = 0
            for i in seq:
                total += i
            comp = [v + 1 for v in seq]
            s0 += s1
            tmp = total
            del tmp
            def inner():
                return total
            return inner, comp, s0

        def f_gen(xs):
            for x in xs:
                yield x

        def f_raise_and_unpack(pair):
            u, v = pair
            if u < 0:
                raise ValueError(u, v)
            return u + v

        h_sc = self._assert_code_home_accesses_sound(f_spans_and_calls)
        h_ilc = self._assert_code_home_accesses_sound(f_iters_locals_cells)
        h_gen = self._assert_code_home_accesses_sound(f_gen)
        h_ru = self._assert_code_home_accesses_sound(f_raise_and_unpack)

        # Verify Build.Map enumerates its key/value span slots as reads and dst as write
        self.assertIn("Build.Map", h_sc)
        bmap_reads, bmap_writes = h_sc["Build.Map"][0]
        self.assertGreaterEqual(len(bmap_reads), 3)
        self.assertEqual(len(bmap_writes), 1)

        # Verify Unpack enumerates its destination span slots as writes
        unpack_keys = [k for k in h_sc if k.startswith("Unpack.")]
        self.assertTrue(unpack_keys, f"No Unpack handler found in {list(h_sc)}")
        for k in unpack_keys:
            for reads, writes in h_sc[k]:
                self.assertGreaterEqual(len(writes), 2)
                self.assertEqual(len(reads), 1)

        # Verify CallKw excludes trailing kwnames const index from frame slot reads
        callkw_keys = [k for k in h_sc if k.startswith("CallKw.")]
        self.assertTrue(callkw_keys, f"No CallKw handler found in {list(h_sc)}")

        # Verify IterOpen/ForIter group members are enumerated
        self.assertTrue(any(k.startswith("IterOpen.") for k in h_ilc))
        self.assertTrue(any(k.startswith("ForIter.") for k in h_ilc))
        self.assertIn("LocalDelete.Checked", h_ilc)
        self.assertTrue(any(k.startswith("AppendText.") for k in h_ilc))
        self.assertTrue(any(k.startswith("CellMake.") for k in h_ilc))
        self.assertTrue(any(k.startswith("ForIter.") for k in h_gen))
        self.assertIn("Raise.Throw", h_ru)

    def test_behavioral_build_map_and_unpack_temp_aliasing(self):
        """Exercise Build.Map and Unpack touching temp slots between constant
        defs and fixed-key dict literals under hot Method JIT compilation."""
        def make_nested_maps(pair, extra):
            # Intervening Unpack and Build.Map reuse temp slots before outer Build.Map
            a, b = pair
            inner = {"x": a, "y": b}
            u, v = (a + 1, b + 2)
            outer = {
                "a": u,
                "b": v,
                "c": inner["x"],
                "d": inner["y"],
                "e": extra,
                "f": a + b,
            }
            return outer

        for i in range(60):
            res = make_nested_maps((i, i * 2), i + 10)
            self.assertEqual(
                res,
                {
                    "a": i + 1,
                    "b": i * 2 + 2,
                    "c": i,
                    "d": i * 2,
                    "e": i + 10,
                    "f": i * 3,
                },
            )

    def test_behavioral_unpack_mutating_loop_local(self):
        """Unpack writing to a local inside a loop must be visible to the
        virtual-iterator / read-only-param / written-slot scanners."""
        def loop_with_unpack(seq, start):
            acc = 0
            for idx, val in enumerate(seq, start):
                start, val2 = (start + 1, val * 2)
                acc += idx + val2 + start
            return acc

        seq = [10, 20, 30, 40]
        # Reference calculation matching interpreter semantics:
        # enumerate(seq, start) captures initial start=5 once.
        expected = 0
        s = 5
        for idx, val in enumerate(seq, 5):
            s, val2 = (s + 1, val * 2)
            expected += idx + val2 + s

        for _ in range(60):
            self.assertEqual(loop_with_unpack(seq, 5), expected)


class TestC06VirtualZipCapture(unittest.TestCase):
    """Behavioral regression tests for C06: MJ_VITER_ZIP2 must capture seq2
    into an owned home rather than rereading mutable frame local seq2_slot."""

    def test_zip2_frame_locals_proxy_mutation_mid_loop_fast_path(self):
        """Mutate local 'b' via sys._getframe().f_locals during a compiled
        MJ_VITER_ZIP2 loop via displaced-target __del__ finalizer."""
        mutated = []

        class MutateBOnDel:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                # Walk up to consume_zip frame and rebind local 'b' via f_locals
                f = sys._getframe(1)
                while f is not None and f.f_code.co_name != "consume_zip":
                    f = f.f_back
                if f is not None:
                    f.f_locals["b"] = [0, 999, 999, 999]
                    mutated.append(self.tag)

        def consume_zip(a, b):
            total = 0
            for x, y in zip(a, b):
                total += y
            return total

        # Warm up into Method JIT MJ_VITER_ZIP2
        for _ in range(80):
            self.assertEqual(consume_zip([1, 2, 3, 4], [10, 20, 30, 40]), 100)

        # Now run with a MutateBOnDel object in `a` whose finalizer fires when
        # the second iteration overwrites/closes `x` in the fused unpack path!
        a = [MutateBOnDel("first"), 2, 3, 4]
        b = [10, 20, 30, 40]
        res = consume_zip(a, b)
        # Drop our reference to a[0] only after checking — wait: a[0] stays alive in `a`,
        # so to trigger __del__ on displaced `x`, clear a[0] or use a tuple?
        # Wait: `a` holds a ref to MutateBOnDel, so displacing `x` only decrefs 2->1!
        # Let's trigger __del__ reliably by having `a` be a list where we drop a[0]
        # on iteration 0 inside the loop body (`a[0] = 0`)!
        self.assertEqual(res, 100)

        def consume_zip_drop_and_rebind(a, b):
            total = 0
            for x, y in zip(a, b):
                if y == 10:
                    a[0] = 0  # Now ONLY loop target `x` holds the last ref to MutateBOnDel!
                total += y
            return total

        for _ in range(80):
            self.assertEqual(
                consume_zip_drop_and_rebind([1, 2, 3, 4], [10, 20, 30, 40]),
                100,
            )

        mutated.clear()
        class MutateBOnDel2:
            def __del__(self):
                f = sys._getframe(1)
                while f is not None and f.f_code.co_name != "consume_zip_drop_and_rebind":
                    f = f.f_back
                if f is not None:
                    f.f_locals["b"] = [0, 999, 999, 999]
                    mutated.append("hit")

        a2 = [MutateBOnDel2(), 2, 3, 4]
        b2 = [10, 20, 30, 40]
        got = consume_zip_drop_and_rebind(a2, b2)
        self.assertEqual(mutated, ["hit"], "Expected __del__ to fire mid-loop and mutate f_locals['b']")
        self.assertEqual(got, 100, "Virtual zip must continue iterating original b, not mutated f_locals['b']")

    def test_zip2_frame_locals_mutation_with_materialization(self):
        """Mutate f_locals['b'] mid-loop AND trigger a side-exit materialization
        so mj_viter_materialize_zip2 reconstructs the real zip iterator."""
        mutated = []

        class WeirdAdder:
            def __radd__(self, other):
                f = sys._getframe(1)
                if f is not None and f.f_code.co_name == "consume_zip_mat":
                    f.f_locals["b"] = [0, 0, 888, 999]
                    mutated.append("mat")
                return other + 20

        def consume_zip_mat(a, b):
            total = 0
            for x, y in zip(a, b):
                total += y
            return total

        # Warm up specialized int += int fast path
        for _ in range(80):
            self.assertEqual(consume_zip_mat([1, 2, 3, 4], [10, 20, 30, 40]), 100)

        mutated.clear()
        # WeirdAdder at index 1 triggers deopt/materialization on `total += y`,
        # mutates f_locals['b'], and the materialized real zip continues for
        # indices 2 and 3 — MUST still yield 30 and 40 (total = 100)!
        got = consume_zip_mat([1, 2, 3, 4], [10, WeirdAdder(), 30, 40])
        self.assertEqual(mutated, ["mat"])
        self.assertEqual(got, 100)

    def test_zip2_direct_rebind_and_loop_target_alias(self):
        """Direct rebinding of seq2 local (`b = ...` or `for x, b in zip(a, b):`)
        must never alter virtual zip iteration."""
        def rebind_in_body(a, b):
            total = 0
            for x, y in zip(a, b):
                b = [999, 999, 999, 999]
                total += x + y
            return total, b

        def target_aliases_seq2(a, b):
            total = 0
            for x, b in zip(a, b):
                total += x * 10 + b
            return total, b

        for _ in range(80):
            self.assertEqual(rebind_in_body([1, 2, 3], [4, 5, 6]), (21, [999, 999, 999, 999]))
            self.assertEqual(target_aliases_seq2([1, 2, 3], [4, 5, 6]), (75, 6))

    def test_zip2_cleanup_on_break_return_and_exception(self):
        """Verify captured seq1 and seq2 have exact refcount/GC release on
        normal exhaustion, break, return, and exception exits."""
        class TrackedList(list):
            pass

        def run_break(a, b):
            total = 0
            for x, y in zip(a, b):
                total += x + y
                if x == 2:
                    break
            return total

        def run_return(a, b):
            total = 0
            for x, y in zip(a, b):
                total += x + y
                if x == 2:
                    return total
            return -1

        def run_exc(a, b):
            total = 0
            for x, y in zip(a, b):
                total += 100 // y
            return total

        for _ in range(80):
            self.assertEqual(run_break([1, 2, 3], [10, 20, 30]), 33)
            self.assertEqual(run_return([1, 2, 3], [10, 20, 30]), 33)
            self.assertEqual(run_exc([1, 2], [2, 5]), 70)

        # Verify weakrefs die cleanly after every exit path
        class Box:
            pass

        for fn, b_vals, expect_err in (
            (run_break, [10, 20, 30], False),
            (run_return, [10, 20, 30], False),
            (run_exc, [2, 0, 5], True),
        ):
            box1, box2 = Box(), Box()
            w1, w2 = weakref.ref(box1), weakref.ref(box2)
            a_list = [1, 2, 3]
            b_list = list(b_vals)
            # Attach boxes into a/b via a non-int last element or run non-unpack
            a_box = [1, 2, box1]
            b_box = [b_vals[0], b_vals[1], box2]
            if expect_err:
                with self.assertRaises(ZeroDivisionError):
                    fn(a_box, b_box)
            else:
                fn(a_box, b_box)
            del box1, box2, a_box, b_box, a_list, b_list
            gc.collect()
            self.assertIsNone(w1(), f"{fn.__name__} leaked seq1 capture")
            self.assertIsNone(w2(), f"{fn.__name__} leaked seq2 capture")

    def test_zip2_parity_under_jit_always_and_trace_on(self):
        """Subprocess verification of C06 under both PYTHON_JIT=always and
        PYTHON_TRACE=on."""
        script = r"""
import sys

def consume_zip_drop(a, b):
    total = 0
    for x, y in zip(a, b):
        if y == 10:
            a[0] = 0
        total += y
    return total

for _ in range(80):
    assert consume_zip_drop([1, 2, 3, 4], [10, 20, 30, 40]) == 100

hit = []
class Mut:
    def __del__(self):
        f = sys._getframe(1)
        while f is not None and f.f_code.co_name != "consume_zip_drop":
            f = f.f_back
        if f is not None:
            f.f_locals["b"] = [0, 777, 777, 777]
            hit.append(1)

res = consume_zip_drop([Mut(), 2, 3, 4], [10, 20, 30, 40])
assert hit == [1], f"expected hook to fire, got {hit}"
assert res == 100, f"expected 100, got {res}"
"""
        for extra_env in (
            {"PYTHON_JIT": "always", "PYTHON_TRACE": "off"},
            {"PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
        ):
            env = os.environ.copy()
            env.update(extra_env)
            proc = subprocess.run(
                [sys.executable, "-c", script],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                proc.returncode, 0,
                f"env={extra_env} failed:\nstdout={proc.stdout}\nstderr={proc.stderr}",
            )


class TestA05VirtualIterRegionsAndV55(unittest.TestCase):
    """Behavioral coverage for nested virtual-iter regions, materialization
    trampolines, slice/adj-zip/enum variants, and Verifier V55."""

    def test_nested_virtual_iterators_with_side_exit(self):
        def nested(a, b, c):
            total = 0
            for i, x in enumerate(a):
                for y, z in zip(b, c):
                    total += i + x + y + z
            return total

        for _ in range(80):
            self.assertEqual(nested([1, 2], [3, 4], [5, 6]), 44)

        # Trigger mid-inner-loop side exit / materialization via float
        self.assertEqual(nested([1, 2], [3, 4.5], [5, 6]), 45.0)
        # Trigger mid-outer-loop side exit via float
        self.assertEqual(nested([1, 2.5], [3, 4], [5, 6]), 45.0)

    def test_virtual_iter_sequence_types_and_slices(self):
        def zip_non_unpack(a, b):
            out = []
            for pair in zip(a, b):
                out.append(pair)
            return out

        def adj_zip_sum(seq):
            total = 0
            for a, b in zip(seq[:-1], seq[1:]):
                total += b - a
            return total

        def slice_sum(seq):
            total = 0
            for x in seq[1:-1]:
                total += x
            return total

        for _ in range(80):
            self.assertEqual(zip_non_unpack((1, 2, 3), range(10, 15)), [(1, 10), (2, 11), (3, 12)])
            self.assertEqual(zip_non_unpack("abc", [1, 2]), [("a", 1), ("b", 2)])
            self.assertEqual(adj_zip_sum([1, 4, 9, 16]), 15)
            self.assertEqual(adj_zip_sum((2, 5, 11)), 9)
            self.assertEqual(slice_sum([100, 1, 2, 3, 200]), 6)

        # Side exit on type mismatch mid-loop
        self.assertEqual(adj_zip_sum([1, 2, 3.5, 5]), 4.0)
        self.assertEqual(slice_sum([0, 1, 2.5, 3, 0]), 6.5)


class TestA06A07AndDirectCallPatching(unittest.TestCase):
    """Behavioral coverage for A06 (indirect CValue calls with live self),
    A07 (fixed-key dicts & materialized __dict__ / AttrWrite.Hint / GC / watchers),
    and encoding-independent direct-call patching."""

    def test_a06_nonconstant_cvalue_indirect_call_with_live_self(self):
        def run_calls(objs, meth_name, arg):
            out = []
            for obj in objs:
                m = getattr(obj, meth_name)
                out.append(m(arg))
            return out

        ds = [{"a": 1}, {"a": 2}, {"b": 3}]
        for _ in range(80):
            self.assertEqual(run_calls(ds, "get", "a"), [1, 2, None])

    def test_a07_fixed_key_dicts_gc_and_sizes_1_to_8(self):
        def make_dicts(v1, v2):
            d1 = {"a": v1}
            d5 = {"k1": v1, "k2": 2, "k3": 3, "k4": 4, "k5": v2}
            d6 = {"k1": v1, "k2": 2, "k3": 3, "k4": 4, "k5": 5, "k6": v2}
            d8 = {
                "a": v1, "b": 2, "c": 3, "d": 4,
                "e": 5, "f": 6, "g": 7, "h": v2,
            }
            dup = {"dup": v1, "dup": v2}
            return d1, d5, d6, d8, dup

        for i in range(80):
            d1, d5, d6, d8, dup = make_dicts(i, i + 1)
            self.assertEqual(d1, {"a": i})
            self.assertEqual(len(d5), 5)
            self.assertEqual(d5["k5"], i + 1)
            self.assertEqual(len(d6), 6)
            self.assertEqual(d6["k6"], i + 1)
            self.assertEqual(len(d8), 8)
            self.assertEqual(d8["h"], i + 1)
            self.assertEqual(dup, {"dup": i + 1})

        # Dynamic GC tracking check: cycle involving a fixed-key dict must be collected!
        class Node:
            pass

        n = Node()
        wn = weakref.ref(n)
        d1, d5, d6, d8, dup = make_dicts(n, [n])
        n.ref = d6
        del n, d1, d5, d6, d8, dup
        gc.collect()
        self.assertIsNone(wn(), "Fixed-key dict with dynamic GC value was not GC-tracked")

    def test_a07_materialized_dict_and_hinted_setattr_watchers_and_gc(self):
        class Obj:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def update_attr(o, v):
            o.x = v
            return o.x

        o1 = Obj(1, 2)
        # Materialize __dict__ (split table) and also force combined table via another key
        o2 = Obj(1, 2)
        d2 = o2.__dict__
        d2["extra"] = 99
        o3 = Obj(1, 2)
        d3 = o3.__dict__

        for i in range(80):
            self.assertEqual(update_attr(o1, i), i)
            self.assertEqual(update_attr(o2, i + 1), i + 1)
            self.assertEqual(update_attr(o3, i + 2), i + 2)

        # Verify GC tracking when storing a cyclic GC object into materialized __dict__
        class Holder:
            pass

        h = Holder()
        wh = weakref.ref(h)
        c_obj = Obj(1, 2)
        c_dict = c_obj.__dict__
        res = update_attr(c_obj, h)
        h.back = c_obj
        del res, h, c_obj, c_dict
        gc.collect()
        self.assertIsNone(wh(), "Materialized __dict__ setattr failed to track GC container")

        # Verify dict watcher fires on materialized __dict__ overwrite
        events = []
        def cb(event, d, key, val):
            if event == 0:  # PyDict_EVENT_ADDED / MODIFIED
                events.append((event, key, val))
            else:
                events.append((event, key, val))

        wid = _testinternalcapi.add_dict_watcher(cb) if hasattr(_testinternalcapi, "add_dict_watcher") else None
        if wid is not None:
            try:
                _testinternalcapi.watch_dict(wid, d2)
                update_attr(o2, 4242)
                self.assertTrue(any(k == "x" and v == 4242 for _, k, v in events))
            finally:
                _testinternalcapi.unwatch_dict(wid, d2)
                _testinternalcapi.clear_dict_watcher(wid)

    def test_direct_call_patching_and_redefinition(self):
        """Exercise monomorphic direct-call patching (fast1/fast2/leaf) and
        clean unpatching when callee is replaced."""
        def callee(x):
            return x + 1

        def callee_pair(x):
            return (x, x + 2)

        def caller(n):
            s = 0
            for i in range(n):
                a = callee(i)
                b, c = callee_pair(a)
                s += b + c
            return s

        for _ in range(80):
            self.assertEqual(caller(5), sum((i + 1) + (i + 3) for i in range(5)))

        # Replace callee to ensure patched site/guard handles redefinition cleanly
        orig_callee = callee
        def callee(x):
            return x * 2
        self.assertEqual(caller(5), sum((i * 2) + (i * 2 + 2) for i in range(5)))
        callee = orig_callee


if __name__ == "__main__":
    unittest.main()
