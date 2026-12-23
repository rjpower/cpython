"""Regression tests for Track 49D runtime floor fixes:
1. Cache-line phase staggering for large mimalloc blocks (breaks 4K-aliasing).
2. Tools/pyjit/pgo_train.py bulk bytes/binascii training and loud PGO-test failure handling.
3. Single-pass make_exec() IR lowering and lazy pymalloc state initialization.
"""

import base64
import binascii
import ctypes
import gc
import importlib.util
import io
import os
import pathlib
import sys
import threading
import unittest
from unittest import mock

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


def _is_mimalloc_default_unhooked():
    """Return True when the process is using stock mimalloc (not debug/pymalloc/malloc)."""
    malloc_env = os.environ.get("PYTHONMALLOC", "").strip().lower()
    if malloc_env not in ("", "default", "mimalloc"):
        return False
    return sys._malloc_info if hasattr(sys, "_malloc_info") else (not sys.flags.debug_mode if hasattr(sys.flags, "debug_mode") else True)


def _load_pgo_train():
    repo_root = pathlib.Path(__file__).resolve().parents[2]
    pgo_path = repo_root / "Tools" / "pyjit" / "pgo_train.py"
    spec = importlib.util.spec_from_file_location("pyjit_pgo_train_test", pgo_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestLargeBufferStaggering(unittest.TestCase):
    def test_large_bytes_not_4k_aliased(self):
        # Under default mimalloc (no PYTHONMALLOC=debug/malloc/pymalloc override),
        # consecutive large bytes objects (>= 4 KiB) must not all alias mod 4096.
        malloc_env = os.environ.get("PYTHONMALLOC", "").strip().lower()
        if malloc_env not in ("", "default", "mimalloc"):
            self.skipTest(f"non-default PYTHONMALLOC={malloc_env!r}")

        for size in (4096, 16384, 65536, 100000):
            bufs = [bytes(size) for _ in range(12)]
            # Keep all buffers alive while checking addresses
            addrs = [id(b) for b in bufs]
            consecutive_diffs = [
                (addrs[i + 1] - addrs[i]) & 4095 for i in range(len(addrs) - 1)
            ]
            # Every consecutive pair must differ mod 4096
            self.assertTrue(
                all(d != 0 for d in consecutive_diffs),
                f"4K aliasing detected for bytes({size}): diffs={consecutive_diffs}",
            )
            # Distinct mod-4096 phases across 8 allocations (8 cache-line phases)
            phases = {a & 511 for a in addrs[:8]}
            self.assertGreaterEqual(
                len(phases), 4,
                f"insufficient phase diversity for bytes({size}): {phases}",
            )
            # Preserve 64-byte SIMD alignment on the block header
            self.assertTrue(
                all((a & 63) == 0 for a in addrs),
                f"lost 64B alignment for bytes({size}): {[a & 63 for a in addrs]}",
            )

    def test_large_bytearray_not_4k_aliased(self):
        malloc_env = os.environ.get("PYTHONMALLOC", "").strip().lower()
        if malloc_env not in ("", "default", "mimalloc"):
            self.skipTest(f"non-default PYTHONMALLOC={malloc_env!r}")

        bufs = [bytearray(65536) for _ in range(10)]
        mvs = [memoryview(b) for b in bufs]
        try:
            addrs = [
                ctypes.addressof(ctypes.c_char.from_buffer(mv)) for mv in mvs
            ]
            consecutive_diffs = [
                (addrs[i + 1] - addrs[i]) & 4095 for i in range(len(addrs) - 1)
            ]
            self.assertTrue(
                all(d != 0 for d in consecutive_diffs),
                f"4K aliasing detected for bytearray(65536): diffs={consecutive_diffs}",
            )
        finally:
            for mv in mvs:
                mv.release()

    def test_boundary_sizes_and_resizes(self):
        # Sweep across the stagger threshold (3585 bytes) and large realloc paths.
        for size in (3500, 3550, 3584, 3585, 3600, 4000, 4096, 8192, 65536):
            raw = bytes(i & 255 for i in range(size))
            self.assertEqual(len(raw), size)
            self.assertEqual(raw[0], 0)
            self.assertEqual(raw[-1], (size - 1) & 255)
            # Round-trip through binascii / base64 / bytes.upper
            enc = base64.b64encode(raw)
            self.assertEqual(base64.b64decode(enc), raw)
            a85 = base64.a85encode(raw)
            self.assertEqual(base64.a85decode(a85), raw)
            b16 = base64.b16encode(raw)
            self.assertEqual(base64.b16decode(b16), raw)

        # bytearray grow -> large -> larger -> shrink -> small
        ba = bytearray(b"xy" * 32)
        ba.extend(b"aB" * 4000)
        self.assertEqual(len(ba), 64 + 8000)
        ba.extend(b"cD" * 40000)
        self.assertEqual(len(ba), 64 + 8000 + 80000)
        up = bytes(ba).upper()
        self.assertTrue(up.startswith(b"XY" * 32))
        self.assertTrue(up.endswith(b"CD" * 40000))
        del ba[128:]
        self.assertEqual(len(ba), 128)
        ba.clear()
        self.assertEqual(len(ba), 0)

    def test_gc_verify_with_large_objects(self):
        if _testinternalcapi is None or not hasattr(_testinternalcapi, "gc_verify"):
            self.skipTest("_testinternalcapi.gc_verify unavailable")
        # Hold live large bytes, bytearray, unicode, and cyclic containers referencing them.
        large_bytes = [bytes(i & 255 for i in range(65536)) for _ in range(6)]
        large_ba = [bytearray(65536) for _ in range(4)]
        large_str = ["a" * 65536, "\u2603" * 20000]
        cycle = [large_bytes[0], large_ba[0], large_str[0]]
        cycle.append(cycle)
        gc.collect()
        holes = _testinternalcapi.gc_verify()
        self.assertEqual(holes, [], f"gc_verify reported holes: {holes}")
        # Ensure objects stay alive across gc_verify
        self.assertEqual(len(large_bytes), 6)
        self.assertEqual(len(large_ba), 4)
        self.assertEqual(len(large_str), 2)
        cycle.clear()

    def test_allocated_blocks_no_leak(self):
        # Allocate and free large bytes & bytearray buffers repeatedly;
        # sys.getallocatedblocks() must stay bounded.
        gc.collect()
        # Warm up pools/caches
        for _ in range(16):
            _ = bytes(65536).upper()
            _ = bytearray(65536)
        gc.collect()
        before = sys.getallocatedblocks()
        for _ in range(200):
            b = bytes(65536)
            _ = b.upper()
            ba = bytearray(65536)
            ba[0] = 42
        gc.collect()
        after = sys.getallocatedblocks()
        self.assertLess(
            after - before, 64,
            f"possible leak in large block alloc/free: before={before} after={after}",
        )

    def test_multithreaded_large_allocations(self):
        errors = []

        def worker(tid):
            try:
                for i in range(40):
                    raw = bytes([(tid + i + j) & 255 for j in range(8192)])
                    out = binascii.a2b_base64(binascii.b2a_base64(raw))
                    if out != raw:
                        errors.append(f"thread {tid} iter {i} mismatch")
                        return
            except Exception as exc:
                errors.append(repr(exc))

        threads = [threading.Thread(target=worker, args=(t,)) for t in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])


