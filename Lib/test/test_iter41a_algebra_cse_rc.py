"""Behavioral, soundness, and IR/ASM regression tests for Track 41A:
- Declarative value-tag algebra (val.IntScaled(val.FromInlineInt(x)) -> arith.Shl,
  per-operand constant/fact folding and single-operand narrowing on binary type tests)
- Cross-block immutable `init`-field value numbering, baked-global identity/validity
  separation, dominator constant/fact guard folding (`const_guards_folded`), and
  effect-aware late field CSE
- Fact-aware Method-JIT return-epilogue and PEA-temp RC elimination
"""

import gc
import json
import math
import os
import re
import subprocess
import sys
import types
import unittest
import weakref


_MOD_G1 = 10
_MOD_G2 = 20
_MOD_G3 = 30
_MOD_SCALE = 2.5


def _dispatch_vm(ops, xs):
    acc = 0
    for op, x in zip(ops, xs):
        if op == 0:
            acc += x + _MOD_G1
        elif op == 1:
            acc += x + _MOD_G2
        elif op == 2:
            acc += x + _MOD_G3
        elif op == 3:
            acc += len(xs) + _MOD_G1
        else:
            acc += int(_MOD_SCALE) + _MOD_G2 + _MOD_G3
    return acc


def _shared_code_reader(flag):
    a = _SHARED_A
    b = _SHARED_B
    if flag:
        return a + b + len((1, 2, 3))
    return a - b + _SHARED_A


class _Tracked:
    def __init__(self, tag, log):
        self.tag = tag
        self._log = log

    def __del__(self):
        self._log.append(self.tag)


class _Vec3:
    __slots__ = ("x", "y", "z")

    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z


class _Sphere:
    __slots__ = ("cx", "cy", "cz", "r2")

    def __init__(self, cx, cy, cz, r):
        self.cx = cx
        self.cy = cy
        self.cz = cz
        self.r2 = r * r

    def intersect(self, ox, oy, oz, dx, dy, dz, best_t):
        oc = _Vec3(ox - self.cx, oy - self.cy, oz - self.cz)
        b = oc.x * dx + oc.y * dy + oc.z * dz
        c = oc.x * oc.x + oc.y * oc.y + oc.z * oc.z - self.r2
        if c > 0.0 and b > 0.0:
            return -1.0
        disc = b * b - c
        if disc < 0.0:
            return -1.0
        t = -b - math.sqrt(disc)
        if 0.0 < t < best_t:
            return t
        t2 = -b + math.sqrt(disc)
        if 0.0 < t2 < best_t:
            return t2
        return -1.0


class _CustomNum:
    def __init__(self, val):
        self.val = val

    def __lt__(self, other):
        return self.val < other

    def __gt__(self, other):
        return self.val > other

    def __add__(self, other):
        return self.val + other

    def __radd__(self, other):
        return other + self.val


class ValueTagAlgebraTests(unittest.TestCase):
    def test_int51_boundaries_and_scaled_loops(self):
        INT51_MIN = -(1 << 50)
        INT51_MAX = (1 << 50) - 1

        def index_and_scale(n, bias):
            acc = bias
            for i in range(n):
                acc += (i * 3) - 1
            return acc

        def boundary_arith(x):
            a = x + 1
            b = x - 1
            c = a - b
            return (a, b, c)

        for _ in range(250):
            self.assertEqual(index_and_scale(40, 0), sum(i * 3 - 1 for i in range(40)))
            self.assertEqual(index_and_scale(40, -100), -100 + sum(i * 3 - 1 for i in range(40)))

        samples = [
            INT51_MIN - 2,
            INT51_MIN - 1,
            INT51_MIN,
            INT51_MIN + 1,
            -1,
            0,
            1,
            INT51_MAX - 1,
            INT51_MAX,
            INT51_MAX + 1,
            INT51_MAX + 2,
            1 << 62,
            -(1 << 62),
            1 << 80,
        ]
        for _ in range(150):
            for x in samples:
                self.assertEqual(boundary_arith(x), (x + 1, x - 1, 2))

    def test_float_int_constant_predicates_and_edge_values(self):
        def check_float_consts(x, best):
            r = 0
            if 0.0 < x < best:
                r += 1
            if x == 0.0:
                r += 2
            if x < 0.0:
                r += 4
            if x > 1.5:
                r += 8
            return (r, x + 0.0, 0.0 + x, x * 2.0)

        def check_mixed_add(x):
            return (x + 1, 1 + x, x + 1.5, 1.5 + x)

        edge_floats = [
            -0.0,
            0.0,
            -1.0,
            0.5,
            1.5,
            2.5,
            float("inf"),
            float("-inf"),
            float("nan"),
        ]
        for _ in range(200):
            for x in edge_floats:
                r, a, b, c = check_float_consts(x, 2.0)
                want_r = (
                    (1 if (0.0 < x < 2.0) else 0)
                    + (2 if (x == 0.0) else 0)
                    + (4 if (x < 0.0) else 0)
                    + (8 if (x > 1.5) else 0)
                )
                self.assertEqual(r, want_r)
                if math.isnan(x):
                    self.assertTrue(math.isnan(a))
                    self.assertTrue(math.isnan(b))
                    self.assertTrue(math.isnan(c))
                else:
                    self.assertEqual(a, x + 0.0)
                    self.assertEqual(b, 0.0 + x)
                    self.assertEqual(c, x * 2.0)
                    if x == 0.0:
                        # -0.0 + 0.0 == +0.0, -0.0 * 2.0 == -0.0
                        self.assertEqual(math.copysign(1.0, a), 1.0)
                        self.assertEqual(math.copysign(1.0, c), math.copysign(1.0, x))

        # Polymorphic fallback at constant-operand sites (non-inline custom object)
        for _ in range(120):
            self.assertEqual(check_mixed_add(3), (4, 4, 4.5, 4.5))
            self.assertEqual(check_mixed_add(2.5), (3.5, 3.5, 4.0, 4.0))
        cn = _CustomNum(7)
        for _ in range(40):
            self.assertEqual(check_mixed_add(cn), (8, 8, 8.5, 8.5))
            self.assertTrue(0.0 < cn < 10.0)


