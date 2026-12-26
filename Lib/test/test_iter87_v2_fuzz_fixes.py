"""Regression tests for Round-31 V2 fuzzing fixes:
1. Method JIT direct_callee identity soundness for GetAttr.Property,
   Call.Init, and MJ_PIC_PROPERTY.
2. sys.monitoring JUMP / BRANCH_LEFT / BRANCH_RIGHT events on instructions
   preceded by EXTENDED_ARG prefixes.
3. .pyc PYIR trailer integrity checksum, overflow-safe header checks, and
   structural IR word/slot/target/feedback validation.
4. Async generator fidelity when yielding a captured
   async_generator_wrapped_value with and without PY_YIELD monitoring.
"""

import asyncio
import dis
import marshal
import random
import struct
import sys
import types
import unittest


PYIR_MAGIC_V2 = b"PYIR\x02\x00\x00\x00"


def _fnv1a64_pyir_checksum(schema_hash, total_len, count, payload):
    mask = (1 << 64) - 1
    h = 0xCBF29CE484222325
    meta = struct.pack("=QII", schema_hash, total_len, count)
    for b in meta:
        h = ((h ^ b) * 0x100000001B3) & mask
    for b in payload:
        h = ((h ^ b) * 0x100000001B3) & mask
    h ^= h >> 33
    h = (h * 0xFF51AFD7ED558CCD) & mask
    h ^= h >> 33
    return h


def _forge_pyir_v2_checksum(buf):
    idx = buf.find(PYIR_MAGIC_V2)
    if idx < 0:
        raise ValueError("PYIR v2 magic not found")
    schema_hash, total_len, count = struct.unpack_from("=QII", buf, idx + 8)
    payload = buf[idx + 32 : idx + total_len]
    ck = _fnv1a64_pyir_checksum(schema_hash, total_len, count, payload)
    struct.pack_into("=Q", buf, idx + 24, ck)
    return bytes(buf)


class DirectCalleeSoundnessTests(unittest.TestCase):
    def test_polymorphic_property_with_finalizer_drain(self):
        class D:
            def __del__(self):
                pass

        class A:
            def __init__(self, x):
                self.x = x

            @property
            def p(self):
                d = D()
                return self.x * 2

        class B:
            def __init__(self, x):
                self.x = x

            @property
            def p(self):
                return self.x * 3

        def driver():
            objs = [A(i) for i in range(6)] + [B(i) for i in range(6)]
            s = 0
            for _ in range(25):
                for o in objs:
                    s += o.p
            return s

        expected = 25 * (sum(i * 2 for i in range(6)) + sum(i * 3 for i in range(6)))
        self.assertEqual(driver(), expected)

    def test_property_replacement_after_hot_warmup(self):
        class C:
            def __init__(self, x):
                self._x = x

            @property
            def p(self):
                return self._x + 1

        def read_p(objs):
            s = 0
            for o in objs:
                s += o.p
            return s

        objs = [C(i) for i in range(40)]
        for r in range(80):
            if r == 40:
                C.p = property(lambda self: self._x * 5 - 2)
            res = read_p(objs)
        self.assertEqual(res, sum(i * 5 - 2 for i in range(40)))

    def test_property_replacement_noninlined_wrong_value(self):
        class C:
            @property
            def p(self):
                x = 1
                for _ in range(1):
                    x += 0
                if x == 999:
                    return 2
                if x == 998:
                    return 3
                if x == 997:
                    return 4
                if x == 996:
                    return 5
                if x == 995:
                    return 6
                if x == 994:
                    return 7
                return x

        def new_p(self):
            return 999

        def read_p(objs):
            s = 0
            for o in objs:
                s += o.p
            return s

        objs = [C() for _ in range(40)]
        for r in range(600):
            if r == 300:
                C.p = property(new_p)
            res = read_p(objs)
        self.assertEqual(res, 40 * 999)

    def test_property_fget_code_mutation(self):
        def getter_v1(self):
            return self.x + 10

        def getter_v2(self):
            return self.x * 7 + 3

        class Box:
            def __init__(self, x):
                self.x = x

            val = property(getter_v1)

        def read_vals(items):
            acc = 0
            for it in items:
                acc += it.val
            return acc

        items = [Box(i) for i in range(25)]
        for r in range(120):
            if r == 60:
                getter_v1.__code__ = getter_v2.__code__
            res = read_vals(items)
        self.assertEqual(res, sum(i * 7 + 3 for i in range(25)))

    def test_call_init_replacement_after_hot_warmup(self):
        class C:
            def __init__(self, x):
                v = x
                for _ in range(1):
                    v += 0
                if v == -991:
                    v = 1
                if v == -992:
                    v = 2
                if v == -993:
                    v = 3
                if v == -994:
                    v = 4
                if v == -995:
                    v = 5
                self.v = v + 1

        def new_init(self, x):
            self.v = x * 100 + 7

        def run_init(n):
            s = 0
            for i in range(n):
                s += C(i).v
            return s

        for r in range(100):
            if r == 50:
                C.__init__ = new_init
            res = run_init(20)
        self.assertEqual(res, sum(i * 100 + 7 for i in range(20)))