class TestPgoTrain(unittest.TestCase):
    def test_train_bytes_and_binascii_deterministic(self):
        mod = _load_pgo_train()
        r1 = mod.train_bytes_and_binascii()
        r2 = mod.train_bytes_and_binascii()
        self.assertIsInstance(r1, int)
        self.assertGreater(r1, 0)
        self.assertEqual(r1, r2)

    def test_with_pgo_tests_does_not_swallow_failures(self):
        mod = _load_pgo_train()
        calls = []

        def fake_run(cmd, **kwargs):
            calls.append((cmd, kwargs))
            return mock.Mock(returncode=2)

        stderr = io.StringIO()
        with mock.patch.object(mod.subprocess, "run", side_effect=fake_run), \
             mock.patch.object(sys, "stderr", stderr):
            rc = mod.main(["--with-pgo-tests", "--timeout="])

        self.assertEqual(rc, 2)
        # Must stop after the failed `-m test --pgo` step (no dual-mode passes)
        self.assertEqual(len(calls), 1)
        cmd = calls[0][0]
        self.assertIn("--pgo", cmd)
        # Empty --timeout= must NOT be forwarded as "--timeout="
        self.assertFalse(any(a.startswith("--timeout=") for a in cmd), cmd)
        self.assertIn("ERROR:", stderr.getvalue())

    def test_with_pgo_tests_allow_failures_flag(self):
        mod = _load_pgo_train()
        calls = []

        def fake_run(cmd, **kwargs):
            calls.append((cmd, kwargs))
            # First call (-m test --pgo) fails; subsequent dual-mode passes succeed
            rc = 1 if len(calls) == 1 else 0
            return mock.Mock(returncode=rc)

        stderr = io.StringIO()
        with mock.patch.object(mod.subprocess, "run", side_effect=fake_run), \
             mock.patch.object(sys, "stderr", stderr):
            rc = mod.main(["--with-pgo-tests", "--timeout=600", "--allow-pgo-test-failures"])

        self.assertEqual(rc, 0)
        self.assertEqual(len(calls), 3)
        self.assertIn("--timeout=600", calls[0][0])
        self.assertIn("WARNING:", stderr.getvalue())


class TestMakeExecSinglePass(unittest.TestCase):
    def test_calls_loops_and_discards(self):
        # Exercises single-pass make_exec() across 0-arg, multi-arg, kwarg,
        # *args/**kwargs calls, discarded results, closures, and loops.
        def helper(a=1, b=2, c=3, d=4, e=5, *, scale=1):
            return (a + b + c + d + e) * scale

        def run_mix(n):
            total = 0
            zero_arg = lambda: 7
            for i in range(n):
                zero_arg()  # discarded 0-arg call
                helper(i, i + 1, i + 2, i + 3, i + 4, scale=2)  # discarded multi-arg
                args = (i & 7, (i + 1) & 7, (i + 2) & 7)
                kw = {"scale": (i & 3) + 1}
                total += zero_arg() + helper(*args, **kw)
            return total

        expected = sum(
            7 + ((i & 7) + ((i + 1) & 7) + ((i + 2) & 7) + 4 + 5) * ((i & 3) + 1)
            for i in range(400)
        )
        # Run enough iterations to cover both interpreter and JIT paths
        for _ in range(5):
            self.assertEqual(run_mix(400), expected)


if __name__ == "__main__":
    unittest.main()