class CrossBlockInitCseAndGlobalsTests(unittest.TestCase):
    def test_baked_globals_mutation_and_shared_code_object(self):
        global _MOD_G1, _MOD_G2
        ops = [0, 1, 2, 3, 4] * 20
        xs = list(range(len(ops)))
        orig_g1, orig_g2 = _MOD_G1, _MOD_G2
        try:
            for _ in range(200):
                want = sum(
                    (x + _MOD_G1) if op == 0 else
                    (x + _MOD_G2) if op == 1 else
                    (x + _MOD_G3) if op == 2 else
                    (len(xs) + _MOD_G1) if op == 3 else
                    (int(_MOD_SCALE) + _MOD_G2 + _MOD_G3)
                    for op, x in zip(ops, xs)
                )
                self.assertEqual(_dispatch_vm(ops, xs), want)

            # Mutate watched globals after compilation; validity guard must fire
            # and reload the new values without losing identity check soundness.
            _MOD_G1 = 100
            _MOD_G2 = -5
            for _ in range(50):
                want = sum(
                    (x + 100) if op == 0 else
                    (x - 5) if op == 1 else
                    (x + _MOD_G3) if op == 2 else
                    (len(xs) + 100) if op == 3 else
                    (int(_MOD_SCALE) - 5 + _MOD_G3)
                    for op, x in zip(ops, xs)
                )
                self.assertEqual(_dispatch_vm(ops, xs), want)
        finally:
            _MOD_G1, _MOD_G2 = orig_g1, orig_g2

        # Share one PyCodeObject across two distinct __globals__ and __builtins__
        g1 = {"_SHARED_A": 10, "_SHARED_B": 3, "__builtins__": __builtins__}
        g2 = {
            "_SHARED_A": 100,
            "_SHARED_B": 7,
            "__builtins__": {"len": lambda seq: 999},
        }
        f1 = types.FunctionType(_shared_code_reader.__code__, g1, "f1")
        f2 = types.FunctionType(_shared_code_reader.__code__, g2, "f2")

        # Warm up f1 so the compiled code bakes g1 as compile_globals/builtins.
        for _ in range(300):
            self.assertEqual(f1(True), 16)
            self.assertEqual(f1(False), 17)
        # Calling f2 shares the exact same PyCodeObject; identity guard must exit.
        for _ in range(100):
            self.assertEqual(f2(True), 100 + 7 + 999)
            self.assertEqual(f2(False), 100 - 7 + 100)
        # Mutating g1 after warmup must still be visible in f1.
        g1["_SHARED_A"] = 50
        self.assertEqual(f1(True), 56)
        self.assertEqual(f1(False), 97)

    def test_list_size_cse_vs_mutation(self):
        def read_twice_no_mut(a, i, j):
            # Repeated accesses on the same list without intervening mutation
            return a[i] + a[j] + a[i]

        def read_across_append(a, i):
            before = len(a)
            x = a[i]
            a.append(x + 1)
            after = len(a)
            last = a[after - 1]
            return (before, after, last)

        def read_across_pop(a):
            n0 = len(a)
            v = a[n0 - 1]
            a.pop()
            n1 = len(a)
            return (n0, n1, v, a[n1 - 1])

        buf = [10, 20, 30, 40, 50]
        for _ in range(300):
            self.assertEqual(read_twice_no_mut(buf, 1, 3), 80)

        for _ in range(250):
            lst = [1, 2, 3]
            self.assertEqual(read_across_append(lst, 2), (3, 4, 4))
            self.assertEqual(read_across_pop(lst), (4, 3, 4, 3))

        # Shrinking list must still trigger IndexError (stale List.size must NOT survive pop)
        def shrink_and_index(a):
            first = a[0]
            a.clear()
            return first + a[0]

        for _ in range(100):
            with self.assertRaises(IndexError):
                shrink_and_index([42, 99])


