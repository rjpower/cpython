"""Values through ownership ops, and refcounts by facts (jit.md §4.7, §6.8).

A value and its own.Dup are one word with two owners: CSE, the memory rules
and the alias rule see one value, and the ownership states stay distinct for
pass 7.  own.Dup and own.Close lower by their operand's facts.  A Dup/Close
pair cancels when its source stays alive in between, and a list store whose
slot the trace loaded knows its old item.

Traces are built by hand in the kernel form, as test_trace_opt builds them.
"""

import ctypes
import platform
import struct
import sys
import textwrap
import unittest

from test.support import import_helper, script_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "trace_optimize") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("the tracing JIT is not available")
from test import test_trace_backend as backend
from test import test_trace_opt as opt
from test.test_trace_backend import I, run_kernel
from test.test_trace_opt import ALL, LIST_KERNEL_WRITTEN, REFCOUNT, as_input, ops, optimize

HARNESS = backend.HARNESS
# The owned-mask immediate of the generic count test (Py_OWNED_MASK)
OWNED_MASK = (0xFFFF << 48 | 3).to_bytes(8, "little")
IS_AARCH64 = platform.machine().lower() in ("aarch64", "arm64")
# A Py_REF_DEBUG build counts through calls (_PyTrace_RefDup and
# _PyTrace_RefClose), so the lowering's code shapes are of other builds
REF_DEBUG = hasattr(sys, "gettotalrefcount")


def has_owned_mask_test(code):
    """Whether `code` contains the generic Py_OWNED_MASK (0xffff000000000003)
    test: an 8-byte literal on x86-64, or a 4-byte logical-immediate TST
    (ANDS XZR, Xn, #0xffff000000000003 -> 0xf250441f | (rn << 5)) on AArch64."""
    if OWNED_MASK in code:
        return True
    if IS_AARCH64:
        for i in range(0, len(code) - 3, 4):
            insn = struct.unpack_from("<I", code, i)[0]
            if (insn & 0xFFFFFC1F) == 0xF250441F:
                return True
    return False


def code_of(trace):
    info = capi.trace_code_info(trace)
    code = ctypes.string_at(info["entry"], info["size"])
    if info["cold_size"]:
        code += ctypes.string_at(info["cold_entry"], info["cold_size"])
    return code


def list_arg():
    return [I("trace.Arg", imm=0, rep="ptr")]


class IdentityTests(unittest.TestCase):
    """CSE and the memory rules see through own.Dup"""

    def test_checks_on_a_dup_are_its_sources(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),             # 0 a list
            I("val.IsObject", 0),                                          # 1
            I("core.Guard", 1, snap=0),                                   # 2
            I("val.AsObject", 0),                                          # 3
            I("obj.LoadField", 3, field="Object.type", imm=-1),            # 4
            I("core.Const", imm=id(list), rep="ptr"),                     # 5
            I("arith.Eq", 4, 5),                                           # 6
            I("core.Guard", 6, snap=0),                                   # 7
            I("obj.LoadField", 3, field="List.size", imm=-1),              # 8
            I("own.Dup", 0, own="owned"),                                  # 9
            I("val.AsObject", 9),                                          # 10: is 3
            I("obj.LoadField", 10, field="Object.type", imm=-1),           # 11: is 4
            I("arith.Eq", 11, 5),                                          # 12: is 6
            I("core.Guard", 12, snap=1),                                  # 13: proven
            I("obj.LoadField", 10, field="List.size", imm=-1),             # 14: is 8
            I("trace.Result", 14, imm=0),
            I("trace.Result", 8, imm=1),
            I("own.Close", 9, snap=0),
            I("trace.Return"),
        ]
        snaps = [dict(word=0), dict(word=0, releases=[9])]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        names = ops(out)
        self.assertEqual(names.count("val.AsObject"), 1)
        self.assertEqual(names.count("obj.LoadField"), 2)
        self.assertEqual(names.count("core.Guard"), 2)
        self.assertGreaterEqual(out["stats"]["pure_cse"], 2)
        self.assertEqual(out["stats"]["guards_elided"], 1)
        # The Dup and its Close cancel: the source is a kernel's borrow
        self.assertNotIn("own.Dup", names)
        self.assertNotIn("own.Close", names)
        t = capi.trace_compile(as_input(out["instructions"]), out["snapshots"])
        items = [1, 2, 3]
        status, outs, _ = run_kernel(t, HARNESS.object_word(items))
        self.assertEqual(status, 0)
        self.assertEqual(outs[:2], (3, 3))


