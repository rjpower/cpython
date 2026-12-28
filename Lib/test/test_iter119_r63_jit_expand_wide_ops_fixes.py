"""Regression tests for Round-63 PyJIT fixes (Iter 119A):

1. Method JIT `_PyJIT_TPL_CHECK` statically-false `core.Const(0)` guard
   short-circuiting in `Python/jit/method/expand.c` and
   `Python/jit/method/inline_vframe.c` (Neon Bug 1 + inline sibling).
2. `py.Import` (`IMPORT_NAME`) 24-bit `U24` `co_names` index support past 4095
   and 65535 across Eager/Policy/Lazy arms, error retirement, and `marshal`
   round-trip (Neon Bug 2 = Opus Bug 4).
3. `py.PatternClass` (`MATCH_CLASS`) 24-bit `U24` positional sub-pattern count
   without silent `uint16_t` truncation modulo 65536 (Opus Bug 3).
4. Whole-codebase wide-operand audit fixes: 24-bit `IR_BC` decoding of
   `Const.Pool`/`Const.Small` in Method/Trace JIT (`alloc.c`, `intrinsics.c`,
   `plan.c`, `trace/passes/pass.c`) and `py.Const` `U24` past 65535 constants.
"""

import marshal
import math
import sys
import types
import unittest


