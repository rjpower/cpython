"""Tests of the JIT's code memory (Include/internal/pycore_jit_memory.h,
Python/jit_memory.c), by the hooks in Modules/_testinternalcapi/jit_memory.c.

Code is placed as bytes: a program that returns n is `mov rax, n; ret`.
"""

import os
import platform
import re
import struct
import sys
import unittest
from test import support
from test.support import import_helper, warnings_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_memory_place"):
    raise unittest.SkipTest("the JIT code memory is not supported on this build")

from _testinternalcapi import (
    jit_memory_info, jit_memory_alloc, jit_memory_alloc_data,
    jit_memory_free, jit_memory_free_data, jit_memory_place,
    jit_memory_place_cold, jit_memory_call, jit_memory_text_address)


IS_AARCH64 = platform.machine().lower() in ("aarch64", "arm64")


def returns(n, pad_to=0):
    "Machine code that returns integer n, optionally padded with NOPs."
    if IS_AARCH64:
        if 0 <= n < 0x10000:
            insns = [
                0xD2800000 | (n << 5),                 # movz x0, #n
                0xD65F03C0,                            # ret
            ]
        else:
            u = n & 0xFFFFFFFF
            insns = [
                0xD2800000 | ((u & 0xFFFF) << 5),          # movz x0, #lo16
                0xF2A00000 | (((u >> 16) & 0xFFFF) << 5),  # movk x0, #hi16, lsl #16
                0xD65F03C0,                                # ret
            ]
        code = struct.pack(f"<{len(insns)}I", *insns)
        if len(code) < pad_to:
            pad_insns = (pad_to - len(code)) // 4
            code += struct.pack("<I", 0xD503201F) * pad_insns
            code += b"\x00" * (pad_to - len(code))
        return code
    code = b"\x48\xc7\xc0" + struct.pack("<i", n) + b"\xc3"
    if len(code) < pad_to:
        code += b"\x90" * (pad_to - len(code))
    return code


def place(code):
    return jit_memory_place(code)


def maps_entry(address):
    """The permissions of the mapping that contains the address."""
    with open("/proc/self/maps") as f:
        for line in f:
            match = re.match(r"([0-9a-f]+)-([0-9a-f]+) (\S+) ", line)
            low, high = int(match[1], 16), int(match[2], 16)
            if low <= address < high:
                return match[3]
    return None


@unittest.skipUnless(os.path.exists("/proc/self/maps"), "needs /proc")
@unittest.skipIf(sys._jit.is_enabled(),
                 "the JIT places code as the test counts pages")