def count_kernel(word_ins, guard=()):
    """A kernel that duplicates its word argument, or the word word_ins
    makes, and closes the copy: own.Dup and own.Close left in (no refcount
    pass), with the facts the guard instructions prove"""
    ins = [I("trace.Arg", imm=0, rep="word", own="borrowed")] + list(word_ins)
    w = len(ins) - 1
    for g in guard:
        ins.append(dict(g, args=tuple(w if a is None else a for a in g["args"])))
    ins += [I("own.Dup", w, own="owned")]
    d = len(ins) - 1
    ins += [I("val.Same", d, 0), I("trace.Result", len(ins), imm=0),
            I("own.Close", d, snap=0), I("trace.Return")]
    return ins


class LoweringTests(unittest.TestCase):
    """own.Dup and own.Close by their operand's facts"""

    def compile(self, ins):
        snaps = [dict(word=0)]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps, passes=ALL & ~REFCOUNT)
        self.assertIsNone(out["verify_after"], out)
        self.assertIn("own.Dup", ops(out))
        return capi.trace_compile(as_input(out["instructions"]), out["snapshots"])

    def run_counts(self, t, obj):
        before = sys.getrefcount(obj)
        for _ in range(3):
            status, outs, _ = run_kernel(t, HARNESS.object_word(obj))
            self.assertEqual(status, 0)
            self.assertEqual(outs[0], 1)
        self.assertEqual(sys.getrefcount(obj), before)

    def test_unknown_word_tests_null_and_tags(self):
        t = self.compile(count_kernel([]))
        if not REF_DEBUG:
            self.assertTrue(has_owned_mask_test(code_of(t)))
        self.run_counts(t, [])

    def test_object_tests_the_immortal_tag_only(self):
        is_object = [I("val.IsObject", None), I("core.Guard", 1, snap=0)]
        t = self.compile(count_kernel([], guard=is_object))
        generic = self.compile(count_kernel([]))
        if not REF_DEBUG:
            self.assertFalse(has_owned_mask_test(code_of(t)))
            # On AArch64, generic tests Py_OWNED_MASK in a single 4-byte TST
            # logical immediate, so adding an explicit IsObject guard + exit
            # stub is not smaller than generic even though OWNED_MASK is gone.
            if not IS_AARCH64:
                self.assertLess(capi.trace_code_info(t)["code_size"],
                                capi.trace_code_info(generic)["code_size"])
        self.run_counts(t, [])
        self.run_counts(t, None)        # an immortal object: its tag skips the count

    def test_counted_constant_counts_bare(self):
        "A constant's bits prove its word counted: no test at all"
        keep = []
        const = [I("core.Const", imm=HARNESS.object_word(keep), rep="word",
                   own="borrowed")]
        bare = self.compile(count_kernel(const))
        is_object = [I("val.IsObject", None), I("core.Guard", 1, snap=0)]
        tagged = self.compile(count_kernel([], guard=is_object))
        if not REF_DEBUG:
            self.assertFalse(has_owned_mask_test(code_of(bare)))
            self.assertLess(capi.trace_code_info(bare)["code_size"],
                            capi.trace_code_info(tagged)["code_size"])
        before = sys.getrefcount(keep)
        for _ in range(3):
            status, _, _ = run_kernel(bare, HARNESS.object_word([]))
            self.assertEqual(status, 0)
        self.assertEqual(sys.getrefcount(keep), before)

    def test_uncounted_word_counts_nothing(self):
        is_int = [I("val.BothInlineInt", None, None), I("core.Guard", 1, snap=0)]
        t = self.compile(count_kernel([], guard=is_int))
        unknown = self.compile(count_kernel([]))
        self.assertFalse(has_owned_mask_test(code_of(t)))
        self.assertLess(capi.trace_code_info(t)["code_size"],
                        capi.trace_code_info(unknown)["code_size"])
        status, outs, _ = run_kernel(t, HARNESS.int_word(5))
        self.assertEqual((status, outs[0]), (0, 1))


