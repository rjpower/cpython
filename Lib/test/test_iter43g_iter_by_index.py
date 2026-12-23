"""Regression tests for inline obj.IterByIndex predicate lowering (x86-64 + AArch64).

Exercises built-in index-iterated sequences (both refcounted and immortal),
subclasses with and without custom __iter__ (including dynamic __iter__
mutation after JIT compilation), legacy __getitem__-only sequences, classes
defining both __getitem__ and __iter__, non-indexed iterables, polymorphic
loops, and machine-code verification that obj.IterByIndex emits zero C calls.
"""

import json
import os
import platform
import re
import shutil
import subprocess
import sys
import textwrap
import unittest

from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")
if not hasattr(capi, "jit_memory_info") or capi.jit_memory_info() is None:
    raise unittest.SkipTest("PyJIT is not available")


class PlainSubList(list):
    pass


class PlainSubTuple(tuple):
    pass


class PlainSubStr(str):
    pass


class PlainSubBytes(bytes):
    pass


class PlainSubByteArray(bytearray):
    pass


class ListWithCustomIter(list):
    iter_calls = 0

    def __iter__(self):
        type(self).iter_calls += 1
        for x in reversed(list(list.__iter__(self))):
            yield ("custom_list", x)


class TupleWithCustomIter(tuple):
    iter_calls = 0

    def __iter__(self):
        type(self).iter_calls += 1
        for x in range(len(self)):
            yield ("custom_tuple", tuple.__getitem__(self, x) * 10)


class StrWithCustomIter(str):
    iter_calls = 0

    def __iter__(self):
        type(self).iter_calls += 1
        for ch in str.__iter__(self):
            yield ch.upper() + "!"


class BytesWithCustomIter(bytes):
    iter_calls = 0

    def __iter__(self):
        type(self).iter_calls += 1
        for b in bytes.__iter__(self):
            yield b + 1000


class ByteArrayWithCustomIter(bytearray):
    iter_calls = 0

    def __iter__(self):
        type(self).iter_calls += 1
        for b in bytearray.__iter__(self):
            yield b + 2000


class GetItemOnlySeq:
    def __init__(self, data):
        self._data = data
        self.getitem_calls = 0

    def __getitem__(self, idx):
        self.getitem_calls += 1
        if idx < 0 or idx >= len(self._data):
            raise IndexError(idx)
        return self._data[idx]


class BothGetItemAndIterSeq:
    def __init__(self, data):
        self._data = data
        self.iter_calls = 0
        self.getitem_calls = 0

    def __getitem__(self, idx):
        self.getitem_calls += 1
        raise AssertionError("__getitem__ must not be called when __iter__ is defined")

    def __iter__(self):
        self.iter_calls += 1
        for item in self._data:
            yield ("iter", item)


def _collect_all(seq):
    out = []
    for item in seq:
        out.append(item)
    return out


def _sum_ints(seq):
    total = 0
    for item in seq:
        total += item
    return total


