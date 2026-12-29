"""Tests for Method-JIT balanced integer-dispatch switch formation and
constant/monomorphic PyCFunction fast-call specialization.
"""

import binascii
import gc
import os
import pickle
import re
import subprocess
import sys
import unittest


# Module-level dispatch constants for baked-global switch tests
G_OP0 = 0
G_OP1 = 1
G_OP2 = 2
G_OP3 = 3
G_OP4 = 4
G_OP5 = 5
G_OP6 = 6
G_OP7 = 7
G_OP8 = 8
G_OP9 = 9
G_OP10 = 10
G_OP11 = 11
G_OP12 = 12
G_OP13 = 13
G_OP14 = 14
G_OP15 = 15

REBIND_OP0 = 100
REBIND_OP1 = 200
REBIND_OP2 = 300
REBIND_OP3 = 400
REBIND_OP4 = 500
REBIND_OP5 = 600

# Module-level C functions for baked-global PyCFunction call tests
G_GETPID = os.getpid
G_HEX = hex
G_CRC32 = binascii.crc32
G_DUMPS = pickle.dumps
G_REBIND_CFUNC = hex


class TrackingEq:
    """Custom object recording every __eq__ comparison in order."""

    def __init__(self, target, log):
        self.target = target
        self.log = log

    def __eq__(self, other):
        self.log.append(other)
        return self.target == other


class ReducerWithCallback:
    """Object whose __reduce__ triggers GC and runs a Python callback."""

    def __init__(self, payload, callback):
        self.payload = payload
        self.callback = callback

    def __reduce__(self):
        gc.collect()
        if self.callback is not None:
            self.callback()
        return (tuple, (self.payload,))


def _dispatch_4(ops):
    total = 0
    for x in ops:
        if x == 10:
            total += 1
        elif x == 20:
            total += 2
        elif x == 30:
            total += 3
        elif x == 40:
            total += 4
        else:
            total += 100
    return total


def _dispatch_16_globals(ops):
    total = 0
    for op in ops:
        if op == G_OP0:
            total += 1
        elif op == G_OP1:
            total += 2
        elif op == G_OP2:
            total += 3
        elif op == G_OP3:
            total += 4
        elif op == G_OP4:
            total += 5
        elif op == G_OP5:
            total += 6
        elif op == G_OP6:
            total += 7
        elif op == G_OP7:
            total += 8
        elif op == G_OP8:
            total += 9
        elif op == G_OP9:
            total += 10
        elif op == G_OP10:
            total += 11
        elif op == G_OP11:
            total += 12
        elif op == G_OP12:
            total += 13
        elif op == G_OP13:
            total += 14
        elif op == G_OP14:
            total += 15
        elif op == G_OP15:
            total += 16
        else:
            total += 1000
    return total


def _dispatch_32_literals(ops):
    total = 0
    for x in ops:
        if x == 0: total += 1
        elif x == 1: total += 2
        elif x == 2: total += 3
        elif x == 3: total += 4
        elif x == 4: total += 5
        elif x == 5: total += 6
        elif x == 6: total += 7
        elif x == 7: total += 8
        elif x == 8: total += 9
        elif x == 9: total += 10
        elif x == 10: total += 11
        elif x == 11: total += 12
        elif x == 12: total += 13
        elif x == 13: total += 14
        elif x == 14: total += 15
        elif x == 15: total += 16
        elif x == 16: total += 17
        elif x == 17: total += 18
        elif x == 18: total += 19
        elif x == 19: total += 20
        elif x == 20: total += 21
        elif x == 21: total += 22
        elif x == 22: total += 23
        elif x == 23: total += 24
        elif x == 24: total += 25
        elif x == 25: total += 26
        elif x == 26: total += 27
        elif x == 27: total += 28
        elif x == 28: total += 29
        elif x == 29: total += 30
        elif x == 30: total += 31
        elif x == 31: total += 32
        else: total += 500
    return total


def _dispatch_negative_sparse(ops):
    out = []
    for x in ops:
        if x == -1000000:
            out.append("min")
        elif x == -42:
            out.append("neg42")
        elif x == -1:
            out.append("neg1")
        elif x == 0:
            out.append("zero")
        elif x == 1:
            out.append("one")
        elif x == 777777:
            out.append("big")
        elif x == (1 << 48):
            out.append("hi48")
        elif x == -(1 << 48):
            out.append("lo48")
        else:
            out.append("default")
    return out