class CancellationTests(unittest.TestCase):
    """Pass 5's pairs"""

    def owned_pair(self, between=()):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="owned"),        # 0
            I("own.Dup", 0, own="owned"),                          # 1
            *between,
        ]
        n = len(ins)
        ins += [
            I("val.Same", 1, 0),                                   # n
            I("own.Close", 1, snap=0),                             # n + 1
            I("trace.Result", n, imm=0),
            I("own.Close", 0, snap=1),
            I("trace.Return"),
        ]
        return ins

    def test_pair_on_an_owned_source(self):
        ins = self.owned_pair()
        snaps = [dict(word=0, releases=[0]), dict(word=0)]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["pairs"], 1)
        self.assertEqual(ops(out).count("own.Close"), 1)

    def test_owned_pair_with_a_home_counts_it(self):
        """A home of the duplicate becomes a counted (DUP) home of its
        source; the source stays a release"""
        ins = self.owned_pair(between=[I("val.IsObject", 0), I("core.Guard", 2, snap=2)])
        snaps = [dict(word=0, releases=[0]), dict(word=0),
                 dict(word=0, homes=[(0, 1)], releases=[0])]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["pairs"], 1)
        guard = next(d for d in out["instructions"] if d["op"] == "core.Guard")
        homes = out["snapshots"][guard["snap"]]["homes"]
        self.assertEqual(len(homes), 1)
        self.assertEqual(homes[0][1], 0)
        self.assertEqual(homes[0][3], "dup")

    def test_pair_across_a_store_to_another_field(self):
        "A store that cannot reach the keeper's field leaves the pair"
        ins = [
            *opt.LIST_KERNEL[:6],
            I("core.Phi", 3, 18),                                # 6 i
            I("core.Phi", 3, 19),                                # 7 count
            *opt.LIST_KERNEL[8:13],
            I("obj.LoadField", 0, field="List.size"),             # 13
            I("obj.StoreField", 0, 13, field="List.size"),        # 14: not List.items
            I("core.Const", imm=0, rep="size"),                  # 15
            I("val.Same", 12, 1),                                 # 16
            I("own.Close", 12, snap=0),                           # 17
            I("arith.Add", 6, 4),                                 # 18
            I("arith.Add", 7, 16),                                # 19
        ]
        snaps = [dict(word=0)]
        self.assertIsNone(capi.trace_verify(ins, snaps, True))
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["pairs"], 1)
        self.assertNotIn("own.Dup", ops(out))

    def test_borrowed_item_stays_owned_when_its_list_is_written(self):
        ins, snaps = LIST_KERNEL_WRITTEN, [dict(word=0), dict(word=0, releases=[12])]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        self.assertEqual(out["stats"]["pairs"], 0)
        self.assertIn("own.Dup", ops(out))

    def test_pass7_rejects_an_unbalanced_result(self):
        out = optimize(opt.LIST_KERNEL, [dict(word=0)], passes=ALL & ~REFCOUNT)
        self.assertIsNone(out["verify_after"], out)
        ins = as_input(out["instructions"])
        # The Dup without its Close: an owner neither spent nor carried
        close = next(i for i, d in enumerate(ins) if d["op"] == "own.Close")
        ins[close] = I("core.Const", imm=0, rep="size")
        msg = capi.trace_verify(ins, out["snapshots"], True)
        self.assertIsNotNone(msg)
        self.assertIn("neither spent nor carried", msg)

    def test_pass7_rejects_a_counted_home_of_a_spent_owner(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="owned"),        # 0
            I("own.Close", 0, snap=0),                             # 1
            I("val.IsObject", 0),                                  # 2
            I("core.Guard", 2, snap=1),                           # 3
            I("trace.Return"),
        ]
        snaps = [dict(word=0), dict(word=0, homes=[(0, 0, 0, "dup")])]
        msg = capi.trace_verify(ins, snaps, True)
        self.assertIsNotNone(msg)