class ReturnEpilogueRcSoundnessTests(unittest.TestCase):
    def test_sphere_intersect_inline_and_pea_locals(self):
        s = _Sphere(0.0, 0.0, 5.0, 1.0)
        for _ in range(400):
            t_hit = s.intersect(0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 100.0)
            self.assertAlmostEqual(t_hit, 4.0, places=9)
            t_miss = s.intersect(0.0, 5.0, 0.0, 0.0, 0.0, 1.0, 100.0)
            self.assertEqual(t_miss, -1.0)
            t_behind = s.intersect(0.0, 0.0, 10.0, 0.0, 0.0, 1.0, 100.0)
            self.assertEqual(t_behind, -1.0)
            t_inside = s.intersect(0.0, 0.0, 5.0, 0.0, 0.0, 1.0, 100.0)
            self.assertAlmostEqual(t_inside, 1.0, places=9)

    def test_path_sensitive_mortal_vs_inline_finalizer_order(self):
        log = []

        def mixed_paths(flag, tag):
            x = 1.25
            y = 2.5
            z = x * y
            if flag == 0:
                slot = 3.5 + z
            elif flag == 1:
                slot = _Tracked(tag, log)
            else:
                slot = _Tracked(tag, log)
                return z + 1.0
            a = _Tracked(f"a-{tag}", log)
            return (z + (1.0 if isinstance(slot, float) else 2.0), a.tag)

        for i in range(300):
            log.clear()
            r0 = mixed_paths(0, i)
            self.assertEqual(r0, (4.125, f"a-{i}"))
            self.assertEqual(log, [f"a-{i}"])

            log.clear()
            r1 = mixed_paths(1, i)
            self.assertEqual(r1, (5.125, f"a-{i}"))
            # Both mortal objects must be destroyed before mixed_paths returns.
            self.assertEqual(sorted(log, key=str), sorted([i, f"a-{i}"], key=str))

            log.clear()
            r2 = mixed_paths(2, i)
            self.assertEqual(r2, 4.125)
            self.assertEqual(log, [i])

    def test_exception_and_generator_rc_epilogues(self):
        log = []

        def may_raise(n, fail):
            a = 1.5
            b = n * 2.0
            m = _Tracked(f"m-{n}", log)
            if fail:
                raise ValueError(m.tag)
            return a + b

        for i in range(250):
            log.clear()
            self.assertEqual(may_raise(i, False), 1.5 + i * 2.0)
            self.assertEqual(log, [f"m-{i}"])

            log.clear()
            with self.assertRaises(ValueError):
                may_raise(i, True)
            self.assertEqual(log, [f"m-{i}"])

        def gen_mixed(n):
            acc = 0.0
            m = _Tracked(f"g-{n}", log)
            for k in range(3):
                acc += float(k) + 0.5
                yield (acc, m.tag)
            return acc

        for i in range(150):
            log.clear()
            g = gen_mixed(i)
            self.assertEqual(next(g), (0.5, f"g-{i}"))
            self.assertEqual(log, [])
            g.close()
            self.assertEqual(log, [f"g-{i}"])

    def test_f_locals_mutation_replaces_inline_with_mortal(self):
        log = []

        def poke_caller_locals(tag):
            f = sys._getframe(1)
            f.f_locals["x"] = _Tracked(tag, log)

        def caller(tag, do_poke):
            x = 1.5
            y = x + 2.5
            if do_poke:
                poke_caller_locals(tag)
            return y

        for i in range(250):
            self.assertEqual(caller(i, False), 4.0)

        for i in range(100):
            log.clear()
            self.assertEqual(caller(f"poke-{i}", True), 4.0)
            # The mortal object injected via f_locals MUST be closed on return!
            self.assertEqual(log, [f"poke-{i}"])

    def test_mortal_arg_del_mutates_caller_state(self):
        log = []
        wrefs = []

        class _ArgObj:
            def __init__(self, tag):
                self.tag = tag
                self.val = 3.0

            def __del__(self):
                log.append(self.tag)

        def compute_with_mortal_arg(obj, k):
            a = obj.val + 1.0
            b = a * 2.0
            c = b + float(k)
            if c > 0.0:
                return c
            return -1.0

        for i in range(300):
            o = _ArgObj(i)
            wrefs.append(weakref.ref(o))
            res = compute_with_mortal_arg(o, i)
            self.assertEqual(res, 8.0 + float(i))
            del o
        gc.collect()
        self.assertEqual(len(log), 300)
        self.assertTrue(all(w() is None for w in wrefs))


