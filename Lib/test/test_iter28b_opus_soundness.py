"""Regression tests for Iter 28B-Clean:
Claude Opus cold architectural review P0 soundness fixes (P0-1..P0-6),
P1 pit-of-success cleanups (PEA dead-spill, PEA clone frames, LICM frozen
dominator tree, aux-edge single source), and Method-JIT IR Verifier V45-V49.
"""

import gc
import os
import subprocess
import sys
import textwrap
import threading
import unittest


def run_child(code, *, jit="always", trace="off"):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    proc = subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"child failed (rc={proc.returncode}, jit={jit}, trace={trace})\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout.strip()


class TestP01ForIterMulAndMaskDomInvalidation(unittest.TestCase):
    """P0-1: foriter_idx mutates CFG edges in mj_fuse_mul_and_mask; dominator
    tree must be invalidated so PEA never proves regions on a stale tree."""

    def test_mul_mask_fusion_followed_by_pea_tuple_and_list(self):
        def f(xs, a, b, mode):
            acc = 0
            for x in xs:
                # Triggers Binary.Int_NB_MULTIPLY + Binary.Int_NB_AND fusion
                # (rewriting succ[0] to bypass tick / inline AND block) in the
                # same method as PEA-sunk temporary tuples/lists.
                h = ((x * a) & 0xFFFFFFFF) ^ ((x * b) & 0x7FFFFFFF)
                pair = (h, x + 1)
                if mode:
                    tmp = [pair[0], pair[1]]
                    acc = (acc + tmp[0] + tmp[1]) & 0xFFFFFFFF
                else:
                    acc = (acc + pair[0] - pair[1]) & 0xFFFFFFFF
            return acc

        xs = list(range(1, 64))
        expected_t = sum((((x * 2654435761) & 0xFFFFFFFF) ^ ((x * 2246822519) & 0x7FFFFFFF)) + (x + 1) for x in xs) & 0xFFFFFFFF
        expected_f = sum((((x * 2654435761) & 0xFFFFFFFF) ^ ((x * 2246822519) & 0x7FFFFFFF)) - (x + 1) for x in xs) & 0xFFFFFFFF
        for _ in range(40):
            self.assertEqual(f(xs, 2654435761, 2246822519, True), expected_t)
            self.assertEqual(f(xs, 2654435761, 2246822519, False), expected_f)

        # Overflow path (>51-bit product) must still match exact Python semantics
        big = 1 << 55
        expected_big = ((((big * 3) & 0xFFFFFFFF) ^ ((big * 5) & 0x7FFFFFFF)) + (big + 1)) & 0xFFFFFFFF
        self.assertEqual(f([big], 3, 5, True), expected_big)

    def test_foriter_dict_set_tuple_and_mul_mask(self):
        def f_dict(d, mult):
            s = 0
            for k in d:
                s = (s + ((k * mult) & 0xFFFF)) & 0xFFFFFF
            return s

        def f_set(st, mult):
            s = 0
            for k in st:
                s = (s + ((k * mult) & 0xFFFF)) & 0xFFFFFF
            return s

        d = {i: i * 2 for i in range(40)}
        st = set(range(40))
        want = sum((i * 17) & 0xFFFF for i in range(40)) & 0xFFFFFF
        for _ in range(40):
            self.assertEqual(f_dict(d, 17), want)
            self.assertEqual(f_set(st, 17), want)


class TestP02DomOptChangeReportingAndEpochs(unittest.TestCase):
    """P0-2: dom_opt must report changes whenever cfg_changed or epoch seeding
    mutates the CFG/IR (including always_uncounted_slots-only cross-block paths)."""

    def test_always_uncounted_and_ro_param_epoch_seeding(self):
        class Box:
            x = 10

        def helper(v):
            return v + 1

        def f(box, n):
            # box is a read-only parameter (ro_slots candidate), total is
            # always uncounted (int) across a loop and fast_call return.
            total = 0
            for i in range(n):
                total += box.x + helper(i)
            return total

        b = Box()
        want = sum(10 + i + 1 for i in range(25))
        for _ in range(40):
            self.assertEqual(f(b, 25), want)

        # Mutate type attribute to invalidate type_epoch and force deopt/guard
        Box.x = 20
        want2 = sum(20 + i + 1 for i in range(25))
        self.assertEqual(f(b, 25), want2)