class OldItemTests(unittest.TestCase):
    """A list store whose slot the trace loaded knows its old item"""

    def store_kernel(self, write_between=False):
        ins = [
            I("trace.Arg", imm=0, rep="ptr"),                      # 0 list
            I("trace.Arg", imm=1, rep="word", own="uncounted"),    # 1 new item
            I("core.Const", imm=0, rep="size"),                   # 2
            I("obj.LoadField", 0, 2, field="List.items",
              own="borrowed", keeper=0),                            # 3 old item
            I("val.BothInlineFloat", 3, 3),                        # 4
            I("core.Guard", 4, snap=0),                           # 5
        ]
        if write_between:
            ins += [I("obj.StoreField", 0, 2, 1, field="List.items", own="owned"),
                    I("own.Close", 6, snap=0)]
        s = len(ins)
        ins += [
            I("obj.StoreField", 0, 2, 1, field="List.items", own="owned"),   # s
            I("own.Close", s, snap=0),                                      # s + 1
            I("trace.Result", 4, imm=0),
            I("trace.Return"),
        ]
        return ins, s

    def test_old_item_is_the_loaded_float(self):
        ins, s = self.store_kernel()
        snaps = [dict(word=0)]
        out = optimize(ins, snaps)
        self.assertIsNone(out["verify_after"], out)
        store = next(d for d in out["instructions"] if d["op"] == "obj.StoreField")
        self.assertEqual(out["instructions"][store["keeper"]]["field"], "List.items")
        self.assertNotIn("own.Close", ops(out))
        items = [2.5, 1.0]
        t = capi.trace_compile(as_input(out["instructions"]), out["snapshots"])
        status, outs, _ = run_kernel(t, id(items), HARNESS.float_word(7.0))
        self.assertEqual((status, outs[0]), (0, 1))
        self.assertEqual(items, [7.0, 1.0])

    def test_written_slot_forgets_its_item(self):
        ins, s = self.store_kernel(write_between=True)
        out = optimize(ins, [dict(word=0)])
        self.assertIsNone(out["verify_after"], out)
        # The first store's old item is the float; the second's is the
        # first's value, which no load names: its close stays
        stores = [d for d in out["instructions"] if d["op"] == "obj.StoreField"]
        self.assertNotEqual(stores[0]["keeper"], -1)
        self.assertEqual(stores[1]["keeper"], -1)
        self.assertEqual(ops(out).count("own.Close"), 1)

    def test_pass7_rejects_a_false_old_item(self):
        ins, s = self.store_kernel()
        ins.insert(3, I("core.Const", imm=1, rep="size"))          # 3: another index
        ins = [dict(d, args=tuple(a + (a >= 3) for a in d.get("args", ())))
               for d in ins]
        ins[4]["keeper"] = 0
        store = s + 1
        ins[store]["keeper"] = 4
        ins[store]["args"] = (0, 3, 1)
        msg = capi.trace_verify(ins, [dict(word=0)], True)
        self.assertIsNotNone(msg)
        self.assertIn("no load of its access", msg)

    def test_visible_list_store_closes_no_float(self):
        # v1[0] -= x: obj.ListItemRef loads the item, and the store's old
        # item is that load, an inline float, so the store closes nothing
        script = textwrap.dedent("""
            import _testinternalcapi as t
            t.trace_configure(-1, 0)
            def advance(pairs, n, dt):
                for i in range(n):
                    for (v1, m1) in pairs:
                        v1[0] -= dt * m1
            pairs = [([1.0, 2.0], 0.5), ([4.0, 5.0], 0.25)]
            advance(pairs, 2000, 0.001)
            print(t.trace_compile_last()["trace"])
            print(pairs[0][0][0] < 1.0, pairs[1][0][0] < 4.0)
        """)
        res = script_helper.assert_python_ok("-c", script, __isolated=False,
                                             PYTHON_JIT="always", PYTHON_TRACE="always")
        lines = res.out.decode().splitlines()
        self.assertEqual(lines[-1], "True True")
        stores = [line for line in lines if "SetItem.ListIndex" in line]
        self.assertTrue(stores, res.out)
        for line in stores:
            self.assertIn("obj.StoreField List.items", line)
            self.assertNotIn("own.Close", line)