class ExtendedArgMonitoringTests(unittest.TestCase):
    def setUp(self):
        self.mon = sys.monitoring
        self.tool = 2
        try:
            self.mon.free_tool_id(self.tool)
        except ValueError:
            pass
        self.mon.use_tool_id(self.tool, "iter87_extarg")

    def tearDown(self):
        try:
            self.mon.set_events(self.tool, 0)
        finally:
            try:
                self.mon.free_tool_id(self.tool)
            except ValueError:
                pass

    def test_extended_arg_jump_backward_fires_jump_event(self):
        body = ["def big_loop():", "    s = 0", "    for i in range(3):"]
        for k in range(120):
            body.append(f"        s += {k}")
        body.append("    return s")
        ns = {}
        exec("\n".join(body), ns)
        big_loop = ns["big_loop"]

        jump_ins = [
            ins for ins in dis.get_instructions(big_loop)
            if ins.opname == "JUMP_BACKWARD"
        ]
        self.assertEqual(len(jump_ins), 1)
        expected_pair = (jump_ins[0].offset, jump_ins[0].argval)

        jumps = []

        def on_jump(code, offset, dest):
            if code is big_loop.__code__:
                jumps.append((offset, dest))

        ev = self.mon.events
        self.mon.register_callback(self.tool, ev.JUMP, on_jump)
        self.mon.set_events(self.tool, ev.JUMP)
        try:
            res = big_loop()
        finally:
            self.mon.set_events(self.tool, 0)
            self.mon.register_callback(self.tool, ev.JUMP, None)

        self.assertEqual(res, 3 * sum(range(120)))
        self.assertEqual(jumps, [expected_pair] * 3)

    def test_extended_arg_jump_forward_and_branches(self):
        lines = [
            "def big_fn(flag):",
            "    s = 0",
            "    for i in range(2):",
            "        if flag:",
        ]
        for k in range(80):
            lines.append(f"            s += {k}")
        lines.append("        else:")
        for k in range(80):
            lines.append(f"            s -= {k}")
        lines.append("    return s")
        ns = {}
        exec("\n".join(lines), ns)
        big_fn = ns["big_fn"]

        log = []
        ev = self.mon.events

        def mk(name):
            def cb(code, offset, dest):
                if code is big_fn.__code__:
                    log.append((name, offset, dest))
            return cb

        for name in ("JUMP", "BRANCH_LEFT", "BRANCH_RIGHT"):
            self.mon.register_callback(self.tool, getattr(ev, name), mk(name))
        self.mon.set_events(self.tool, ev.JUMP | ev.BRANCH_LEFT | ev.BRANCH_RIGHT)
        try:
            r_true = big_fn(True)
            r_false = big_fn(False)
        finally:
            self.mon.set_events(self.tool, 0)
            for name in ("JUMP", "BRANCH_LEFT", "BRANCH_RIGHT"):
                self.mon.register_callback(self.tool, getattr(ev, name), None)

        self.assertEqual(r_true, 2 * sum(range(80)))
        self.assertEqual(r_false, -2 * sum(range(80)))
        jump_events = [e for e in log if e[0] == "JUMP"]
        branch_left = [e for e in log if e[0] == "BRANCH_LEFT"]
        branch_right = [e for e in log if e[0] == "BRANCH_RIGHT"]
        # 2 iterations * (True branch + False branch) = 4 JUMP events
        self.assertEqual(len(jump_events), 4)
        self.assertEqual(len(branch_left), 6)
        self.assertEqual(len(branch_right), 4)
        # All JUMP offsets/dests must match actual bytecode JUMP_* instructions
        valid_jumps = {
            (ins.offset, ins.argval)
            for ins in dis.get_instructions(big_fn)
            if ins.opname in ("JUMP_BACKWARD", "JUMP_FORWARD")
        }
        for _, off, dst in jump_events:
            self.assertIn((off, dst), valid_jumps)