class TestP03KeeperAwarenessAndV46(unittest.TestCase):
    """P0-3 & V46: mj_replace_ref, _PyMethodOpt_DceBlock, and RC use walks must
    preserve keeper references and never erase a live keeper to Const I64 0."""

    def test_borrowed_field_keeper_liveness_across_rc_and_dce(self):
        class Holder:
            def __init__(self, a, b):
                self.a = a
                self.b = b

        def f(h, lst, flag):
            # Mixes attribute loads, list indexing, redundant loads, and dead
            # temps so RC elision, slot forwarding, and DCE run together.
            x = h.a
            y = h.b
            dead_tmp = (x, y)
            z = lst[0]
            if flag:
                r = x + y + z
            else:
                r = h.a + lst[0]
            return r

        h = Holder("ab", "cd")
        lst = ["ef"]
        for _ in range(50):
            self.assertEqual(f(h, lst, True), "abcdef")
            self.assertEqual(f(h, lst, False), "abef")
        gc.collect()


class TestP04PeaConstBranchPostMerge(unittest.TestCase):
    """P0-4: PEA must NOT fold const_branch_succ on pre-merge state when a
    diamond sets a slot to two different constants before the join branches."""

    def test_diamond_short_arm_vs_long_arm_const_slot_branch_tuple(self):
        def f(cond, x, y):
            t = (x, y)
            if cond:
                # Shorter arm discovered first: sets flag = 1
                flag = 1
            else:
                # Longer arm with extra control flow: sets flag = 0
                a = x + 1
                if a > -1000:
                    b = a + 1
                else:
                    b = a + 2
                if b > -1000:
                    flag = 0
                else:
                    flag = 0
            # Join block branches on `flag` while `t` is still live in PEA!
            if flag:
                return t[0] + 100
            else:
                return t[1] + 200

        for _ in range(60):
            self.assertEqual(f(True, 7, 9), 107)
            self.assertEqual(f(False, 7, 9), 209)

    def test_diamond_short_arm_vs_long_arm_const_slot_branch_list(self):
        def f(cond, x, y):
            lst = [x, y]
            if cond:
                sel = 0
            else:
                k = x * 2
                if k >= 0:
                    m = k + 1
                else:
                    m = k - 1
                if m != 999999:
                    sel = 1
                else:
                    sel = 1
            if sel:
                return lst[1] * 3
            else:
                return lst[0] * 5

        for _ in range(60):
            self.assertEqual(f(True, 4, 11), 20)
            self.assertEqual(f(False, 4, 11), 33)

    def test_diamond_const_branch_instance_pea(self):
        class Pt:
            __slots__ = ("x", "y")
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def f(cond, a, b):
            p = Pt(a, b)
            if cond:
                pick = 1
            else:
                u = a + 3
                if u > -100:
                    v = u + 1
                else:
                    v = u + 2
                if v != -99999:
                    pick = 0
                else:
                    pick = 0
            if pick:
                return p.x + 10
            return p.y + 20

        for _ in range(60):
            self.assertEqual(f(True, 5, 8), 15)
            self.assertEqual(f(False, 5, 8), 28)


class TestP05RcManyGuardFixupsPerGuard(unittest.TestCase):
    """P0-5: mj_apply_guard_fixups must not silently drop fixups #17..64 on a
    single guard when >16 dup-elided temporaries are live across a deopt."""

    def test_more_than_16_live_temps_across_single_deopt_guard(self):
        # Create 22 live heap-allocated objects (distinct strings) bound in
        # locals and copied into a single large expression whose final guard
        # deopts when `boom` switches from int to float/str.
        def make_vals(n):
            return [f"obj_{i}_{n}" for i in range(22)]

        def f(vals, gate):
            v0, v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, \
                v11, v12, v13, v14, v15, v16, v17, v18, v19, v20, v21 = vals
            # Keep 22 distinct temp copies live across a guarded int op on gate
            t = (
                v0, v1, v2, v3, v4, v5, v6, v7, v8, v9, v10,
                v11, v12, v13, v14, v15, v16, v17, v18, v19, v20, v21,
                gate + 1,
            )
            return len(t), t[0], t[21], t[22]

        vals = make_vals(1)
        for _ in range(50):
            self.assertEqual(f(vals, 10), (23, "obj_0_1", "obj_21_1", 11))

        # Trigger deopt on `gate + 1` with float and custom __add__ object
        self.assertEqual(f(vals, 2.5), (23, "obj_0_1", "obj_21_1", 3.5))

        class CustomInt:
            def __add__(self, other):
                return 999

        self.assertEqual(f(vals, CustomInt()), (23, "obj_0_1", "obj_21_1", 999))
        # Verify no refcount corruption or underflow on cleanup
        del vals
        gc.collect()