class MethodJitIrAndAnnotationTests(unittest.TestCase):
    def _run_probe(self, script, extra_env=None):
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "off"
        env["PYTHON_JIT_ANNOTATE"] = "1"
        if extra_env:
            env.update(extra_env)
        r = subprocess.run(
            [sys.executable, "-c", script],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(r.returncode, 0, msg=r.stdout + "\n" + r.stderr)
        return r.stdout, r.stderr

    def test_const_guards_folded_and_return_rc_elided(self):
        probe = """
import json, math, _testinternalcapi

class Vec3:
    __slots__ = ("x", "y", "z")
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z
    def sub(self, o):
        return Vec3(self.x - o.x, self.y - o.y, self.z - o.z)
    def dot(self, o):
        return self.x * o.x + self.y * o.y + self.z * o.z

def inline_return_epilogue(a, b, best):
    x = a + 1.0
    y = b * 2.0
    z = x * x + y * y
    if 0.0 < z < best:
        return z
    if z > 100.0:
        return x + y
    return -1.0

def pea_return_epilogue(p, q, r):
    d = p.sub(q)
    b = d.dot(r)
    c = d.dot(d) - 1.0
    if c > 0.0 and b > 0.0:
        return -1.0
    return b * b - c

v0 = Vec3(0.0, 0.0, 0.0)
v1 = Vec3(0.0, 0.0, 5.0)
v2 = Vec3(0.0, 0.0, 1.0)
for _ in range(20000):
    inline_return_epilogue(1.0, 2.0, 50.0)
    inline_return_epilogue(10.0, 20.0, 50.0)
    inline_return_epilogue(-1.0, -2.0, 1.0)
    pea_return_epilogue(v0, v1, v2)
    pea_return_epilogue(v1, v0, v2)

ann_inl = _testinternalcapi.jit_unit_annotations(inline_return_epilogue.__code__)
ann_pea = _testinternalcapi.jit_unit_annotations(pea_return_epilogue.__code__)
assert ann_inl is not None and ann_pea is not None
print(json.dumps({
    "inl_const_guards_folded": ann_inl["stats"]["const_guards_folded"],
    "pea_const_guards_folded": ann_pea["stats"]["const_guards_folded"],
    "pea_rc_ops_elided": ann_pea["stats"]["rc_ops_elided"],
}))
"""
        stdout, stderr = self._run_probe(
            probe,
            extra_env={"PYTHON_METHOD_DUMP": "ir"},
        )
        data = json.loads(stdout.strip().splitlines()[-1])
        self.assertGreater(data["inl_const_guards_folded"], 0, msg=data)
        self.assertGreater(data["pea_const_guards_folded"], 0, msg=data)
        self.assertGreater(data["pea_rc_ops_elided"], 0, msg=data)
        # Verify constant-operand predicate narrowing eliminated testing constant 0.0/100.0
        self.assertRegex(stderr, r"val\.BothInlineFloat (%[0-9]+), \1\b", msg=stderr[-2000:])
        # In inline_return_epilogue, the first Return.Empty block has all 6 float slots
        # proven inline -> at most 1 own.Close (frame funcobj only, zero slot closes).
        m = re.search(
            r"\[method-jit\] inline_return_epilogue.*?(?=\[method-jit\]|\Z)",
            stderr,
            re.S,
        )
        self.assertIsNotNone(m)
        ret_blk = re.search(
            r"  B\d+ \[hot\] \[w\d+ Return\.Empty\].*?(?=\n  B\d+ \[|\Z)",
            m.group(0),
            re.S,
        )
        self.assertIsNotNone(ret_blk)
        ret_closes = ret_blk.group(0).count("own.Close")
        self.assertLessEqual(ret_closes, 1, msg=ret_blk.group(0))

    def test_cross_block_init_field_and_list_size_cse(self):
        probe = """
import json, _testinternalcapi

G1 = 10
G2 = 20
G3 = 30
G4 = 40

def multi_arm_globals(op, x):
    base = G1
    if op == 0:
        return base + x + G2
    elif op == 1:
        return base + x + G3
    elif op == 2:
        return base + x + G4
    else:
        return base + x + G1

def repeated_list_index(a, i, j):
    return a[i] + a[j] + a[i]

for _ in range(20000):
    multi_arm_globals(0, 1)
    multi_arm_globals(1, 2)
    multi_arm_globals(2, 3)
    multi_arm_globals(3, 4)
    repeated_list_index([1, 2, 3, 4, 5], 1, 3)

ann_glob = _testinternalcapi.jit_unit_annotations(multi_arm_globals.__code__)
ann_list = _testinternalcapi.jit_unit_annotations(repeated_list_index.__code__)
assert ann_glob is not None and ann_list is not None
print(json.dumps({
    "glob_const_guards_folded": ann_glob["stats"]["const_guards_folded"],
}))
"""
        stdout, stderr = self._run_probe(
            probe,
            extra_env={"PYTHON_METHOD_DUMP": "ir"},
        )
        data = json.loads(stdout.strip().splitlines()[-1])
        self.assertGreater(data["glob_const_guards_folded"], 0, msg=data)

        sections = {}
        cur = None
        for line in stderr.splitlines():
            m = re.match(r"\[method-jit\]\s+(\S+)\s+", line)
            if m:
                cur = m.group(1)
                sections[cur] = []
            elif cur is not None:
                sections[cur].append(line)

        def hot_lines(name):
            out = []
            in_hot = False
            for ln in sections.get(name, ()):
                if re.match(r"\s+B\d+\s+\[", ln):
                    in_hot = "[hot]" in ln
                elif in_hot:
                    out.append(ln)
            return out

        glob_hot = hot_lines("multi_arm_globals")
        func_globals_loads = sum(1 for ln in glob_hot if "LoadField Function.globals" in ln)
        # Only the entry check (base = G1) should load Function.globals; the 4 dominated
        # arms must reuse the checked compile_globals without reloading!
        self.assertLessEqual(func_globals_loads, 1, msg="\n".join(glob_hot))

        list_hot = hot_lines("repeated_list_index")
        list_size_loads = sum(1 for ln in list_hot if "LoadField List.size" in ln)
        # Three list indexing operations with no intervening mutation -> CSEs List.size to 1 load!
        self.assertEqual(list_size_loads, 1, msg="\n".join(list_hot))

    def test_dom_opt_licm_preheader_materializes_outer_viter(self):
        # Regression: inner loop LICM preheaders / ext adapters created during
        # dom_opt inside a live outer virtualized enumerate region must route
        # guard exits through viter materialization trampolines (V55/V59).
        def nested_enum(outer, inner):
            total = 0
            for i, x in enumerate(outer):
                s = 0
                for j in inner:
                    if j % 2 == 0:
                        s += j
                    else:
                        s += j + 1
                total += i + x + s
            return total

        outer = list(range(10, 20))
        inner_int = list(range(12))
        expected = sum(
            i + x + sum(j if j % 2 == 0 else j + 1 for j in inner_int)
            for i, x in enumerate(outer)
        )
        for _ in range(150):
            self.assertEqual(nested_enum(outer, inner_int), expected)
        # Also trigger an inner-loop preheader bailout mid-execution so the
        # outer enumerate virtual iterator actually materializes at runtime.
        inner_tuple = tuple(range(12))
        self.assertEqual(nested_enum(outer, inner_tuple), expected)

    def test_viter_done_bid_preserved_across_thread_cfg(self):
        # Regression: mj_is_empty_jump / mj_dedup_empty_exits must never thread
        # edges past a viter boundary (vl->done_bid), even when done_bid has
        # empty/const-only IR jumping into a subsequent loop with a body gate.
        def parse_like(lines, keys):
            found = {}
            for idx, line in enumerate(lines):
                if ":" in line:
                    k, v = line.split(":", 1)
                    found[k.strip()] = (idx, v.strip())
            total = 0
            for k in keys:
                if k in found:
                    total += found[k][0]
            return total

        lines = ["a: 1", "b: 2", "nope", "c: 3"]
        keys = ["a", "c", "missing"]
        for _ in range(150):
            self.assertEqual(parse_like(lines, keys), 3)


if __name__ == "__main__":
    unittest.main()
