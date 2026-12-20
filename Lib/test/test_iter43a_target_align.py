"""Regression tests for Darwin/AArch64 P0 fixes, shared target planners,
and x86-64 / AArch64 codegen parity.
"""

import os
import platform
import struct
import sys
import unittest

from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "jit_memory_info") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("PyJIT is not available")

IS_AARCH64 = platform.machine().lower() in ("aarch64", "arm64")
IS_DARWIN = sys.platform == "darwin"


def _make_return_code(value, pad_to=0):
    """Return minimal machine code for int64_t f(void) { return value; }."""
    if IS_AARCH64:
        # movz x0, #(value & 0xffff); ret
        if not (0 <= value <= 0xFFFF):
            raise ValueError("value out of 16-bit movz range")
        code = struct.pack("<II", 0xD2800000 | (value << 5), 0xD65F03C0)
        pad_unit = struct.pack("<I", 0xD503201F)  # nop
    else:
        # mov eax, imm32; ret
        code = b"\xb8" + struct.pack("<I", value & 0xFFFFFFFF) + b"\xc3"
        pad_unit = b"\x90"
    if pad_to > len(code):
        rem = pad_to - len(code)
        code += pad_unit * (rem // len(pad_unit)) + b"\x90" * (rem % len(pad_unit))
    return code


class MemoryColdIsDataBoundaryTests(unittest.TestCase):
    """Verify cold code allocations around page_size never misclassify as data."""

    def test_cold_code_page_size_boundary_place_and_call(self):
        info0 = capi.jit_memory_info()
        page_size = info0["page_size"]
        # Sizes spanning the exact single-page cold-code boundary:
        # slab (< page_size), exact page_size (previously misclassified as
        # is_data=1 when pool==COLD && count==1), and multi-page (> page_size).
        sizes = [
            max(16, page_size - 32),
            max(16, page_size - 16),
            max(16, page_size - 15),
            max(16, page_size - 1),
            page_size,
            page_size + 1,
            page_size + 16,
            2 * page_size,
        ]
        # Pre-generate payloads before sampling pages_in_use so PYTHON_JIT=always
        # compiling _make_return_code or unittest assertions does not allocate
        # unrelated JIT pages mid-measurement.
        payloads = []
        for idx, sz in enumerate(sizes, start=101):
            code = _make_return_code(idx, pad_to=sz)
            # Ensure exact requested length even on 4B-instruction targets.
            code = code[:sz] if len(code) > sz else code.ljust(sz, b"\x00")
            payloads.append((idx, sz, code))
        before_pages = capi.jit_memory_info()["pages_in_use"]
        placed = []
        results = []
        try:
            for idx, sz, code in payloads:
                res = capi.jit_memory_place_cold(code)
                if res is None:
                    raise AssertionError(f"jit_memory_place_cold failed for size={sz}")
                addr, got_sz = res
                placed.append((addr, got_sz, idx, sz))
            mid_pages = capi.jit_memory_info()["pages_in_use"]
            for addr, _got_sz, expected, sz in placed:
                results.append((capi.jit_memory_call(addr), expected, sz))
        finally:
            for addr, got_sz, _expected, _sz in placed:
                capi.jit_memory_free(addr, got_sz)
        after_pages = capi.jit_memory_info()["pages_in_use"]
        self.assertGreater(mid_pages, before_pages)
        self.assertLessEqual(after_pages, before_pages)
        for got, expected, sz in results:
            self.assertEqual(
                got, expected,
                f"cold block execution mismatch for size={sz}",
            )


class SharedTargetPlannerTests(unittest.TestCase):
    """Exercise shared target/ planners through Method-JIT and Trace-JIT."""

    def test_compare_canonicalization_and_and_zero_test(self):
        def f(xs):
            total = 0
            for x in xs:
                # Constant on LHS triggers compare canonicalization (const op x).
                if 10 < x:
                    total += 1
                if 10 <= x:
                    total += 2
                if 10 > x:
                    total += 4
                if 10 >= x:
                    total += 8
                if 10 == x:
                    total += 16
                if 10 != x:
                    total += 32
                # Bitmask test against zero exercises MatchAndZeroTest folding.
                if (x & 0x5) == 0:
                    total += 64
                if (x & 0x80000000) != 0:
                    total += 128
            return total

        data = [-100, -1, 0, 5, 9, 10, 11, 15, 0x80000000, 0x80000005]
        expected = f(data)
        for _ in range(300):
            self.assertEqual(f(data), expected)

    def test_val_same_and_exact_bool(self):
        sentinel = object()
        other = object()

        def f(items):
            hits = 0
            for x in items:
                if x is None:
                    hits += 1
                if x is not None:
                    hits += 2
                if x is True:
                    hits += 4
                if x is False:
                    hits += 8
                if x is sentinel:
                    hits += 16
                if isinstance(x, bool):
                    hits += 32
                if type(x) is bool:
                    hits += 64
            return hits

        items = [None, True, False, 0, 1, 1.0, "abc", sentinel, other]
        expected = f(items)
        for _ in range(300):
            self.assertEqual(f(items), expected)

    def test_float_operands_and_as_double_folding(self):
        def f(n, seed):
            acc_ff = 0.0
            acc_fi = 0.0
            acc_if = 0.0
            for i in range(n):
                x = seed + i * 0.25
                # float + const float, const float + int, int + const float,
                # float + int, int + float
                acc_ff += x + 1.5
                acc_fi += 2.5 + i
                acc_if += i + 0.5
                acc_ff -= (x * 0.5)
            return acc_ff, acc_fi, acc_if

        expected = f(40, 1.25)
        for _ in range(250):
            self.assertEqual(f(40, 1.25), expected)

    def test_scaled_pow2_div_mod_and_shifts(self):
        def f(vals):
            out = 0
            for v in vals:
                out += (v // 1) + (v // 2) + (v // 4) + (v // 16)
                out += (v % 1) + (v % 2) + (v % 8) + (v % 32)
                out += (v << 0) + (v << 1) + (v << 3)
            return out

        vals = [-100, -17, -8, -1, 0, 1, 7, 8, 33, 1024]
        expected = f(vals)
        for _ in range(300):
            self.assertEqual(f(vals), expected)

    def test_frame_allocate_hole_skipping_and_unbound_local(self):
        # Small frame (<= 12 slots) and large frame (> 12 slots) with both
        # immediately-initialized locals and conditionally-initialized holes.
        def small_callee(a, b, flag):
            c = a + b
            d = a - b
            if flag:
                hole = c * 2
            if flag:
                return hole + d
            return c + d

        def large_callee(a0, a1, a2, flag):
            b0 = a0 + 1
            b1 = a1 + 2
            b2 = a2 + 3
            b3 = b0 + b1
            b4 = b1 + b2
            b5 = b2 + b3
            b6 = b3 + b4
            b7 = b4 + b5
            b8 = b5 + b6
            b9 = b6 + b7
            b10 = b7 + b8
            b11 = b8 + b9
            b12 = b9 + b10
            b13 = b10 + b11
            if flag:
                late0 = b12 + b13
                late1 = late0 + 1
                return late1
            return b12 + b13

        def unbound_callee(flag):
            x = 1
            y = 2
            z = 3
            if flag:
                hole = x + y + z
            return hole  # UnboundLocalError when flag is False

        def driver():
            s = 0
            for i in range(60):
                s += small_callee(i, i + 1, (i & 1) == 0)
                s += large_callee(i, i + 1, i + 2, (i & 1) == 0)
            return s

        expected = driver()
        for _ in range(150):
            self.assertEqual(driver(), expected)
        for _ in range(100):
            self.assertEqual(unbound_callee(True), 6)
            with self.assertRaises(UnboundLocalError):
                unbound_callee(False)

    def test_unicode_ascii_char_and_equal_strings(self):
        ascii_s = "abcdefghijklmnopqrstuvwxyz0123456789"
        latin1_s = "caf\xe9_lat1"
        ucs2_s = "alpha_\u03b1\u03b2\u03b3"
        ucs4_s = "rocket_\U0001f680_end"

        def char_loop(s, idxs):
            out = []
            for i in idxs:
                out.append(s[i])
            return out

        def eq_loop(pairs):
            acc = 0
            for a, b in pairs:
                if a == b:
                    acc += 1
                if a != b:
                    acc += 2
            return acc

        idxs = [0, 1, 5, -1, -2]
        for s in (ascii_s, latin1_s, ucs2_s, ucs4_s):
            exp = [s[i] for i in idxs]
            for _ in range(200):
                self.assertEqual(char_loop(s, idxs), exp)

        # Build dynamically-allocated equal/unequal strings of varied lengths:
        # 0, 1, 7, 8, 15, 16, 33 bytes (ASCII) + non-ASCII.
        pairs = [
            ("", ""),
            ("a", "".join(["a"])),
            ("a", "b"),
            ("1234567", "".join(["123", "4567"])),
            ("1234567", "1234568"),
            ("12345678", "".join(["1234", "5678"])),
            ("12345678", "12345679"),
            ("0123456789abcdefX", "".join(["01234567", "89abcdefX"])),
            ("0123456789abcdefX", "0123456789abcdefY"),
            ("x" * 33, "".join(["x" * 17, "x" * 16])),
            ("x" * 33, "x" * 32 + "y"),
            (latin1_s, "".join(["caf", "\xe9_lat1"])),
            (ucs2_s, "".join(["alpha_", "\u03b1\u03b2\u03b3"])),
        ]
        exp_eq = eq_loop(pairs)
        for _ in range(200):
            self.assertEqual(eq_loop(pairs), exp_eq)

    def test_shared_dealloc_and_freelist_close_paths(self):
        finalized = 0

        class WithDel:
            def __del__(self):
                nonlocal finalized
                finalized += 1

        def churn(n):
            acc = 0
            for i in range(n):
                t1 = (i,)
                t2 = (i, i + 1)
                t3 = (i, i + 1, i + 2)
                s_short = f"k{i}"
                s_long = f"longer_string_payload_{i:010d}_end"
                acc += t1[0] + t2[1] + t3[2] + len(s_short) + len(s_long)
                if (i & 15) == 0:
                    _ = WithDel()
            return acc

        expected = churn(64)
        finalized = 0
        for _ in range(150):
            self.assertEqual(churn(64), expected)
        self.assertEqual(finalized, 150 * 4)

    def test_address_folding_and_scratch_spill_pressure(self):
        def heavy(arr):
            # High live-value pressure across list/tuple/object accesses to
            # exercise scratch_spill reload cache and folded address bases.
            a0 = arr[0]
            a1 = arr[1]
            a2 = arr[2]
            a3 = arr[3]
            a4 = arr[4]
            a5 = arr[5]
            a6 = arr[6]
            a7 = arr[7]
            a8 = arr[8]
            a9 = arr[9]
            a10 = arr[10]
            a11 = arr[11]
            acc = 0
            for i in range(len(arr)):
                v = arr[i]
                acc += v + a0 + a1 + a2 + a3 + a4 + a5
                acc -= a6 + a7 + a8 + a9 + a10 + a11
                arr[i] = v
            return acc

        arr = list(range(1, 25))
        expected = heavy(list(arr))
        for _ in range(200):
            work = list(arr)
            self.assertEqual(heavy(work), expected)
            self.assertEqual(work, arr)


class AbiClassificationTests(unittest.TestCase):
    """Verify C ABI stack-argument classification and Darwin narrow-arg guard."""

    @unittest.skipUnless(hasattr(capi, "trace_abi_classify"),
                         "trace_abi_classify not available")
    def test_stack_arg_classification_and_darwin_narrow_guard(self):
        i8 = ("int", 8, 1)
        i4 = ("int", 4, 1)
        agg16 = ("agg", 16, 0)
        # 4x 16-byte integer aggregates fill all 8 GPRs on AAPCS64 (and 6 GPRs
        # + 16B stack on SysV x86-64), forcing the 5th arg onto the stack on
        # every supported target while staying within _PyTRACE_CS_MAX_ARGS (8).
        layout_wide = capi.trace_abi_classify((tuple([agg16] * 4 + [i8]), (i8,)))
        self.assertIsNotNone(layout_wide)
        self.assertGreaterEqual(layout_wide["stack_bytes"], 8)
        self.assertGreaterEqual(layout_wide["slots"], 1)

        # Narrow (<8B) stack argument: Darwin arm64 packs narrow stack args
        # tightly, so _PyJitAbi_Classify rejects them cleanly until sub-8B
        # stack packing is implemented; Linux x86-64 / AArch64 promote to 8B.
        layout_narrow = capi.trace_abi_classify((tuple([agg16] * 4 + [i4]), (i8,)))
        if IS_AARCH64 and IS_DARWIN:
            self.assertIsNone(layout_narrow)
        else:
            self.assertIsNotNone(layout_narrow)


if __name__ == "__main__":
    unittest.main()