class TestP06MultiThreadedJitCompileAndPatch(unittest.TestCase):
    """P0-6: Concurrent JIT compilation, code sealing, and call-site patching
    across threads must maintain clean W^X / memory state."""

    def test_concurrent_compile_and_call_patching(self):
        errors = []

        def worker(tid):
            try:
                ns = {}
                exec(
                    f"""
def leaf_{tid}(x):
    return x * 2 + {tid}

def caller_{tid}(n):
    s = 0
    for i in range(n):
        s += leaf_{tid}(i)
    return s
""",
                    ns,
                )
                fn = ns[f"caller_{tid}"]
                want = sum(i * 2 + tid for i in range(30))
                for _ in range(40):
                    if fn(30) != want:
                        raise AssertionError(f"mismatch in thread {tid}")
            except BaseException as exc:
                errors.append(exc)

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=30)
            self.assertFalse(t.is_alive())
        self.assertEqual(errors, [])


class TestP1PeaDeadSpillCloneFramesAndLicmDisjoint(unittest.TestCase):
    """P1-3, P1-4, P1-5, P1-6, and V45-V49 verifier coverage."""

    def test_pea_cloned_inlined_blocks_and_fast_ret(self):
        def inner(a, b):
            return a + b

        def f(cond, x, y):
            t = (x, y)
            if cond:
                z = inner(t[0], 1)
            else:
                z = inner(t[1], 2)
            # Post-join return exercises cloned join + fast_ret + frame metadata
            return (z, t[0] + t[1])

        for _ in range(50):
            self.assertEqual(f(True, 3, 4), (4, 7))
            self.assertEqual(f(False, 3, 4), (6, 7))

    def test_licm_adjacent_sibling_loops_and_2d_memoryview(self):
        def f(mv1, mv2, n, obj):
            s1 = 0
            for i in range(n):
                s1 += mv1[i, 0] + obj.k
            s2 = 0
            for j in range(n):
                s2 += mv2[j, 1] + obj.k
            return s1 + s2

        class Obj:
            def __init__(self, k):
                self.k = k

        b1 = bytearray(range(40))
        b2 = bytearray(range(100, 140))
        mv1 = memoryview(b1).cast("B", shape=(20, 2))
        mv2 = memoryview(b2).cast("B", shape=(20, 2))
        obj = Obj(5)
        want = sum(mv1[i, 0] + 5 for i in range(15)) + sum(mv2[j, 1] + 5 for j in range(15))
        for _ in range(50):
            self.assertEqual(f(mv1, mv2, 15, obj), want)

        # Trigger deopt/bailout mid-loop via shape change / out-of-bounds
        with self.assertRaises(IndexError):
            f(mv1, mv2, 25, obj)

    def test_v48_must_raise_cases_and_v45_exit_dispatch(self):
        out = run_child(
            """
            def always_raises(x):
                # CASES-based call whose paths all raise -> exercises V48
                try:
                    return 1 // x
                finally:
                    tmp = (x, x + 1)
                    del tmp

            def gen_dispatch(n):
                for i in range(n):
                    yield i * 2

            for _ in range(40):
                try:
                    always_raises(0)
                except ZeroDivisionError:
                    pass
                assert list(gen_dispatch(6)) == [0, 2, 4, 6, 8, 10]
            print("OK")
            """,
            jit="always",
            trace="off",
        )
        self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()