class IterByIndexSemanticsTests(unittest.TestCase):
    """Verify bit-for-bit semantic parity with _PyType_IteratesByIndex."""

    def test_builtin_index_iter_types_refcounted_and_immortal(self):
        def drive(seq):
            out = []
            for x in seq:
                out.append(x)
            return out

        cases = [
            # Refcounted built-ins
            ([1, 2, 3, 4], [1, 2, 3, 4]),
            ((10, 20, 30), [10, 20, 30]),
            ("hello_" + "world", list("hello_world")),
            ("caf\xe9", ["c", "a", "f", "\xe9"]),
            ("\u03b1\u03b2\u03b3", ["\u03b1", "\u03b2", "\u03b3"]),
            ("\U0001f680\U0001f681", ["\U0001f680", "\U0001f681"]),
            (range(5), [0, 1, 2, 3, 4]),
            (range(10, 0, -3), [10, 7, 4, 1]),
            (range(0), []),
            (bytes(range(4)), [0, 1, 2, 3]),
            (bytearray(b"xyz"), [120, 121, 122]),
            # Immortal / singleton built-ins (Py_TAG_REFCNT == 1)
            ((), []),
            ("", []),
            ("a", ["a"]),
            (b"", []),
        ]
        for _ in range(250):
            for seq, expected in cases:
                self.assertEqual(drive(seq), expected)

    def test_subclasses_without_custom_iter(self):
        def drive(seq):
            out = []
            for x in seq:
                out.append(x)
            return out

        cases = [
            (PlainSubList([1, 2, 3]), [1, 2, 3]),
            (PlainSubTuple((4, 5, 6)), [4, 5, 6]),
            (PlainSubStr("abc"), ["a", "b", "c"]),
            (PlainSubBytes(b"AB"), [65, 66]),
            (PlainSubByteArray(b"CD"), [67, 68]),
        ]
        for _ in range(250):
            for seq, expected in cases:
                self.assertEqual(drive(seq), expected)

    def test_subclasses_overriding_iter_never_use_index_path(self):
        def drive(seq):
            out = []
            for x in seq:
                out.append(x)
            return out

        ListWithCustomIter.iter_calls = 0
        TupleWithCustomIter.iter_calls = 0
        StrWithCustomIter.iter_calls = 0
        BytesWithCustomIter.iter_calls = 0
        ByteArrayWithCustomIter.iter_calls = 0

        # Warm up with plain index-iterated containers first so the loop
        # specializes to IterOpen.Indexed / ForIter.Indexed (obj.IterByIndex),
        # then feed custom-__iter__ subclasses through the same compiled code!
        plain_seqs = [
            PlainSubList([1, 2]),
            PlainSubTuple((3, 4)),
            PlainSubStr("ab"),
            PlainSubBytes(b"cd"),
            PlainSubByteArray(b"ef"),
        ]
        for _ in range(200):
            for s in plain_seqs:
                drive(s)

        custom_cases = [
            (ListWithCustomIter([1, 2, 3]), [("custom_list", 3), ("custom_list", 2), ("custom_list", 1)]),
            (TupleWithCustomIter((4, 5)), [("custom_tuple", 40), ("custom_tuple", 50)]),
            (StrWithCustomIter("hi"), ["H!", "I!"]),
            (BytesWithCustomIter(b"\x01\x02"), [1001, 1002]),
            (ByteArrayWithCustomIter(b"\x03\x04"), [2003, 2004]),
        ]
        rounds = 150
        for _ in range(rounds):
            for seq, expected in custom_cases:
                self.assertEqual(drive(seq), expected)

        self.assertEqual(ListWithCustomIter.iter_calls, rounds)
        self.assertEqual(TupleWithCustomIter.iter_calls, rounds)
        self.assertEqual(StrWithCustomIter.iter_calls, rounds)
        self.assertEqual(BytesWithCustomIter.iter_calls, rounds)
        self.assertEqual(ByteArrayWithCustomIter.iter_calls, rounds)

    def test_dynamic_iter_override_on_subclass_after_jit_compile(self):
        class MutSubList(list):
            pass

        def drive(seq):
            total = 0
            for x in seq:
                total += x
            return total

        obj = MutSubList([1, 2, 3, 4])
        # Warm up until JIT-compiled on the index-iter path.
        for _ in range(300):
            self.assertEqual(drive(obj), 10)

        # Dynamically override __iter__ -> tp_iter becomes _PyType_SlotIter
        # while _tp_iteritem stays inherited from list!
        calls = 0

        def custom_iter(self):
            nonlocal calls
            calls += 1
            for x in list.__iter__(self):
                yield x * 100

        MutSubList.__iter__ = custom_iter
        for _ in range(150):
            self.assertEqual(drive(obj), 1000)
        self.assertEqual(calls, 150)

        # Setting __iter__ = None makes instances non-iterable (tp_iter == _PyType_SlotIter).
        MutSubList.__iter__ = None
        for _ in range(20):
            with self.assertRaises(TypeError):
                drive(obj)

        # Deleting __iter__ restores inherited list tp_iter (index-iter path again).
        del MutSubList.__iter__
        for _ in range(150):
            self.assertEqual(drive(obj), 10)

    def test_getitem_only_and_both_getitem_and_iter(self):
        def drive(seq):
            out = []
            for x in seq:
                out.append(x)
            return out

        # Warm up on indexed types first.
        for _ in range(200):
            self.assertEqual(drive([1, 2]), [1, 2])
            self.assertEqual(drive((3, 4)), [3, 4])

        gi_only = GetItemOnlySeq([10, 20, 30])
        both = BothGetItemAndIterSeq([7, 8, 9])

        rounds = 150
        for _ in range(rounds):
            self.assertEqual(drive(gi_only), [10, 20, 30])
            self.assertEqual(drive(both), [("iter", 7), ("iter", 8), ("iter", 9)])

        # 3 items + 1 IndexError stop per round
        self.assertEqual(gi_only.getitem_calls, rounds * 4)
        self.assertEqual(both.iter_calls, rounds)
        self.assertEqual(both.getitem_calls, 0)

    def test_polymorphic_mixed_iterables_including_non_indexed(self):
        def sum_all(containers):
            acc = 0
            for c in containers:
                for x in c:
                    acc += x
            return acc

        def make_gen():
            yield 100
            yield 200

        base = [
            [1, 2],
            (3, 4),
            range(5, 7),
            b"\x07\x08",
            bytearray(b"\x09\x0a"),
            PlainSubList([11, 12]),
            PlainSubTuple((13, 14)),
            GetItemOnlySeq([15, 16]),
            {17: 0, 18: 0},
            {19, 20},
            frozenset((21, 22)),
        ]
        expected = sum(sum(c) for c in base) + 300 + 30 + 40
        for _ in range(200):
            batch = list(base) + [make_gen(), iter([30, 40])]
            self.assertEqual(sum_all(batch), expected)