KERNELS = """
    import sys
    def advance(pairs, bodies, n, dt):
        for i in range(n):
            for (([x1, y1, z1], v1, m1), ([x2, y2, z2], v2, m2)) in pairs:
                dx = x1 - x2
                dy = y1 - y2
                dz = z1 - z2
                mag = dt * ((dx * dx + dy * dy + dz * dz) ** (-1.5))
                b1m = m1 * mag
                b2m = m2 * mag
                v1[0] -= dx * b2m
                v1[1] -= dy * b2m
                v1[2] -= dz * b2m
                v2[0] += dx * b1m
                v2[1] += dy * b1m
                v2[2] += dz * b1m
            for (r, [vx, vy, vz], m) in bodies:
                r[0] += dt * vx
                r[1] += dt * vy
                r[2] += dt * vz
    bodies = [([1.0 * k, 2.0 - k, 0.5 * k], [0.1, -0.2 * k, 0.3], 1.0 + k) for k in range(4)]
    pairs = [(bodies[a], bodies[b]) for a in range(4) for b in range(a + 1, 4)]
    advance(pairs, bodies, 3000, 0.001)
    print([round(c, 9) for b in bodies for c in b[0] + b[1]])

    def eval_A(i, j):
        return 1.0 / ((i + j) * (i + j + 1) // 2 + i + 1)
    def part_A_times_u(u):
        out = []
        for i in range(len(u)):
            s = 0.0
            for j, u_j in enumerate(u):
                s += eval_A(i, j) * u_j
            out.append(s)
        return out
    u = [1.0] * 60
    for _ in range(20):
        u = part_A_times_u(u)
        m = max(u)
        u = [x / m for x in u]
    print([round(x, 9) for x in u[:5]])

    from math import sqrt
    class Point:
        def __init__(self, i):
            self.x = x = float(i)
            self.y = x * 3.0
            self.z = (x * x) / 2
        def normalize(self):
            norm = sqrt(self.x * self.x + self.y * self.y + self.z * self.z)
            self.x /= norm
            self.y /= norm
            self.z /= norm
    points = [Point(i) for i in range(1, 2000)]
    for p in points:
        p.normalize()
    print(round(sum(p.x + p.y + p.z for p in points), 9))
    print(sys.getrefcount(points[0]), sys.getrefcount(bodies[0][1]))
"""

UNBOUND_AT_ENTRY = """
    class C:
        pass

    def g(items):
        n = 0
        for st in items:
            if st is not None:
                x = C() if st else None
            n += 1
        return n

    items = [None] * 64 + [1] * 64
    print(sum(g(items) for _ in range(500)))
"""


class KernelTests(unittest.TestCase):
    """nbody, spectral_norm and float give the interpreter's results"""

    def test_kernels(self):
        source = textwrap.dedent(KERNELS)
        want = script_helper.assert_python_ok("-c", source, PYTHON_JIT="off",
                                              PYTHON_TRACE="off").out
        for mode in ("on", "always", "exits", "deopt"):
            with self.subTest(mode=mode):
                got = script_helper.assert_python_ok("-c", source, PYTHON_JIT="on",
                                                     PYTHON_TRACE=mode).out
                self.assertEqual(got, want)

    def test_unbound_local_at_entry(self):
        # The trace is entered on iterations that have not bound x: its
        # entry guard proves x an object only once x is present, so the
        # close of x's old value at the store never reads a NULL word
        source = textwrap.dedent(UNBOUND_AT_ENTRY)
        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                got = script_helper.assert_python_ok("-c", source, PYTHON_JIT="on",
                                                     PYTHON_TRACE=mode).out
                self.assertEqual(got, b"64000\n")


if __name__ == "__main__":
    unittest.main()