def _dispatch_negative_dense(ops):
    total = 0
    for x in ops:
        if x == -3:
            total += 1
        elif x == -2:
            total += 2
        elif x == -1:
            total += 4
        elif x == 0:
            total += 8
        elif x == 1:
            total += 16
        elif x == 2:
            total += 32
        else:
            total += 1000
    return total


def _dispatch_duplicates(ops):
    out = []
    for x in ops:
        if x == 10:
            out.append("first_10")
        elif x == 20:
            out.append("first_20")
        elif x == 10:
            out.append("second_10_unreachable")
        elif x == 30:
            out.append("first_30")
        elif x == 40:
            out.append("first_40")
        elif x == 20:
            out.append("second_20_unreachable")
        elif x == 50:
            out.append("first_50")
        else:
            out.append("default")
    return out


def _dispatch_rebind_global(ops):
    total = 0
    for x in ops:
        if x == REBIND_OP0:
            total += 1
        elif x == REBIND_OP1:
            total += 2
        elif x == REBIND_OP2:
            total += 3
        elif x == REBIND_OP3:
            total += 4
        elif x == REBIND_OP4:
            total += 5
        elif x == REBIND_OP5:
            total += 6
        else:
            total += 100
    return total


def _dispatch_with_exception(ops):
    total = 0
    for x in ops:
        if x == 0:
            total += 1
        elif x == 1:
            total += 2
        elif x == 2:
            raise ValueError(f"boom:{total}")
        elif x == 3:
            total += 4
        elif x == 4:
            total += 5
        elif x == 5:
            total += 6
        else:
            total += 10
    return total


