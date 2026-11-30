"""The compile zone (Include/internal/pycore_trace_zone.h): the memory of
one trace compilation, a chain of 64 KiB chunks that Reset gives back at
once, keeping the first and up to 1 MiB."""

import ast
import textwrap
import unittest

from test.support import import_helper, script_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "trace_zone_vectors"):
    raise unittest.SkipTest("tracing is compiled out")

t = _testinternalcapi

CHUNK = 64 * 1024
RETAIN = 1024 * 1024


class ZoneTests(unittest.TestCase):

    def test_vectors_grow_across_chunks(self):
        # Eight vectors that grow in turn: most growths copy, and the
        # zone's chunks run out many times over
        out = t.trace_zone_vectors(8, 40000)
        self.assertTrue(out["ok"])
        self.assertGreater(out["before"]["nchunks"], 4)
        self.assertGreaterEqual(out["before"]["used"], 8 * 40000 * 4)
        self.assertEqual(out["after"]["used"], 0)
        # Reset keeps the regular chunks up to the bound and frees the
        # rest, the large ones among them
        self.assertLessEqual(out["after"]["retained"], RETAIN)
        self.assertLess(out["after"]["nchunks"], out["before"]["nchunks"])

    def test_one_vector_grows_in_place(self):
        # The zone's last allocation grows without a copy: doubling 4-byte
        # items to 65536 takes 256 KiB, and the dead blocks of a copy
        # would take as much again
        out = t.trace_zone_vectors(1, 65536)
        self.assertTrue(out["ok"])
        self.assertLess(out["before"]["used"], 2 * 65536 * 4)

    def test_small_vectors_share_a_chunk(self):
        out = t.trace_zone_vectors(4, 100)
        self.assertTrue(out["ok"])
        self.assertEqual(out["before"]["nchunks"], 1)

    def test_large_request_has_its_own_chunk(self):
        small = t.trace_zone_alloc(100)
        self.assertEqual(small["before"]["nchunks"], 1)
        for size in (CHUNK + 1, 3 * CHUNK, 2 * RETAIN):
            with self.subTest(size=size):
                out = t.trace_zone_alloc(size)
                self.assertTrue(out["zeroed"])
                self.assertTrue(out["aligned"])
                # The regular first chunk, and the large one
                self.assertEqual(out["before"]["nchunks"], 2)
                self.assertGreaterEqual(out["before"]["retained"], size)
                # Reset frees the large chunk and keeps the first
                self.assertEqual(out["after"]["nchunks"], 1)
                self.assertEqual(out["after"]["retained"], CHUNK)
                self.assertEqual(out["after"]["used"], 0)

    def test_memory_is_zeroed_after_reset(self):
        out = t.trace_zone_alloc(CHUNK // 2)
        self.assertTrue(out["zeroed"])
        self.assertTrue(out["aligned"])
        self.assertEqual(out["before"]["nchunks"], 1)

    def test_reset_reuses_the_chunks_it_keeps(self):
        # Rounds of 4 MiB: each ends with the same chunks, the first 16
        # (1 MiB) of them kept by Reset and the rest made again
        rounds = t.trace_zone_rounds(4, 4 * RETAIN)
        self.assertGreater(rounds[0], RETAIN // CHUNK)
        self.assertEqual(len(set(rounds)), 1, rounds)

    def test_steady_state_keeps_its_chunks(self):
        rounds = t.trace_zone_rounds(20, 3 * CHUNK)
        self.assertEqual(len(set(rounds)), 1, rounds)


COMPILE_LOOP = """
import _testinternalcapi as t
t.trace_configure(-1, 0)

def loop(n, items):
    total = 0
    for i in range(n):
        total += items[i % len(items)] * 2
        if total > 1000000:
            total -= 1000000
    return total

loop(50, list(range(10)))
out = t.trace_compile_repeat(200)
print(repr(out))
"""


LONG_LOOP = """
import _testinternalcapi as t
t.trace_configure(-1, 0)
names = ", ".join("v%d" % i for i in range(10))
lines = ["def long_unpack(n, items):", "    " + names.replace(",", " =") + " = None",
         "    for i in range(n):"]
lines += ["        " + names + " = items"] * 400
lines.append("    return v0, v9")
exec("\\n".join(lines))
long_unpack(30, tuple(range(10)))
print(repr(t.trace_compile_repeat(5)))
"""


class CompileTests(unittest.TestCase):

    def test_large_trace_takes_large_chunks(self):
        # Thousands of instructions: their arrays are over a chunk each
        res = script_helper.assert_python_ok(
            "-c", textwrap.dedent(LONG_LOOP),
            PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
        out = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertEqual(out["why"], "")
        self.assertGreater(out["bytes"][0], 8 * CHUNK)
        self.assertGreater(out["chunks"][0], 8)
        self.assertEqual(len(set(out["chunks"])), 1, out["chunks"])
        self.assertEqual(len(set(out["bytes"])), 1, out["bytes"])

    def test_repeated_compiles_bound_the_chunks(self):
        res = script_helper.assert_python_ok(
            "-c", textwrap.dedent(COMPILE_LOOP),
            PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
        out = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertEqual(out["why"], "")
        chunks, used = out["chunks"], out["bytes"]
        self.assertEqual(len(chunks), 200)
        self.assertEqual(len(set(chunks)), 1, chunks)
        self.assertEqual(len(set(used)), 1, used)
        self.assertGreater(used[0], 0)

    def test_recorder_zone_stays_bounded(self):
        # Many loops compile through the recorder, which keeps one zone
        code = textwrap.dedent("""
            import _testinternalcapi as t
            t.trace_configure(-1, 0)
            for k in range(40):
                ns = {}
                exec("def f(n):\\n    s = 0\\n    for i in range(n):\\n"
                     "        s += i * %d\\n    return s" % k, ns)
                ns["f"](30)
            print(t.trace_zone_state())
        """)
        res = script_helper.assert_python_ok(
            "-c", code, PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
        chunks, retained = ast.literal_eval(res.out.decode().splitlines()[-1])
        self.assertGreaterEqual(chunks, 1)
        self.assertLessEqual(retained, RETAIN + CHUNK)

    def test_dump_names_the_zone_bytes(self):
        code = textwrap.dedent("""
            import _testinternalcapi as t
            t.trace_configure(-1, 0)
            def f(n):
                s = 0
                for i in range(n):
                    s += i
                return s
            f(30)
            out = t.trace_compile_last()
            print(out["opt"]["zone_bytes"], "zone" in out["trace"].splitlines()[2])
        """)
        res = script_helper.assert_python_ok(
            "-c", code, PYTHON_JIT="always", PYTHON_TRACE="always", __isolated=False)
        size, named = res.out.decode().splitlines()[-1].split()
        self.assertGreater(int(size), 0)
        self.assertEqual(named, "True")


if __name__ == "__main__":
    unittest.main()