class IterByIndexAsmLoweringTests(unittest.TestCase):
    """Confirm obj.IterByIndex lowers inline with zero C calls in Method & Trace JIT."""

    @unittest.skipUnless(
        platform.machine().lower() in ("x86_64", "amd64", "aarch64", "arm64")
        and shutil.which("objdump") is not None,
        "requires x86-64/AArch64 with objdump",
    )
    def test_zero_c_calls_for_iter_by_index_in_method_and_trace_jit(self):
        arch = platform.machine().lower()
        is_x64 = arch in ("x86_64", "amd64")
        objdump_arch = (
            ["-m", "i386:x86-64", "-M", "intel"]
            if is_x64
            else ["-m", "aarch64"]
        )
        call_re = r"\bcall\b" if is_x64 else r"\bbl(?:r)?\b"

        probe = textwrap.dedent(f"""\
            import ctypes, json, os, re, subprocess, tempfile, _testinternalcapi as capi

            class SubList(list):
                pass

            class SubTuple(tuple):
                pass

            def poly_iter_sum(seq):
                total = 0
                for x in seq:
                    total += x
                return total

            # Warm up poly_iter_sum with mixed indexed-iter subtypes so Method JIT
            # specializes IterOpen.Indexed / ForIter.Indexed (emitting obj.IterByIndex)
            # instead of exact-list only.
            s1 = SubList(range(12))
            s2 = SubTuple(range(12))
            s3 = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]
            s4 = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)
            for _ in range(1500):
                poly_iter_sum(s1)
                poly_iter_sum(s2)
                poly_iter_sum(s3)
                poly_iter_sum(s4)

            def disasm(addr, size):
                with tempfile.NamedTemporaryFile(suffix=".bin") as tf:
                    tf.write(ctypes.string_at(addr, size))
                    tf.flush()
                    out = subprocess.check_output(
                        ["objdump", "-D", "-b", "binary", *{objdump_arch!r}, tf.name],
                        text=True,
                    )
                return [l for l in out.splitlines() if re.match(r"\\s*[0-9a-f]+:", l)]

            ann = capi.jit_unit_annotations(poly_iter_sum.__code__)
            assert ann is not None, "poly_iter_sum was not Method-JIT compiled"
            hot_addr = ann["hot_addr"]
            cold_addr = ann["cold_addr"]
            iter_by_index_spans = 0
            iter_by_index_calls = 0
            fused_guards = 0
            spans = ann["spans"]
            for idx, sp in enumerate(spans):
                if sp.get("op") == "obj.IterByIndex":
                    iter_by_index_spans += 1
                    base = cold_addr if sp["is_cold"] else hot_addr
                    off0, off1 = sp["off_start"], sp["off_end"]
                    if off1 > off0:
                        lines = disasm(base + off0, off1 - off0)
                        for l in lines:
                            if re.search({call_re!r}, l):
                                iter_by_index_calls += 1
                    if idx + 1 < len(spans) and spans[idx + 1].get("op") == "core.Guard":
                        g = spans[idx + 1]
                        glines = disasm(base + g["off_start"], g["off_end"] - g["off_start"])
                        # Fused guard emits only the conditional branch (no test/cmp).
                        if len(glines) == 1:
                            fused_guards += 1

            print(json.dumps({{
                "iter_by_index_spans": iter_by_index_spans,
                "iter_by_index_calls": iter_by_index_calls,
                "fused_guards": fused_guards,
            }}))
        """)

        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "off"
        env["PYTHON_JIT_ANNOTATE"] = "1"
        env["PYTHON_METHOD_DUMP"] = "ir"
        proc = subprocess.run(
            [sys.executable, "-S", "-c", probe],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stderr[-3000:])
        data = json.loads(proc.stdout.strip().splitlines()[-1])
        self.assertGreater(
            data["iter_by_index_spans"], 0,
            msg=f"Expected obj.IterByIndex in Method-JIT IR; got {data}\n{proc.stderr[-2000:]}",
        )
        self.assertEqual(
            data["iter_by_index_calls"], 0,
            msg=f"obj.IterByIndex emitted C call(s): {data}",
        )
        self.assertGreater(
            data["fused_guards"], 0,
            msg=f"Expected fused obj.IterByIndex + core.Guard; got {data}",
        )

        # Also verify Trace JIT lowers obj.IterByIndex inline (zero calls for
        # obj.IterByIndex in the compiled trace: the steady-state loop has
        # obj.IterByIndex + obj.IndexedStep in IR, so hot machine code must
        # contain <= 2 calls total across peel + loop — only obj.IndexedStep!).
        trace_probe = textwrap.dedent(f"""\
            import ctypes, json, os, re, subprocess, tempfile

            class SubList(list):
                pass

            class SubTuple(tuple):
                pass

            def trace_poly_iter(seqs):
                total = 0
                for seq in seqs:
                    for x in seq:
                        total += x
                return total

            import _testinternalcapi
            _testinternalcapi.trace_configure(10, 10)
            s1 = SubList(range(24))
            s2 = SubTuple(range(24))
            seqs = [s1, s2] * 32
            for _ in range(300):
                trace_poly_iter(seqs)

            def disasm(addr, size):
                with tempfile.NamedTemporaryFile(suffix=".bin") as tf:
                    tf.write(ctypes.string_at(addr, size))
                    tf.flush()
                    out = subprocess.check_output(
                        ["objdump", "-D", "-b", "binary", *{objdump_arch!r}, tf.name],
                        text=True,
                    )
                return [l for l in out.splitlines() if re.match(r"\\s*[0-9a-f]+:", l)]

            perf_map = f"/tmp/perf-{{os.getpid()}}.map"
            trace_hot_units = 0
            max_calls_in_trace = 0
            if os.path.exists(perf_map):
                with open(perf_map) as f:
                    for line in f:
                        parts = line.strip().split(None, 2)
                        if len(parts) != 3:
                            continue
                        name = parts[2]
                        if (name.startswith("py::trace:")
                                and "trace_poly_iter" in name
                                and not name.endswith(".cold")):
                            trace_hot_units += 1
                            lines = disasm(int(parts[0], 16), int(parts[1], 16))
                            ncalls = sum(1 for l in lines if re.search({call_re!r}, l))
                            if ncalls > max_calls_in_trace:
                                max_calls_in_trace = ncalls
                try:
                    os.unlink(perf_map)
                except OSError:
                    pass
            print(json.dumps({{
                "trace_hot_units": trace_hot_units,
                "max_calls_in_trace": max_calls_in_trace,
            }}))
        """)
        env_t = os.environ.copy()
        env_t["PYTHON_JIT"] = "on"
        env_t["PYTHON_TRACE"] = "on"
        env_t["PYTHON_JIT_PERF_MAP"] = "1"
        proc_t = subprocess.run(
            [sys.executable, "-S", "-X", "trace_dump=basic", "-c", trace_probe],
            capture_output=True,
            text=True,
            env=env_t,
            timeout=60,
        )
        self.assertEqual(proc_t.returncode, 0, msg=proc_t.stderr[-3000:])
        self.assertIn("obj.IterByIndex", proc_t.stderr, msg=proc_t.stderr[-2000:])
        tdata = json.loads(proc_t.stdout.strip().splitlines()[-1])
        self.assertGreater(tdata["trace_hot_units"], 0, msg=tdata)
        # Peel + steady-state loop each have obj.IterByIndex (inlined) + obj.IndexedStep (1 call).
        # Without inline lowering there would be 4 calls (2 IterByIndex + 2 IndexedStep).
        self.assertLessEqual(tdata["max_calls_in_trace"], 2, msg=tdata)


if __name__ == "__main__":
    unittest.main()