@unittest.skipUnless(hasattr(marshal, "_dumps_pyc"), "requires PYIR .pyc support")
class PycIRTrailerHardeningTests(unittest.TestCase):
    def _sample_func(self):
        def f(x):
            t = 0.0
            for i in range(10):
                t = t * 1.2345 + x * 9.8765
            return t
        return f

    def _run_loaded(self, payload, expected):
        co = marshal._loads_pyc(payload)
        res = types.FunctionType(co, {"range": range})(1.0)
        self.assertAlmostEqual(res, expected, places=12)

    def test_forged_const_first_u32_wraparound_rejected(self):
        f = self._sample_func()
        expected = f(1.0)
        raw = bytearray(marshal._dumps_pyc(f.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        self.assertGreater(idx, 0)
        entry0 = idx + 32
        nconst, = struct.unpack_from("=I", raw, entry0 + 40)
        self.assertGreater(nconst, 0)
        # Wrap const_first + nconst to 0 (< nfixed) and forge a valid checksum!
        struct.pack_into("=I", raw, entry0 + 44, (1 << 32) - nconst)
        forged = _forge_pyir_v2_checksum(raw)
        self._run_loaded(forged, expected)

    def test_forged_oob_ir_slot_rejected(self):
        def add1(x):
            return x + 1

        raw = bytearray(marshal._dumps_pyc(add1.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        self.assertGreater(idx, 0)
        entry0 = idx + 32
        nwords, = struct.unpack_from("=I", raw, entry0 + 16)
        self.assertGreaterEqual(nwords, 3)
        # Words start right after 64-byte pyc_ir_entry_hdr
        words_off = entry0 + 64
        # Corrupt IR_A (bits 16..27) of word 2 to 0xFFE (OOB slot) and forge checksum
        w2, = struct.unpack_from("=Q", raw, words_off + 2 * 8)
        w2 = (w2 & ~(0xFFF << 16)) | (0xFFE << 16)
        struct.pack_into("=Q", raw, words_off + 2 * 8, w2)
        forged = _forge_pyir_v2_checksum(raw)
        co = marshal._loads_pyc(forged)
        self.assertEqual(types.FunctionType(co, {})(41), 42)

    def test_forged_oob_first_traceable_and_nfixed_rejected(self):
        f = self._sample_func()
        expected = f(1.0)
        base = marshal._dumps_pyc(f.__code__)
        idx = base.find(PYIR_MAGIC_V2)
        entry0 = idx + 32

        # 1. first_traceable == nwords (OOB)
        b1 = bytearray(base)
        nwords, = struct.unpack_from("=I", b1, entry0 + 16)
        struct.pack_into("=I", b1, entry0 + 28, nwords)
        self._run_loaded(_forge_pyir_v2_checksum(b1), expected)

        # 2. nslots == IR_MAX_SLOTS + 1
        b2 = bytearray(base)
        struct.pack_into("=I", b2, entry0 + 24, 0x1000)
        self._run_loaded(_forge_pyir_v2_checksum(b2), expected)

        # 3. const_first inside locals (< co_nlocalsplus)
        b3 = bytearray(base)
        struct.pack_into("=I", b3, entry0 + 44, 0)
        self._run_loaded(_forge_pyir_v2_checksum(b3), expected)

    def test_legacy_v1_crafted_payloads_rejected(self):
        # Legacy PYIR v1 payloads with const_first overflow and bad slot
        data_overflow = (
            b"c\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x00"
            b"\x00\x00\x00\x00s\x1e\x00\x00\x00\x80\x00\x00\x00N\x00\x15\x00p\x00"
            b"Y\x00\x1f\x00Z)2\x01\x00\x00\x00\x00\x00\x00p\x01M\x07!\x00)\x01c"
            b"\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00"
            b"\x03\x00\x00\x00s\x16\x00\x00\x00\x80\x00\x00\x00R\x00Z\x01*\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00!\x00)\x01i\x01\x00\x00\x00"
            b"\xa9\x00)\x01Z\x01xs\x01\x00\x00\x00&\xda\x03<t>\xda\x01fr\x02\x00"
            b"\x00\x00\x01\x00\x00\x00s\x0b\x00\x00\x00\x81\x00\xd8\x0b\x0c\x88q"
            b"\x8d5\x80L\xf3\x00\x00\x00\x00)\x02r\x02\x00\x00\x00Z\x03RESr\x00"
            b"\x00\x00\x00r\x03\x00\x00\x00r\x01\x00\x00\x00\xda\x08<module>r\x04"
            b"\x00\x00\x00\x01\x00\x00\x00s\x13\x00\x00\x00\xf1\x03\x01\x01\x01"
            b"\xf2\x02\x01\x01\x11\xe1\x06\x07\x88\x02\x83e\x82\x03r\x03\x00\x00"
            b"\x00PYIR\x01\x00\x00\x00a0\x0b\xbdM\x8cu\xf5\x80\x01\x00\x00\x02\x00"
            b"\x00\x00\x8a\xf1\xd3..K\xd2\xcfe\x94A\x82\xe9\x0b\xa4\x9d\n\x00\x00"
            b"\x00\x03\x00\x00\x00\x05\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
            b"\x02\x00\x00\x00\x02\x00\x00\x00\xfe\xff\xff\xff\x00\x00\x00\x00\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x0b\x01\x01\x00\x00\x00"
            b"\x00\x00\x08\x01\x00\x00\x00\x00\x00\x00~\x01\x03\x00\x00\x00\x00\x00"
            b"t\x00\x030\x00\x00\x00\x00\xd3\x00\x00\x00\x00\x03\x00\x00\xcf\x00"
            b"\x03\x00\x00\x00\x00\x00' \x030\x00\x01\x80\xff\x00\x00\x00\xf0\xff"
            b"\xff\xff\xff\xd3\x00\x01\x00\x00\x03\x00\x00)\x00\x01\x00\x00\x02"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00)\x00\x00\x00\x00\x00\x00"
            b"\x00\x02\x00\x00\x00\x07\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00\x03\x00\x00\x00\x04"
            b"\x00\x00\x00\x05\x00\x00\x00\x08\x00\x00\x00\x08\x00\x00\x00\x0c\x00"
            b"\x00\x00\x0e\x00\x00\x00\t\x00\xff\x0f\x00\x00\xf8_\x12\xb4\x83\xef"
            b"\x9b\rw\x90L1\xf6\x86S\x1b\xabH\x04\x00\x00\x00\x03\x00\x00\x00\x04"
            b"\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00\x01\x00"
            b"\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
            b"\x00\x00\x00\x00\x00\x0b\x01\x01\x00\x00\x00\x00\x00\x08\x01\x00\x00"
            b"\x00\x00\x00\x00\t\x00\x03\x00\x00\x01\x90\xff*\x00\x03\x10\x00\x01"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00\n\x00\x00\x00"
            b"\x08\x00\xff\x0f\x00\x00\xf9/"
        )
        ns = {}
        exec(marshal._loads_pyc(data_overflow), ns)
        self.assertEqual(ns["RES"], 42)

        # Legacy PYIR v1 payload with corrupted IR_A slot 0xFFE
        data_bad_slot = (
            b"c\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00"
            b"\x03\x00\x00\x00s\x16\x00\x00\x00\x80\x00\x00\x00R\x00Z\x01*\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00!\x00)\x01i\x01\x00\x00\x00"
            b")\x00)\x01Z\x01xs\x01\x00\x00\x00&Z\x08<string>\xda\x01fr\x00\x00"
            b"\x00\x00\x04\x00\x00\x00s\x0b\x00\x00\x00\x81\x00\xd8\x0b\x0c\x88q"
            b"\x8d5\x80Ls\x00\x00\x00\x00PYIR\x01\x00\x00\x00a0\x0b\xbdM\x8cu\xf5"
            b"\xa0\x00\x00\x00\x01\x00\x00\x00 O\x82\n\x1e\t\xe0\xa9\xd5Pq\xf4+"
            b"\xceR\xaf\x04\x00\x00\x00\x03\x00\x00\x00\x04\x00\x00\x00\x01\x00"
            b"\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00\x01\x00\x00\x00\x01\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
            b"\x00\x00\x0b\x01\x01\x00\x00\x00\x00\x00\x08\x01\x00\x00\x00\x00"
            b"\x00\x00\t\x00\xfe\x0f\x00\x01\x90\xff*\x00\x03\x10\x00\x01\x00\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00"
            b"\x00\x00\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00\n\x00\x00\x00\x08"
            b"\x00\xff\x0f\x00\x00\xf9/"
        )
        co_bad = marshal._loads_pyc(data_bad_slot)
        self.assertEqual(types.FunctionType(co_bad, {})(41), 42)

    def test_forged_bad_jump_target_and_fbinit_rejected(self):
        f = self._sample_func()
        expected = f(1.0)
        base = marshal._dumps_pyc(f.__code__)
        idx = base.find(PYIR_MAGIC_V2)
        entry0 = idx + 32
        nwords, nfixed, nslots, first_tr, flags, nfb, nconst = struct.unpack_from(
            "=IIIIIII", base, entry0 + 16
        )
        self.assertGreater(nfb, 0)
        words_off = entry0 + 64
        pcmap_off = words_off + nwords * 8 + nconst * 16
        fb_off = pcmap_off + nwords * 4

        # 1. Corrupt fbinit[0] total_units to 0xFFFF (> IR_FB_UNITS_MAX) and forge checksum
        b_fb = bytearray(base)
        fb0, = struct.unpack_from("=I", b_fb, fb_off)
        struct.pack_into("=I", b_fb, fb_off, (fb0 & ~0xFFFF) | 0xFFFF)
        self._run_loaded(_forge_pyir_v2_checksum(b_fb), expected)

        # 2. Corrupt Return.Empty nlocals/nconst in the last word and forge checksum
        b_ret = bytearray(base)
        w_last, = struct.unpack_from("=Q", b_ret, words_off + (nwords - 1) * 8)
        w_last = (w_last & ((1 << 40) - 1)) | ((nwords + 5) << 40)
        struct.pack_into("=Q", b_ret, words_off + (nwords - 1) * 8, w_last)
        self._run_loaded(_forge_pyir_v2_checksum(b_ret), expected)

        # 3. Corrupt every word's CD to OOB with a forged checksum (covers Jump targets
        #    and all other imm/target fields) and verify safe fallback without crash
        for wi in range(1, nwords):
            b_w = bytearray(base)
            w, = struct.unpack_from("=Q", b_w, words_off + wi * 8)
            w = (w & ((1 << 40) - 1)) | ((nwords + 17) << 40)
            struct.pack_into("=Q", b_w, words_off + wi * 8, w)
            self._run_loaded(_forge_pyir_v2_checksum(b_w), expected)

    def test_bitflip_fuzzing_pyir_trailer(self):
        f = self._sample_func()
        expected = f(1.0)
        base = marshal._dumps_pyc(f.__code__)
        idx = base.find(PYIR_MAGIC_V2)
        self.assertGreater(idx, 0)
        rng = random.Random(87031)
        for _ in range(64):
            mut = bytearray(base)
            pos = rng.randrange(idx, len(mut))
            bit = 1 << rng.randrange(8)
            mut[pos] ^= bit
            self._run_loaded(bytes(mut), expected)


class AsyncGenCapturedWrapperTests(unittest.TestCase):
    def setUp(self):
        self.mon = sys.monitoring
        self.tool = 1
        try:
            self.mon.free_tool_id(self.tool)
        except ValueError:
            pass
        self.mon.use_tool_id(self.tool, "iter87_agwrap")

    def tearDown(self):
        try:
            self.mon.set_events(self.tool, 0)
        finally:
            try:
                self.mon.free_tool_id(self.tool)
            except ValueError:
                pass

    def test_yielding_captured_wrapper_monitored_and_unmonitored(self):
        cap = []

        async def g(v):
            yield v

        def step(v):
            try:
                g(v).__anext__().send(None)
            except StopIteration as e:
                return e.value

        ev = self.mon.events
        self.mon.register_callback(self.tool, ev.PY_YIELD, lambda c, o, a: cap.append(a))
        self.mon.set_local_events(self.tool, g.__code__, ev.PY_YIELD)
        try:
            self.assertEqual(step(123), 123)
            W = cap[-1]
            self.assertEqual(type(W).__name__, "async_generator_wrapped_value")
            # Yielding W while monitored wraps W in a fresh wrapper for PY_YIELD
            # and returns W itself (not 123).
            r_mon = step(W)
            self.assertIsNot(cap[-1], W)
            self.assertEqual(type(cap[-1]).__name__, "async_generator_wrapped_value")
            self.assertIs(r_mon, W)

            # Yielding W while unmonitored also preserves W verbatim.
            self.mon.set_local_events(self.tool, g.__code__, 0)
            r_nomon = step(W)
            self.assertIs(r_nomon, W)
        finally:
            self.mon.set_local_events(self.tool, g.__code__, 0)
            self.mon.register_callback(self.tool, ev.PY_YIELD, None)

    def test_async_for_yielding_captured_wrapper(self):
        cap = []

        async def producer(items):
            for x in items:
                yield x

        async def driver(items):
            out = []
            async for v in producer(items):
                out.append(v)
            return out

        ev = self.mon.events
        self.mon.register_callback(self.tool, ev.PY_YIELD, lambda c, o, a: cap.append(a))
        self.mon.set_local_events(self.tool, producer.__code__, ev.PY_YIELD)
        try:
            first = asyncio.run(driver([10, 20]))
            self.assertEqual(first, [10, 20])
            W = cap[-1]
            self.assertEqual(type(W).__name__, "async_generator_wrapped_value")

            # Monitored async-for yielding captured wrapper W
            mon_res = asyncio.run(driver([W, 99, W]))
            self.assertIs(mon_res[0], W)
            self.assertEqual(mon_res[1], 99)
            self.assertIs(mon_res[2], W)

            # Unmonitored async-for (Send.AsyncGen fast path) yielding W
            self.mon.set_local_events(self.tool, producer.__code__, 0)
            for _ in range(10):
                nomon_res = asyncio.run(driver([W, 42, W]))
                self.assertIs(nomon_res[0], W)
                self.assertEqual(nomon_res[1], 42)
                self.assertIs(nomon_res[2], W)
        finally:
            self.mon.set_local_events(self.tool, producer.__code__, 0)
            self.mon.register_callback(self.tool, ev.PY_YIELD, None)

    def test_athrow_and_aclose_with_captured_wrapper(self):
        cap = []

        async def g(v):
            try:
                yield v
            except ValueError:
                yield v

        def capture_wrapper():
            ev = self.mon.events
            self.mon.register_callback(
                self.tool, ev.PY_YIELD, lambda c, o, a: cap.append(a)
            )
            self.mon.set_local_events(self.tool, g.__code__, ev.PY_YIELD)
            try:
                ag = g(7)
                try:
                    ag.__anext__().send(None)
                except StopIteration:
                    pass
                return cap[-1]
            finally:
                self.mon.set_local_events(self.tool, g.__code__, 0)
                self.mon.register_callback(self.tool, ev.PY_YIELD, None)

        W = capture_wrapper()

        async def check_athrow_aclose():
            ag = g(W)
            first = await ag.__anext__()
            self.assertIs(first, W)
            second = await ag.athrow(ValueError("boom"))
            self.assertIs(second, W)
            await ag.aclose()

        asyncio.run(check_athrow_aclose())


if __name__ == "__main__":
    unittest.main()