class MemoryTests(unittest.TestCase):

    def setUp(self):
        self.info = jit_memory_info()
        self.assertIsNotNone(self.info)
        self.before = self.info["pages_in_use"]
        self.bytes_before = self.info["bytes_in_use"]

    def test_reservation_is_within_reach_of_the_text(self):
        info = self.info
        low = min(info["reservation"], info["text_low"])
        high = max(info["reservation"] + info["reservation_size"], info["text_high"])
        self.assertLess(high - low, 2**31)
        function = jit_memory_text_address()
        self.assertTrue(info["text_low"] <= function < info["text_high"])

    def test_placed_code_runs(self):
        address, size = place(returns(7))
        try:
            self.assertEqual(jit_memory_call(address), 7)
        finally:
            jit_memory_free(address, size)

    def test_placed_pages_are_not_writable(self):
        address, size = place(returns(1))
        try:
            self.assertEqual(maps_entry(address)[:3], "r-x")
            self.assertEqual(address % 16, 0)
        finally:
            jit_memory_free(address, size)
        self.assertEqual(maps_entry(address)[:3], "---")

        page_size = self.info["page_size"]
        whole, wsize = place(returns(2, pad_to=page_size))
        try:
            self.assertEqual(maps_entry(whole)[:3], "r-x")
            self.assertEqual(whole % page_size, 0)
            self.assertEqual(jit_memory_call(whole), 2)
        finally:
            jit_memory_free(whole, wsize)
        self.assertEqual(maps_entry(whole)[:3], "---")

    def test_no_page_is_writable_and_executable(self):
        placed = [place(returns(0)) for _ in range(8)]
        raw_whole = jit_memory_alloc(10000)   # filled, not yet sealed
        raw_small = jit_memory_alloc(64)      # sub-page, not yet sealed
        try:
            self.assertEqual(maps_entry(raw_whole)[:3], "rw-")
            self.assertEqual(maps_entry(raw_small)[:3], "rw-")
            info = self.info
            end = info["reservation"] + info["reservation_size"]
            with open("/proc/self/maps") as f:
                for line in f:
                    match = re.match(r"([0-9a-f]+)-([0-9a-f]+) (\S+) ", line)
                    low = int(match[1], 16)
                    if info["reservation"] <= low < end:
                        self.assertNotRegex(match[3], r"^.wx")
        finally:
            jit_memory_free(raw_small, 64)
            jit_memory_free(raw_whole, 10000)
            for address, size in placed:
                jit_memory_free(address, size)

    def test_subpage_packing_single_page(self):
        page_size = self.info["page_size"]
        count = page_size // 64
        blocks = [place(returns(i, pad_to=64)) for i in range(count)]
        try:
            self.assertEqual(len({a for a, _ in blocks}), count)
            self.assertEqual(len({a // page_size for a, _ in blocks}), 1)
            for a, _ in blocks:
                self.assertEqual(a % 16, 0)
            info = jit_memory_info()
            self.assertEqual(info["pages_in_use"], self.before + 1)
            self.assertEqual(info["bytes_in_use"], self.bytes_before + count * 64)
            self.assertEqual(maps_entry(blocks[0][0])[:3], "r-x")
            for i, (address, _) in enumerate(blocks):
                self.assertEqual(jit_memory_call(address), i)
        finally:
            for address, size in blocks:
                jit_memory_free(address, size)
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)
        self.assertEqual(jit_memory_info()["bytes_in_use"], self.bytes_before)
        self.assertEqual(maps_entry(blocks[0][0])[:3], "---")

    def test_many_blocks(self):
        page_size = self.info["page_size"]
        blocks = [place(returns(i)) for i in range(1000)]
        self.assertEqual(len({address for address, _ in blocks}), 1000)
        expected_pages = (1000 * 16 + page_size - 1) // page_size
        after = jit_memory_info()
        self.assertEqual(after["pages_in_use"], self.before + expected_pages)
        self.assertLess(expected_pages, 1000)
        self.assertEqual(after["bytes_in_use"], self.bytes_before + 1000 * 8)
        for i, (address, size) in enumerate(blocks):
            self.assertEqual(jit_memory_call(address), i)
        # Free every other block, then place again: freed slots are reused
        # without allocating new backing pages.
        for address, size in blocks[::2]:
            jit_memory_free(address, size)
        self.assertEqual(jit_memory_info()["pages_in_use"],
                         self.before + expected_pages)
        again = [place(returns(7)) for _ in range(500)]
        self.assertEqual(jit_memory_info()["pages_in_use"],
                         self.before + expected_pages)
        self.assertEqual({jit_memory_call(a) for a, _ in again}, {7})
        for i, (address, _) in enumerate(blocks[1::2]):
            self.assertEqual(jit_memory_call(address), 2 * i + 1)
        for address, size in again + blocks[1::2]:
            jit_memory_free(address, size)
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)
        self.assertEqual(jit_memory_info()["bytes_in_use"], self.bytes_before)

    def test_free_unsealed_sibling_reseals_page(self):
        page_size = self.info["page_size"]
        sealed = place(returns(42))
        unsealed1 = jit_memory_alloc(64)
        unsealed2 = jit_memory_alloc(64)
        try:
            self.assertEqual(unsealed1 // page_size, sealed[0] // page_size)
            self.assertEqual(unsealed2 // page_size, sealed[0] // page_size)
            self.assertEqual(jit_memory_info()["pages_in_use"], self.before + 1)
            self.assertEqual(maps_entry(sealed[0])[:3], "rw-")

            # Freeing one unsealed block while another remains keeps page rw-.
            jit_memory_free(unsealed1, 64)
            unsealed1 = None
            self.assertEqual(maps_entry(sealed[0])[:3], "rw-")

            # Freeing the last unsealed block must re-seal the page for sealed.
            jit_memory_free(unsealed2, 64)
            unsealed2 = None
            self.assertEqual(maps_entry(sealed[0])[:3], "r-x")
            self.assertEqual(jit_memory_call(sealed[0]), 42)
        finally:
            if unsealed1 is not None:
                jit_memory_free(unsealed1, 64)
            if unsealed2 is not None:
                jit_memory_free(unsealed2, 64)
            jit_memory_free(*sealed)
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)
        self.assertEqual(maps_entry(sealed[0])[:3], "---")

    def test_whole_page_isolated_from_subpage(self):
        page_size = self.info["page_size"]
        small = place(returns(9))
        rw_page = jit_memory_alloc(page_size)
        near_page = jit_memory_alloc(page_size - 1)
        try:
            self.assertEqual(rw_page % page_size, 0)
            self.assertEqual(near_page % page_size, 0)
            self.assertNotEqual(rw_page // page_size, small[0] // page_size)
            self.assertNotEqual(near_page // page_size, small[0] // page_size)
            self.assertEqual(maps_entry(rw_page)[:3], "rw-")
            self.assertEqual(maps_entry(near_page)[:3], "rw-")
            self.assertEqual(maps_entry(small[0])[:3], "r-x")
            self.assertEqual(jit_memory_call(small[0]), 9)
            self.assertEqual(jit_memory_info()["pages_in_use"], self.before + 3)
        finally:
            jit_memory_free(near_page, page_size - 1)
            jit_memory_free(rw_page, page_size)
            jit_memory_free(*small)
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)

    def test_subpage_coalescing_and_mixed_sizes(self):
        page_size = self.info["page_size"]
        b0 = place(returns(10, pad_to=512))
        b1 = place(returns(11, pad_to=512))
        b2 = place(returns(12, pad_to=512))
        b3 = place(returns(13, pad_to=512))
        guard = place(returns(14, pad_to=64))
        whole_size = 2 * page_size + 17
        whole = jit_memory_alloc(whole_size)
        big = None
        try:
            self.assertEqual(jit_memory_info()["pages_in_use"], self.before + 4)
            # Free two adjacent interior blocks so their holes coalesce.
            jit_memory_free(*b1)
            b1 = None
            jit_memory_free(*b2)
            b2 = None
            # A 1024-byte block fits into the coalesced hole on the same page.
            big = place(returns(99, pad_to=1024))
            self.assertEqual(big[0] // page_size, b0[0] // page_size)
            self.assertEqual(jit_memory_info()["pages_in_use"], self.before + 4)
            self.assertEqual(jit_memory_call(b0[0]), 10)
            self.assertEqual(jit_memory_call(big[0]), 99)
            self.assertEqual(jit_memory_call(b3[0]), 13)
            self.assertEqual(jit_memory_call(guard[0]), 14)
        finally:
            jit_memory_free(whole, whole_size)
            for blk in (b0, b1, b2, b3, guard, big):
                if blk is not None:
                    jit_memory_free(*blk)
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)
        self.assertEqual(jit_memory_info()["bytes_in_use"], self.bytes_before)

    def test_large_block_spans_pages(self):
        size = 3 * self.info["page_size"] + 1
        address = jit_memory_alloc(size)
        try:
            self.assertEqual(jit_memory_info()["pages_in_use"], self.before + 4)
        finally:
            jit_memory_free(address, size)
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)

    def test_exhausted_reservation_is_an_error(self):
        chunk = 64 << 20
        blocks = []
        while (address := jit_memory_alloc(chunk)) is not None:
            blocks.append(address)
            self.assertLessEqual(len(blocks), self.info["reservation_size"] // chunk)
        try:
            self.assertGreater(len(blocks), 0)
            self.assertIsNone(place(returns(0)))
            self.assertIsNone(jit_memory_alloc(chunk))
        finally:
            for address in blocks:
                jit_memory_free(address, chunk)
        placed = place(returns(3))
        try:
            self.assertEqual(jit_memory_call(placed[0]), 3)
        finally:
            jit_memory_free(*placed)

    def test_unusable_requests_are_errors(self):
        self.assertIsNone(jit_memory_alloc(2**60))
        self.assertIsNone(jit_memory_alloc(0))
        self.assertIsNone(place(b""))
        self.assertEqual(jit_memory_info()["pages_in_use"], self.before)

    def test_hot_cold_page_isolation(self):
        page_size = self.info["page_size"]
        res_start = self.info["reservation"]
        res_end = res_start + self.info["reservation_size"]
        hot_before = self.info["hot_pages_in_use"]
        cold_before = self.info["cold_pages_in_use"]
        hot_blocks = [place(returns(i, pad_to=64)) for i in range(4)]
        cold_blocks = [jit_memory_place_cold(returns(100 + i, pad_to=64))
                       for i in range(4)]
        cold_whole = jit_memory_alloc_data(page_size)
        try:
            hot_pages = {a // page_size for a, _ in hot_blocks}
            cold_pages = {a // page_size for a, _ in cold_blocks}
            self.assertEqual(len(hot_pages), 1)
            self.assertEqual(len(cold_pages), 1)
            self.assertTrue(hot_pages.isdisjoint(cold_pages))
            self.assertNotIn(cold_whole // page_size, hot_pages)
            # Hot allocates near the low end and cold near the high end,
            # both within the single 512 MiB reservation.
            for a, sz in hot_blocks + cold_blocks:
                self.assertTrue(res_start <= a and a + sz <= res_end)
            self.assertLess(max(a for a, _ in hot_blocks),
                            min(a for a, _ in cold_blocks))
            self.assertEqual(maps_entry(hot_blocks[0][0])[:3], "r-x")
            self.assertEqual(maps_entry(cold_blocks[0][0])[:3], "r-x")
            self.assertEqual(maps_entry(cold_whole)[:3], "rw-")
            for i, (a, _) in enumerate(hot_blocks):
                self.assertEqual(jit_memory_call(a), i)
            for i, (a, _) in enumerate(cold_blocks):
                self.assertEqual(jit_memory_call(a), 100 + i)
            info = jit_memory_info()
            self.assertEqual(info["hot_pages_in_use"], hot_before + 1)
            self.assertEqual(info["cold_pages_in_use"], cold_before + 2)
            self.assertEqual(info["pages_in_use"], self.before + 3)
        finally:
            jit_memory_free_data(cold_whole, page_size)
            for a, sz in cold_blocks:
                jit_memory_free(a, sz)
            for a, sz in hot_blocks:
                jit_memory_free(a, sz)
        info = jit_memory_info()
        self.assertEqual(info["hot_pages_in_use"], hot_before)
        self.assertEqual(info["cold_pages_in_use"], cold_before)
        self.assertEqual(info["pages_in_use"], self.before)
        self.assertEqual(info["bytes_in_use"], self.bytes_before)

    def test_cold_thp_isolated_from_permanently_rw_whole_pages(self):
        page_size = self.info["page_size"]
        thp_chunk = 2 << 20
        cold_before = self.info["cold_pages_in_use"]
        # Fill >= THP_MIN_PAGES sealed cold slab pages so the top cold 2 MiB
        # chunk promotes to a unified RX THP mapping while still having free
        # pages inside that chunk.
        half_page = page_size // 2
        cold_blocks = [
            jit_memory_place_cold(returns(200 + i, pad_to=half_page))
            for i in range(40)
        ]
        rw_whole_pages = []
        hot_fillers = []
        try:
            cold_chunks = {a // thp_chunk for a, _ in cold_blocks}
            self.assertEqual(len(cold_chunks), 1)
            thp_chunk_id = next(iter(cold_chunks))
            for i, (addr, _) in enumerate(cold_blocks):
                self.assertEqual(maps_entry(addr)[:3], "r-x")
                self.assertEqual(jit_memory_call(addr), 200 + i)

            # Permanently-RW cold whole pages (matching _PyTrace_SlotAlloc)
            # must never land in the cold RX THP chunk.
            for _ in range(8):
                addr = jit_memory_alloc_data(page_size)
                self.assertIsNotNone(addr)
                rw_whole_pages.append(addr)
                self.assertNotEqual(addr // thp_chunk, thp_chunk_id)
                self.assertEqual(maps_entry(addr)[:3], "rw-")

            for i, (addr, _) in enumerate(cold_blocks):
                self.assertEqual(maps_entry(addr)[:3], "r-x")
                self.assertEqual(jit_memory_call(addr), 200 + i)

            # Exhaust all remaining non-THP chunks in the 512 MiB reservation.
            # Even when the ONLY free pages left live inside the promoted cold
            # THP chunk, a cold whole-page allocation must refuse rather than
            # stripping PROT_EXEC from live cold RX code.
            for chunk_size in (64 << 20, thp_chunk, page_size):
                while (addr := jit_memory_alloc(chunk_size)) is not None:
                    # Stop if the hot allocator reached the cold THP chunk.
                    if addr // thp_chunk == thp_chunk_id:
                        jit_memory_free(addr, chunk_size)
                        break
                    hot_fillers.append((addr, chunk_size))

            # Exhaust any remaining non-THP data-chunk pages via the cold
            # data-page allocator (verifying none enter the cold THP chunk).
            checked_rw_chunks = set()
            while (addr := jit_memory_alloc_data(page_size)) is not None:
                cid = addr // thp_chunk
                self.assertNotEqual(cid, thp_chunk_id)
                if cid not in checked_rw_chunks:
                    self.assertEqual(maps_entry(addr)[:3], "rw-")
                    checked_rw_chunks.add(cid)
                rw_whole_pages.append(addr)

            self.assertIsNone(jit_memory_alloc_data(page_size))
            for i, (addr, _) in enumerate(cold_blocks):
                self.assertEqual(maps_entry(addr)[:3], "r-x")
                self.assertEqual(jit_memory_call(addr), 200 + i)
        finally:
            for addr, size in hot_fillers:
                jit_memory_free(addr, size)
            for addr in rw_whole_pages:
                jit_memory_free_data(addr, page_size)
            for addr, size in cold_blocks:
                jit_memory_free(addr, size)
        info = jit_memory_info()
        self.assertEqual(info["cold_pages_in_use"], cold_before)
        self.assertEqual(info["pages_in_use"], self.before)
        self.assertEqual(info["bytes_in_use"], self.bytes_before)

    @support.requires_fork()
    @warnings_helper.ignore_fork_in_thread_deprecation_warnings()
    def test_fork_keeps_placed_code_and_places_its_own(self):
        placed = place(returns(11))
        pid = os.fork()
        if pid == 0:
            own = place(returns(12))
            ok = jit_memory_call(placed[0]) == 11 and jit_memory_call(own[0]) == 12
            os._exit(0 if ok else 1)
        _, status = os.waitpid(pid, 0)
        jit_memory_free(*placed)
        self.assertEqual(os.waitstatus_to_exitcode(status), 0)


if __name__ == "__main__":
    unittest.main()