class TestBalancedSwitchFormation(unittest.TestCase):
    def test_4_arm_and_non_int_inputs(self):
        warm = [10, 20, 30, 40, 50] * 30
        for _ in range(120):
            self.assertEqual(_dispatch_4(warm), (1 + 2 + 3 + 4 + 100) * 30)

        # Floats, bools, big ints, strings, None must preserve exact Python ==
        self.assertEqual(_dispatch_4([10.0, 20.0, 30.0, 40.0]), 10)
        self.assertEqual(_dispatch_4([True, False, None, "10", 2**60, -(2**60)]), 600)

        # Custom __eq__ object must be compared in exact linear order 10, 20, 30
        log = []
        t = TrackingEq(30, log)
        self.assertEqual(_dispatch_4([t]), 3)
        self.assertEqual(log, [10, 20, 30])

        log2 = []
        t2 = TrackingEq(999, log2)
        self.assertEqual(_dispatch_4([t2]), 100)
        self.assertEqual(log2, [10, 20, 30, 40])

    def test_16_arm_globals_and_bool_float_semantics(self):
        warm = list(range(16)) + [-1, 16, 99]
        expected = sum(range(1, 17)) + 3000
        for _ in range(150):
            self.assertEqual(_dispatch_16_globals(warm), expected)

        # True == 1 (arm 1 -> +2), False == 0 (arm 0 -> +1), 2.0 == 2 (arm 2 -> +3)
        self.assertEqual(_dispatch_16_globals([False, True, 2.0, 15.0, 2**60]), 1 + 2 + 3 + 16 + 1000)

        # Custom __eq__ ordering on baked-global chain
        log = []
        self.assertEqual(_dispatch_16_globals([TrackingEq(4, log)]), 5)
        self.assertEqual(log, [0, 1, 2, 3, 4])

    def test_32_arm_literals(self):
        warm = list(range(32)) + [-5, 32, 100]
        expected = sum(range(1, 33)) + 1500
        for _ in range(150):
            self.assertEqual(_dispatch_32_literals(warm), expected)
        self.assertEqual(_dispatch_32_literals([False, True, 31.0, 32.0]), 1 + 2 + 32 + 500)

    def test_negative_sparse_and_dense(self):
        sparse_in = [-(1 << 48), -1000000, -42, -1, 0, 1, 777777, (1 << 48), 5, -(1 << 49)]
        sparse_exp = ["lo48", "min", "neg42", "neg1", "zero", "one", "big", "hi48", "default", "default"]
        for _ in range(150):
            self.assertEqual(_dispatch_negative_sparse(sparse_in), sparse_exp)
        self.assertEqual(
            _dispatch_negative_sparse([False, True, -1.0, 2**60]),
            ["zero", "one", "neg1", "default"],
        )

        dense_in = [-4, -3, -2, -1, 0, 1, 2, 3]
        dense_exp = 1000 + 1 + 2 + 4 + 8 + 16 + 32 + 1000
        for _ in range(150):
            self.assertEqual(_dispatch_negative_dense(dense_in), dense_exp)
        self.assertEqual(_dispatch_negative_dense([False, True, -3.0, 2.0]), 8 + 16 + 1 + 32)

    def test_duplicate_keys_first_wins(self):
        vals = [10, 20, 30, 40, 50, 60]
        exp = ["first_10", "first_20", "first_30", "first_40", "first_50", "default"]
        for _ in range(150):
            self.assertEqual(_dispatch_duplicates(vals), exp)

    def test_rebind_global_in_switch(self):
        global REBIND_OP2
        orig = REBIND_OP2
        try:
            warm = [100, 200, 300, 400, 500, 600, 700] * 10
            for _ in range(150):
                self.assertEqual(_dispatch_rebind_global(warm), (1 + 2 + 3 + 4 + 5 + 6 + 100) * 10)
            REBIND_OP2 = 777
            self.assertEqual(_dispatch_rebind_global([300, 777, 100]), 100 + 3 + 1)
        finally:
            REBIND_OP2 = orig

    def test_exception_inside_arm(self):
        warm = [0, 1, 3, 4, 5, 9] * 20
        for _ in range(150):
            self.assertEqual(_dispatch_with_exception(warm), (1 + 2 + 4 + 5 + 6 + 10) * 20)
        with self.assertRaisesRegex(ValueError, "boom:3"):
            _dispatch_with_exception([0, 1, 2, 3])

    def test_sys_monitoring_line_and_branch(self):
        # Warm up into Tier-2 balanced switch first, then enable sys.monitoring dynamically
        warm = list(range(16)) * 5
        for _ in range(150):
            _dispatch_16_globals(warm)

        tool_id = sys.monitoring.DEBUGGER_ID
        lines = []
        branches = []
        sys.monitoring.use_tool_id(tool_id, "iter42b_switch_test")
        try:
            def on_line(code, line_no):
                if code is _dispatch_16_globals.__code__:
                    lines.append(line_no)

            def on_branch(code, inst_off, dst_off):
                if code is _dispatch_16_globals.__code__:
                    branches.append((inst_off, dst_off))

            sys.monitoring.register_callback(tool_id, sys.monitoring.events.LINE, on_line)
            sys.monitoring.register_callback(tool_id, sys.monitoring.events.BRANCH, on_branch)
            sys.monitoring.set_local_events(
                tool_id,
                _dispatch_16_globals.__code__,
                sys.monitoring.events.LINE | sys.monitoring.events.BRANCH,
            )
            res = _dispatch_16_globals([0, 7, 15, 99])
            self.assertEqual(res, 1 + 8 + 16 + 1000)
            self.assertGreater(len(lines), 10)
            self.assertGreater(len(branches), 10)
        finally:
            sys.monitoring.set_local_events(tool_id, _dispatch_16_globals.__code__, 0)
            sys.monitoring.free_tool_id(tool_id)

    def test_ir_verifies_balanced_binary_search_tree_16_arms(self):
        code = """
OP0, OP1, OP2, OP3 = 0, 1, 2, 3
OP4, OP5, OP6, OP7 = 4, 5, 6, 7
OP8, OP9, OP10, OP11 = 8, 9, 10, 11
OP12, OP13, OP14, OP15 = 12, 13, 14, 15
def disp16(ops):
    s = 0
    for op in ops:
        if op == OP0: s += 1
        elif op == OP1: s += 2
        elif op == OP2: s += 3
        elif op == OP3: s += 4
        elif op == OP4: s += 5
        elif op == OP5: s += 6
        elif op == OP6: s += 7
        elif op == OP7: s += 8
        elif op == OP8: s += 9
        elif op == OP9: s += 10
        elif op == OP10: s += 11
        elif op == OP11: s += 12
        elif op == OP12: s += 13
        elif op == OP13: s += 14
        elif op == OP14: s += 15
        elif op == OP15: s += 16
        else: s += 99
    return s
ops = list(range(17)) * 20
for _ in range(250):
    r = disp16(ops)
assert r == (sum(range(1, 17)) + 99) * 20
"""
        proc = subprocess.run(
            [sys.executable, "-X", "jit=on", "-X", "trace=off",
             "-X", "method_dump=ir", "-X", "method_dump_filter=disp16",
             "-c", code],
            capture_output=True, text=True, timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        combined = proc.stdout + proc.stderr
        m = re.search(r"\[method-jit\] disp16 .*tier=2.*", combined)
        self.assertIsNotNone(m, f"Expected Tier-2 compilation of disp16:\n{combined[:1500]}")
        tier2 = combined[m.start():]
        # Verify balanced binary-search tree formed: val.IntIndex + arith.LtU(16) + arith.Lt pivots (8, 4, 12, ...)
        self.assertIn("val.IntIndex", tier2)
        self.assertIn("arith.LtU", tier2)
        lt_count = len(re.findall(r"arith\.Lt %", tier2))
        self.assertGreaterEqual(lt_count, 10, f"Expected balanced binary-search Lt nodes, got {lt_count}")


class TestConstantCFunctionFastPath(unittest.TestCase):
    def test_meth_noargs_global_and_local(self):
        def run_global(n):
            pid = 0
            for _ in range(n):
                pid = G_GETPID()
            return pid

        def run_local(n):
            gp = os.getpid
            pid = 0
            for _ in range(n):
                pid = gp()
            return pid

        expected = os.getpid()
        for _ in range(200):
            self.assertEqual(run_global(15), expected)
            self.assertEqual(run_local(15), expected)

    def test_meth_o_global_and_local(self):
        def run_global(xs):
            n = 0
            for x in xs:
                n += len(G_HEX(x))
            return n

        def run_local(xs):
            fn = hex
            n = 0
            for x in xs:
                n += len(fn(x))
            return n

        xs = [0, 1, 15, 255, 4096] * 10
        expected = sum(len(hex(x)) for x in xs)
        for _ in range(200):
            self.assertEqual(run_global(xs), expected)
            self.assertEqual(run_local(xs), expected)

    def test_meth_fastcall_and_keywords_global_local_attr(self):
        def run_crc_global(b, n):
            c = 0
            for _ in range(n):
                c = G_CRC32(b, c)
            return c

        def run_dumps_local(obj, n):
            dumps = pickle.dumps
            total = 0
            for _ in range(n):
                total += len(dumps(obj, 4))
            return total

        def run_dumps_attr(obj, n):
            total = 0
            for _ in range(n):
                total += len(pickle.dumps(obj, 4))
            return total

        data = [1, 2, "abc", (3, 4)]
        exp_len = len(pickle.dumps(data, 4)) * 10
        for _ in range(200):
            self.assertEqual(run_dumps_local(data, 10), exp_len)
            self.assertEqual(run_dumps_attr(data, 10), exp_len)
            c = run_crc_global(b"hello", 10)
            self.assertIsInstance(c, int)

    def test_cfunc_raising_exception(self):
        def call_hex(x):
            return G_HEX(x)

        def call_dumps(x, proto):
            dumps = pickle.dumps
            return dumps(x, proto)

        for _ in range(250):
            self.assertEqual(call_hex(255), "0xff")
            self.assertEqual(pickle.loads(call_dumps([1, 2], 4)), [1, 2])

        with self.assertRaises(TypeError):
            call_hex("not-an-int")
        with self.assertRaises(ValueError):
            call_dumps([1, 2], 9999)

    def test_cfunc_gc_and_python_callback(self):
        called = [0]

        def cb():
            called[0] += 1

        def run_dumps(obj):
            dumps = pickle.dumps
            return dumps(obj, 4)

        for _ in range(250):
            run_dumps([1, 2, 3])

        obj = ReducerWithCallback((10, 20, 30), cb)
        raw = run_dumps(obj)
        self.assertEqual(pickle.loads(raw), (10, 20, 30))
        self.assertEqual(called[0], 1)

    def test_rebind_global_and_local_to_cfunc_and_pyfunc(self):
        global G_REBIND_CFUNC
        orig = G_REBIND_CFUNC
        try:
            def call_global(xs):
                out = []
                for x in xs:
                    out.append(G_REBIND_CFUNC(x))
                return out

            for _ in range(200):
                self.assertEqual(call_global([10, 16]), ["0xa", "0x10"])

            # Rebind to another C function (oct)
            G_REBIND_CFUNC = oct
            self.assertEqual(call_global([8, 16]), ["0o10", "0o20"])

            # Rebind to a Python function
            G_REBIND_CFUNC = lambda v: f"py:{v}"
            self.assertEqual(call_global([1, 2]), ["py:1", "py:2"])
        finally:
            G_REBIND_CFUNC = orig

        # Local variable switching between C functions and Python function
        def call_param(fn, xs):
            out = []
            for x in xs:
                out.append(fn(x))
            return out

        for _ in range(200):
            self.assertEqual(call_param(hex, [1, 2, 3]), ["0x1", "0x2", "0x3"])
        self.assertEqual(call_param(oct, [8, 9]), ["0o10", "0o11"])
        self.assertEqual(call_param(lambda v: v * 10, [2, 3]), [20, 30])

    def test_sys_monitoring_call_creturn_craise(self):
        def call_loop(obj, bad=False):
            dumps = pickle.dumps
            out = 0
            for _ in range(5):
                proto = 9999 if bad else 4
                out += len(dumps(obj, proto))
            return out

        for _ in range(250):
            call_loop([1, 2])

        tool_id = sys.monitoring.DEBUGGER_ID
        events = []
        sys.monitoring.use_tool_id(tool_id, "iter42b_ccall_test")
        try:
            def on_call(code, off, callable_obj, arg0):
                if code is call_loop.__code__ and callable_obj is pickle.dumps:
                    events.append("CALL")

            def on_creturn(code, off, callable_obj, arg0):
                if code is call_loop.__code__ and callable_obj is pickle.dumps:
                    events.append("C_RETURN")

            def on_craise(code, off, callable_obj, arg0):
                if code is call_loop.__code__ and callable_obj is pickle.dumps:
                    events.append("C_RAISE")

            ev = sys.monitoring.events
            sys.monitoring.register_callback(tool_id, ev.CALL, on_call)
            sys.monitoring.register_callback(tool_id, ev.C_RETURN, on_creturn)
            sys.monitoring.register_callback(tool_id, ev.C_RAISE, on_craise)
            sys.monitoring.set_local_events(
                tool_id, call_loop.__code__, ev.CALL | ev.C_RETURN | ev.C_RAISE
            )

            call_loop([1, 2], bad=False)
            self.assertEqual(events.count("CALL"), 5)
            self.assertEqual(events.count("C_RETURN"), 5)
            self.assertEqual(events.count("C_RAISE"), 0)

            events.clear()
            with self.assertRaises(ValueError):
                call_loop([1, 2], bad=True)
            self.assertEqual(events.count("CALL"), 1)
            self.assertEqual(events.count("C_RAISE"), 1)
        finally:
            sys.monitoring.set_local_events(tool_id, call_loop.__code__, 0)
            sys.monitoring.free_tool_id(tool_id)

    def test_ir_verifies_methoddef_flags_decode_eliminated(self):
        code = """
import pickle, os
g_dumps = pickle.dumps
g_getpid = os.getpid
def ccall_hot(data):
    ldumps = pickle.dumps
    n = 0
    for _ in range(30):
        b1 = g_dumps(data, 4)
        b2 = ldumps(data, 4)
        b3 = pickle.dumps(data, 4)
        n += len(b1) + len(b2) + len(b3) + (g_getpid() & 1)
    return n
for _ in range(1200):
    ccall_hot([1, 2, 3])
"""
        env = os.environ.copy()
        env["PYTHON_JIT_WARMUP"] = "512"
        proc = subprocess.run(
            [sys.executable, "-X", "jit=on", "-X", "trace=off",
             "-X", "method_dump=ir", "-X", "method_dump_filter=ccall_hot",
             "-c", code],
            capture_output=True, text=True, env=env, timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        combined = proc.stdout + proc.stderr
        m = re.search(r"\[method-jit\] ccall_hot .*tier=2.*", combined)
        self.assertIsNotNone(m, f"Expected Tier-2 compilation of ccall_hot:\n{combined[:1500]}")
        tier2 = combined[m.start():]
        hot_lines = []
        in_hot = False
        for line in tier2.splitlines():
            if re.match(r"^  B\d+ \[hot\]", line):
                in_hot = True
            elif re.match(r"^  B\d+ \[cold\]", line):
                in_hot = False
            if in_hot:
                hot_lines.append(line)
        hot_ir = "\n".join(hot_lines)
        self.assertIn("call.CValue2", hot_ir)
        self.assertIn("call.CValue0", hot_ir)
        self.assertNotIn("MethodDef.flags", hot_ir)
        self.assertNotIn("MethodDef.meth", hot_ir)


if __name__ == "__main__":
    unittest.main()