class TestTplCheckConstZero(unittest.TestCase):
    """Neon Bug 1: statically-false _PyJIT_TPL_CHECK must jump to miss_bid."""

    def _run_global_transition(self, g0, g1, expr, arg_expr="i",
                               iters=1030, mutate_at=1023,
                               mutate_back_at=None, g2=None):
        src = (
            f"G = {g0}\n"
            f"def f(x):\n"
            f"    return {expr}\n"
            f"out = []\n"
            f"for i in range({iters}):\n"
            f"    if i == {mutate_at}:\n"
            f"        G = {g1}\n"
        )
        if mutate_back_at is not None:
            src += (
                f"    elif i == {mutate_back_at}:\n"
                f"        G = {g2}\n"
            )
        src += (
            f"    out.append(f({arg_expr}))\n"
        )
        ns = {}
        exec(compile(src, "<tpl_check_const0>", "exec"), ns)
        return ns["out"]

    def test_minimal_5line_repro(self):
        out = self._run_global_transition("7", "1.5", "x + G", iters=1025, mutate_at=1023)
        self.assertEqual(out[0], 7)
        self.assertEqual(out[1022], 1029)
        self.assertEqual(out[1023], 1024.5)
        self.assertEqual(out[1024], 1025.5)

    def test_always_tierup_transition_and_revert(self):
        big = (1 << 50) + 5
        out = self._run_global_transition(
            "7", "(1 << 50) + 5", "x + G",
            iters=100, mutate_at=30, mutate_back_at=60, g2="11",
        )
        self.assertEqual(out[29], 29 + 7)
        self.assertEqual(out[30], 30 + big)
        self.assertEqual(out[59], 59 + big)
        self.assertEqual(out[60], 60 + 11)
        self.assertEqual(out[99], 99 + 11)

    def test_all_17_specialized_ops_int_float_bigint(self):
        big = (1 << 50) + 5
        cases = [
            # int51 -> bigint
            ("add_int_big", "7", "(1<<50)+5", "x + G", "i", 1029 + big),
            ("sub_int_big", "7", "(1<<50)+5", "x - G", "i", 1029 - big),
            ("mul_int_big", "7", "(1<<50)+5", "x * G", "i", 1029 * big),
            ("floordiv_int_big", "7", "(1<<50)+5", "x // G", "i", 1029 // big),
            ("mod_int_big", "7", "(1<<50)+5", "x % G", "i", 1029 % big),
            ("rshift_int_big", "2", "(1<<50)+5", "G >> 1", "i", big >> 1),
            ("or_int_big", "7", "(1<<50)+5", "x | G", "i", 1029 | big),
            ("xor_int_big", "7", "(1<<50)+5", "x ^ G", "i", 1029 ^ big),
            ("and_int_big", "7", "(1<<50)+5", "x & G", "i", 1029 & big),
            ("lt_int_big", "7", "(1<<50)+5", "x < G", "i", 1029 < big),
            ("eq_int_big", "7", "(1<<50)+5", "x == G", "i", 1029 == big),
            ("ne_int_big", "7", "(1<<50)+5", "x != G", "i", 1029 != big),
            ("ternary_int_big", "7", "(1<<50)+5",
             "(x + G) if (x < G) else (x - G)", "i", 1029 + big),
            # int51 -> float
            ("add_int_flt", "7", "1.5", "x + G", "i", 1029 + 1.5),
            # float -> bigint
            ("add_flt_big", "1.5", "(1<<50)+5", "x + G", "float(i)", float(1029) + big),
            ("mul_flt_big", "1.5", "(1<<50)+5", "x * G", "float(i)", float(1029) * big),
            ("cmp_flt_big", "1.5", "(1<<50)+5", "x < G", "float(i)", float(1029) < big),
        ]
        for name, g0, g1, expr, arg_expr, expected_last in cases:
            with self.subTest(op=name, tier="opt_1023"):
                out = self._run_global_transition(
                    g0, g1, expr, arg_expr=arg_expr, iters=1030, mutate_at=1023,
                )
                self.assertEqual(out[-1], expected_last)
            with self.subTest(op=name, tier="always_30"):
                out = self._run_global_transition(
                    g0, g1, expr, arg_expr=arg_expr, iters=70, mutate_at=30,
                )
                # Compute expected for i=69
                expected_69 = eval(
                    expr, {"G": eval(g1), "x": eval(arg_expr, {"i": 69})},
                )
                self.assertEqual(out[-1], expected_69)

    def test_inlined_callee_tpl_check_const0(self):
        """Sibling fix in Python/jit/method/inline_vframe.c."""
        big = (1 << 50) + 5
        for name, g0, g1, expr, arg_expr in [
            ("inline_add_int_flt", "7", "1.5", "x + G", "i"),
            ("inline_add_int_big", "7", "(1<<50)+5", "x + G", "i"),
            ("inline_rshift_big", "2", "(1<<50)+5", "G >> 1", "i"),
            ("inline_add_flt_big", "1.5", "(1<<50)+5", "x + G", "float(i)"),
        ]:
            for iters, mutate_at in ((1030, 1023), (80, 30)):
                with self.subTest(case=name, mutate_at=mutate_at):
                    src = (
                        f"G = {g0}\n"
                        f"def callee(x):\n"
                        f"    return {expr}\n"
                        f"def caller(x):\n"
                        f"    return callee(x) + 1\n"
                        f"last = None\n"
                        f"for i in range({iters}):\n"
                        f"    if i == {mutate_at}:\n"
                        f"        G = {g1}\n"
                        f"    last = caller({arg_expr})\n"
                    )
                    ns = {}
                    exec(compile(src, "<inline_tpl_check>", "exec"), ns)
                    expected = eval(
                        f"({expr}) + 1",
                        {"G": eval(g1), "x": eval(arg_expr, {"i": iters - 1})},
                    )
                    self.assertEqual(ns["last"], expected)
        self.assertEqual(big, (1 << 50) + 5)


class TestWideImportName(unittest.TestCase):
    """Neon Bug 2 = Opus Bug 4: py.Import with co_names >= 4096 and >= 65536."""

    def _build_name_padding(self, n):
        lines = []
        for i in range(0, n, 500):
            chunk = ", ".join(f"n{j}" for j in range(i, min(i + 500, n)))
            lines.append(f"        ({chunk},)")
        return "\n".join(lines)

    def test_import_and_import_from_past_4095(self):
        pad = self._build_name_padding(4096)
        src = (
            "def f(flag):\n"
            "    if flag:\n"
            f"{pad}\n"
            "    import math\n"
            "    from math import floor, pi\n"
            "    return math.__name__, floor(pi)\n"
        )
        code = compile(src, "<wide_import_4096>", "exec")
        ns = {}
        exec(code, ns)
        fn = ns["f"]
        self.assertGreaterEqual(fn.__code__.co_names.index("math"), 4096)
        self.assertEqual(fn(False), ("math", 3))

        # Verify marshal round-trip & pyc_ir_validate_words acceptance.
        code2 = marshal.loads(marshal.dumps(code))
        ns2 = {}
        exec(code2, ns2)
        self.assertEqual(ns2["f"](False), ("math", 3))

    def test_import_policy_and_lazy_past_4095(self):
        pad = "\n".join(
            "    (" + ", ".join(f"n{j}" for j in range(i, min(i + 500, 4096))) + ",)"
            for i in range(0, 4096, 500)
        )
        src = (
            "if False:\n"
            f"{pad}\n"
            "import math\n"
            "lazy import json\n"
            "res = math.floor(3.9)\n"
        )
        code = compile(src, "<wide_import_policy_lazy>", "exec")
        self.assertGreaterEqual(code.co_names.index("math"), 4096)
        self.assertGreaterEqual(code.co_names.index("json"), 4096)
        ns = {}
        exec(code, ns)
        self.assertEqual(ns["res"], 3)
        self.assertEqual(type(ns["json"]).__name__, "lazy_import")
        exec("out = json.dumps([1, 2])", ns)
        self.assertEqual(ns["out"], "[1, 2]")
        self.assertIs(type(ns["json"]), types.ModuleType)

        # Marshal round-trip
        code2 = marshal.loads(marshal.dumps(code))
        ns2 = {}
        exec(code2, ns2)
        self.assertEqual(ns2["res"], 3)
        self.assertEqual(type(ns2["json"]).__name__, "lazy_import")
        exec("out = json.dumps([1, 2])", ns2)
        self.assertEqual(ns2["out"], "[1, 2]")

    def test_import_error_path_past_4095(self):
        pad = self._build_name_padding(4096)
        src = (
            "def f(flag):\n"
            "    if flag:\n"
            f"{pad}\n"
            "    import _nonexistent_iter119a_mod\n"
            "    return _nonexistent_iter119a_mod\n"
        )
        ns = {}
        exec(compile(src, "<wide_import_err>", "exec"), ns)
        self.assertGreaterEqual(
            ns["f"].__code__.co_names.index("_nonexistent_iter119a_mod"), 4096,
        )
        with self.assertRaises(ModuleNotFoundError):
            ns["f"](False)

    def test_import_past_65535(self):
        # Exercises full 24-bit U24 name index (> UINT16_MAX) with no 16-bit wrap.
        pad = self._build_name_padding(65540)
        src = (
            "def f(flag):\n"
            "    if flag:\n"
            f"{pad}\n"
            "    import math\n"
            "    from math import floor\n"
            "    return math.__name__, floor(4.8)\n"
        )
        code = compile(src, "<wide_import_65540>", "exec")
        ns = {}
        exec(code, ns)
        fn = ns["f"]
        idx = fn.__code__.co_names.index("math")
        self.assertGreaterEqual(idx, 65540)
        self.assertEqual(fn(False), ("math", 4))

        code2 = marshal.loads(marshal.dumps(code))
        ns2 = {}
        exec(code2, ns2)
        self.assertEqual(ns2["f"](False), ("math", 4))


class TestWidePatternClass(unittest.TestCase):
    """Opus Bug 3: MATCH_CLASS positional count >= 65536 must not truncate."""

    def test_match_class_66000_positional(self):
        src = (
            "class C: pass\n"
            "def g1(v):\n"
            "    match v:\n"
            "        case C(" + "_," * 66000 + "):\n"
            "            return 'matched'\n"
            "    return 'no'\n"
        )
        code = compile(src, "<match_class_66000>", "exec")
        ns = {}
        exec(code, ns)
        with self.assertRaises(TypeError) as cm:
            ns["g1"](ns["C"]())
        self.assertIn("66000 given", str(cm.exception))

        # Marshal round-trip
        code2 = marshal.loads(marshal.dumps(code))
        ns2 = {}
        exec(code2, ns2)
        with self.assertRaises(TypeError) as cm2:
            ns2["g1"](ns2["C"]())
        self.assertIn("66000 given", str(cm2.exception))

    def test_match_class_65536_positional_not_zero(self):
        src = (
            "class C:\n"
            "    __match_args__ = ('a',)\n"
            "    a = 1\n"
            "def g2(v):\n"
            "    match v:\n"
            "        case C(" + "_," * 65536 + "):\n"
            "            return 'matched'\n"
            "    return 'no'\n"
        )
        ns = {}
        exec(compile(src, "<match_class_65536>", "exec"), ns)
        with self.assertRaises(TypeError) as cm:
            ns["g2"](ns["C"]())
        self.assertIn("65536 given", str(cm.exception))


class TestWideConstPoolAuditFixes(unittest.TestCase):
    """Whole-codebase audit: 24-bit IR_BC decoding for Const.Pool/Const.Small."""

    def _const_pad_lines(self, n):
        # Assign individual constants so the peephole constant folder cannot
        # collapse them into a single tuple constant.
        return "\n".join(f"        _p = 'c_{j}'" for j in range(n))

    def test_fixed_map_and_dict_get_const_past_4095(self):
        # Exercises Python/jit/method/lower/alloc.c:821 and intrinsics.c:846
        pad = self._const_pad_lines(4100)
        src = (
            "def f(d, flag):\n"
            "    if flag:\n"
            f"{pad}\n"
            "    m = {'wide_k1': 11, 'wide_k2': 22}\n"
            "    return m['wide_k1'] + m['wide_k2'] + d.get('wide_k1', 7)\n"
        )
        ns = {}
        exec(compile(src, "<wide_const_map>", "exec"), ns)
        fn = ns["f"]
        self.assertGreaterEqual(fn.__code__.co_consts.index("wide_k1"), 4096)
        d = {"wide_k1": 100}
        for _ in range(1200):
            self.assertEqual(fn(d, False), 133)
        self.assertEqual(fn({}, False), 40)

    def test_viter_slice_const_past_4095(self):
        # Exercises Python/jit/method/plan.c:1886 (virtual slice iterator)
        pad = self._const_pad_lines(4100)
        src = (
            "def f(seq, flag):\n"
            "    if flag:\n"
            f"{pad}\n"
            "    s = 0\n"
            "    for x in seq[1:5]:\n"
            "        s += x\n"
            "    return s\n"
        )
        ns = {}
        exec(compile(src, "<wide_const_slice>", "exec"), ns)
        fn = ns["f"]
        seq = [10, 20, 30, 40, 50, 60]
        for _ in range(1200):
            self.assertEqual(fn(seq, False), 20 + 30 + 40 + 50)

    def test_const_pool_past_65535(self):
        # Exercises py.Const(index: U24) past 65535 constants + marshal round-trip
        lines = ["def f(flag):", "    if flag:"]
        lines.extend(f"        _p = 'k{j}'" for j in range(65540))
        lines.append("    return 'sentinel_65540'")
        code = compile("\n".join(lines), "<wide_const_65540>", "exec")
        ns = {}
        exec(code, ns)
        fn = ns["f"]
        self.assertGreaterEqual(fn.__code__.co_consts.index("sentinel_65540"), 65536)
        self.assertEqual(fn(False), "sentinel_65540")

        code2 = marshal.loads(marshal.dumps(code))
        ns2 = {}
        exec(code2, ns2)
        self.assertEqual(ns2["f"](False), "sentinel_65540")


if __name__ == "__main__":
    unittest.main()
