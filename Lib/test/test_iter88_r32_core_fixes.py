"""Regression tests for Round-32 core runtime & compiler fixes (Track 88A):
1. CallEx & callers never bake unpinned _PyEXEC_F_FAST_LOWERED callee_exec.
2. monitoring_bytecode.c unsigned oparg decoding + f_lineno stack-depth parity.
3. Complete PYIR v2 structural validation + raw_recipes _PyIR_RecipeSize stride fix.
4. AsyncGen ag_yield_wrapped stale-flag clearing & await-captured-wrapper parity.
"""

import dis
import marshal
import struct
import sys
import types
import unittest
from opcode import opmap


PYIR_MAGIC_V2 = b"PYIR\x02\x00\x00\x00"
PYIR_EH_FMT = "=QQ12I"
PYIR_EH_SIZE = struct.calcsize(PYIR_EH_FMT)


def _forge_pyir_v2_checksum(buf):
    buf = bytearray(buf)
    idx = buf.find(PYIR_MAGIC_V2)
    assert idx >= 0
    sh, tl, cnt = struct.unpack_from("=QII", buf, idx + 8)
    mask = (1 << 64) - 1
    h = 0xCBF29CE484222325
    for b in struct.pack("=QII", sh, tl, cnt):
        h = ((h ^ b) * 0x100000001B3) & mask
    for b in buf[idx + 32 : idx + tl]:
        h = ((h ^ b) * 0x100000001B3) & mask
    h ^= h >> 33
    h = (h * 0xFF51AFD7ED558CCD) & mask
    h ^= h >> 33
    struct.pack_into("=Q", buf, idx + 24, h)
    return bytes(buf)


class CallExFastLoweredStabilityTests(unittest.TestCase):
    def test_callex_callee_upgrade_after_caller_compile(self):
        """CallEx.Py must not bake an unpinned FAST_LOWERED callee_exec that
        later upgrades to OPT."""
        def callee(a, b):
            t1 = a + 1
            t2 = b + 2
            t3 = t1 * t2
            return t3 + a - b

        def caller(args):
            acc = 0
            for i in range(400):
                acc += i
            return acc + callee(*args)

        expected = sum(range(400)) + callee(1, 2)
        for _ in range(15):
            self.assertEqual(caller((1, 2)), expected)
        # Warm callee past FAST->OPT upgrade.
        for _ in range(800):
            self.assertEqual(callee(1, 2), 7)
        # Re-enter compiled caller with upgraded callee.
        for _ in range(20):
            self.assertEqual(caller((1, 2)), expected)

    def test_callex_bound_method_and_planned_calls_fast_upgrade(self):
        class Box:
            def __init__(self, k):
                self.k = k

            def compute(self, a, b, c=3):
                t1 = a + self.k
                t2 = b + c
                return t1 * t2 - self.k

            @property
            def prop(self):
                t = self.k + 10
                return t * 2

        box = Box(5)

        def drive(args):
            acc = 0
            for i in range(300):
                acc += i
            return acc + box.compute(*args) + box.compute(1, b=2) + box.prop

        expected = sum(range(300)) + box.compute(1, 2) + box.compute(1, b=2) + box.prop
        for _ in range(15):
            self.assertEqual(drive((1, 2)), expected)
        for _ in range(800):
            box.compute(1, 2)
            _ = box.prop
        for _ in range(20):
            self.assertEqual(drive((1, 2)), expected)


class MonitoringBytecodeAndFLinenoTests(unittest.TestCase):
    def test_co_branches_large_extended_arg_no_oob_segv(self):
        """EXTENDED_ARG >= 0x80 must not sign-extend into negative OOB reads."""
        def f():
            pass

        E = opmap["EXTENDED_ARG"]
        for target_op in ("FOR_ITER", "POP_JUMP_IF_FALSE", "END_ASYNC_FOR",
                          "JUMP_FORWARD", "JUMP_BACKWARD"):
            with self.subTest(op=target_op):
                bad = bytes([E, 0x80, E, 0, E, 0, opmap[target_op], 0, 0, 0])
                code = f.__code__.replace(co_code=f.__code__.co_code + bad)
                branches = list(code.co_branches())
                self.assertIsInstance(branches, list)

    def test_flineno_stack_too_deep_same_line_and_cross_line(self):
        """Jumping via frame.f_lineno at stack depth > 21 must raise
        ValueError('stack to deep to analyze') even for same-line jumps."""
        def g(*args):
            return len(args)

        def f(x):
            y = 0
            g(x, x, x, x, x, x, x, x, x, x, x, x, x,
              x, x, x, x, x, x, x, x, x, x, x, x,
              (
               x.real))
            y = 42
            return y

        base = f.__code__.co_firstlineno
        for delta in (5, 6):
            with self.subTest(target_delta=delta):
                seen_err = []
                done = False

                def trace(frame, event, arg):
                    nonlocal done
                    if frame.f_code is not f.__code__:
                        return None
                    if event == "line" and frame.f_lineno == base + 5 and not done:
                        done = True
                        try:
                            frame.f_lineno = base + delta
                        except ValueError as e:
                            seen_err.append(str(e))
                    return trace

                old = sys.gettrace()
                sys.settrace(trace)
                try:
                    self.assertEqual(f(1), 42)
                finally:
                    sys.settrace(old)
                self.assertEqual(seen_err, ["stack to deep to analyze"])


@unittest.skipUnless(hasattr(marshal, "_dumps_pyc"), "requires PYIR .pyc support")
class PyirV2ValidationAndRecipesTests(unittest.TestCase):
    def test_valid_pyc_ir_with_nrecipes_attaches_cleanly(self):
        """Valid PYIR v2 trailers with nrecipes > 0 must pass raw_recipes
        validation using _PyIR_RecipeSize and attach instead of falling back."""
        def with_recipes(a, b, c):
            res = []
            for x in a:
                for y in b:
                    try:
                        res.append((x, y, c[x] + c[y]))
                    except KeyError:
                        try:
                            res.append((x + y, x * y))
                        except TypeError:
                            return (x, y, res)
            return res

        co = with_recipes.__code__
        plain = marshal.dumps(co)
        raw = marshal._dumps_pyc(co)
        idx = raw.find(PYIR_MAGIC_V2)
        self.assertGreater(idx, 0)
        hdr = struct.unpack_from(PYIR_EH_FMT, raw, idx + 32)
        nrecipes = hdr[12]
        self.assertGreater(nrecipes, 0)

        co_plain = marshal.loads(plain)
        co_with = marshal._loads_pyc(raw)
        self.assertGreater(sys.getsizeof(co_with), sys.getsizeof(co_plain))
        fn = types.FunctionType(co_with, {"KeyError": KeyError, "TypeError": TypeError})
        self.assertEqual(fn([1, 2], [2, 3], {1: 10, 2: 20}),
                         with_recipes([1, 2], [2, 3], {1: 10, 2: 20}))

    def test_forged_global_write_co_names_oob_rejected(self):
        def target(x):
            global _ITER88_G
            _ITER88_G = x
            return x

        target(1)
        raw = bytearray(marshal._dumps_pyc(target.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        words_off = idx + 32 + PYIR_EH_SIZE
        w2 = struct.unpack_from("=Q", raw, words_off + 16)[0]
        w2 = (w2 & ~(0xFFF << 28)) | (4095 << 28)
        struct.pack_into("=Q", raw, words_off + 16, w2)
        co = marshal._loads_pyc(_forge_pyir_v2_checksum(raw))
        ns = {}
        self.assertEqual(types.FunctionType(co, ns)(7), 7)
        self.assertEqual(ns["_ITER88_G"], 7)

    def test_forged_callkw_kwnames_len_and_non_str_rejected(self):
        def target(f, x):
            t = ("a", "b", "c", "d", "e")
            bad = (123,)
            return f(a=x), len(t), len(bad)

        target(lambda a: a, 1)
        base = marshal._dumps_pyc(target.__code__)
        idx = base.find(PYIR_MAGIC_V2)
        nwords = struct.unpack_from(PYIR_EH_FMT, base, idx + 32)[2]
        words_off = idx + 32 + PYIR_EH_SIZE
        small_idx = list(target.__code__.co_consts).index(("a",))
        for bad_tuple in (("a", "b", "c", "d", "e"), (123,)):
            with self.subTest(bad_tuple=bad_tuple):
                bad_idx = list(target.__code__.co_consts).index(bad_tuple)
                raw = bytearray(base)
                for i in range(nwords):
                    w = struct.unpack_from("=Q", raw, words_off + i * 8)[0]
                    if (w & 0x1FF) == 0:  # IR_OPERANDS
                        for f in range(4):
                            shift = 16 + 12 * f
                            if ((w >> shift) & 0xFFF) == small_idx:
                                w = (w & ~(0xFFF << shift)) | (bad_idx << shift)
                        struct.pack_into("=Q", raw, words_off + i * 8, w)
                co = marshal._loads_pyc(_forge_pyir_v2_checksum(raw))
                res = types.FunctionType(co, {"len": len})(lambda **kw: kw, 42)
                self.assertEqual(res, ({"a": 42}, 5, 1))

    def test_forged_exc_table_oob_rejected(self):
        def target():
            try:
                raise ValueError("boom")
            except ValueError:
                return -1

        target()
        raw = bytearray(marshal._dumps_pyc(target.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        tl = struct.unpack_from("=I", raw, idx + 16)[0]
        hdr = struct.unpack_from(PYIR_EH_FMT, raw, idx + 32)
        nwords, _, _, _, _, nfb, nconst, _, nexc, _, nrecipes, nscopes = hdr[2:]
        exc_off = idx + 32 + PYIR_EH_SIZE + nwords * 8 + nconst * 16 + nwords * 4 + nfb * 4
        recipes_off = idx + tl - nscopes * 16 - nrecipes * 4
        if nrecipes > 0:
            raw[recipes_off : recipes_off + nrecipes * 4] = b"\x00" * (nrecipes * 4)
        fake = bytes([0x80, 0x3F, 0x7F, 0x7F, 0x3F, 0x00, 0x00])
        raw[exc_off : exc_off + len(fake)] = fake
        for k in range(len(fake), nexc):
            raw[exc_off + k] = 0x80
        co = marshal._loads_pyc(_forge_pyir_v2_checksum(raw))
        self.assertEqual(types.FunctionType(co, {"ValueError": ValueError})(), -1)

    def test_forged_records_oob_under_monitoring_rejected(self):
        def target(x):
            if x:
                pass
                return x + 1
            return 0

        target(5)
        raw = bytearray(marshal._dumps_pyc(target.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        tl = struct.unpack_from("=I", raw, idx + 16)[0]
        hdr = struct.unpack_from(PYIR_EH_FMT, raw, idx + 32)
        nwords, _, _, _, _, nfb, nconst, _, nexc, nrec, nrecipes, nscopes = hdr[2:]
        self.assertGreater(nrec, 0)
        rec_off = idx + 32 + PYIR_EH_SIZE + nwords * 8 + nconst * 16 + nwords * 4 + nfb * 4 + nexc
        recipes_off = idx + tl - nscopes * 16 - nrecipes * 4
        if nrecipes > 0:
            raw[recipes_off : recipes_off + nrecipes * 4] = b"\x00" * (nrecipes * 4)
        struct.pack_into("=7i", raw, rec_off, 999999, 999999, 0, 999999, 4095, 0, 999999)
        co = marshal._loads_pyc(_forge_pyir_v2_checksum(raw))

        tool = 3
        try:
            sys.monitoring.free_tool_id(tool)
        except ValueError:
            pass
        sys.monitoring.use_tool_id(tool, "iter88_rec_oob")
        try:
            sys.monitoring.register_callback(tool, sys.monitoring.events.LINE, lambda c, l: None)
            sys.monitoring.set_local_events(tool, co, sys.monitoring.events.LINE)
            self.assertEqual(types.FunctionType(co, {})(5), 6)
        finally:
            sys.monitoring.set_local_events(tool, co, 0)
            sys.monitoring.register_callback(tool, sys.monitoring.events.LINE, None)
            sys.monitoring.free_tool_id(tool)

    def test_forged_final_word_fallthrough_and_word_duplication_rejected(self):
        def target(x):
            y = x + 1
            return y

        target(5)
        base = marshal._dumps_pyc(target.__code__)
        idx = base.find(PYIR_MAGIC_V2)
        nwords = struct.unpack_from(PYIR_EH_FMT, base, idx + 32)[2]
        words_off = idx + 32 + PYIR_EH_SIZE

        # Overwrite final Return word with word 1 (non-terminator fallthrough)
        raw = bytearray(base)
        raw[words_off + (nwords - 1) * 8 : words_off + nwords * 8] = (
            raw[words_off + 8 : words_off + 16]
        )
        co = marshal._loads_pyc(_forge_pyir_v2_checksum(raw))
        self.assertEqual(types.FunctionType(co, {})(5), 6)

        # Duplicate a consuming instruction to break temp-slot liveness
        def f_arith(x, y):
            s = 0.0
            for i in range(6):
                s = s + x * 1.5 - y * 0.25
            return s

        base2 = marshal._dumps_pyc(f_arith.__code__)
        idx2 = base2.find(PYIR_MAGIC_V2)
        nwords2 = struct.unpack_from(PYIR_EH_FMT, base2, idx2 + 32)[2]
        wo2 = idx2 + 32 + PYIR_EH_SIZE
        raw2 = bytearray(base2)
        raw2[wo2 + 12 * 8 : wo2 + 13 * 8] = raw2[wo2 + 14 * 8 : wo2 + 15 * 8]
        co2 = marshal._loads_pyc(_forge_pyir_v2_checksum(raw2))
        self.assertEqual(types.FunctionType(co2, {"range": range})(2.0, 1.0),
                         f_arith(2.0, 1.0))


class AsyncGenYieldWrappedAndAwaitTests(unittest.TestCase):
    def _capture_wrapper(self, payload):
        got = []
        mon = sys.monitoring
        tool = 4
        try:
            mon.free_tool_id(tool)
        except ValueError:
            pass

        async def ag():
            yield payload

        mon.use_tool_id(tool, "iter88_cap")
        try:
            mon.register_callback(tool, mon.events.PY_YIELD, lambda c, o, v: got.append(v))
            mon.set_local_events(tool, ag.__code__, mon.events.PY_YIELD)
            a = ag()
            try:
                a.asend(None).send(None)
            except StopIteration:
                pass
        finally:
            mon.set_local_events(tool, ag.__code__, 0)
            mon.register_callback(tool, mon.events.PY_YIELD, None)
            mon.free_tool_id(tool)
        return got[0]

    def _step(self, aw):
        try:
            return ("await", type(aw.send(None)).__name__)
        except StopIteration as e:
            return ("yield", repr(e.value))
        except Exception as e:
            return ("exc", type(e).__name__, str(e))

    def test_direct_yield_captured_wrapper_monitored_and_unmonitored(self):
        """R31-O6: direct `yield W` preserves W verbatim both monitored and unmonitored."""
        W = self._capture_wrapper(123)
        cap = []
        mon = sys.monitoring
        tool = 2
        try:
            mon.free_tool_id(tool)
        except ValueError:
            pass

        async def g(v):
            yield v

        def step(v):
            try:
                g(v).__anext__().send(None)
            except StopIteration as e:
                return e.value

        mon.use_tool_id(tool, "iter88_r31")
        try:
            mon.register_callback(tool, mon.events.PY_YIELD, lambda c, o, a: cap.append(a))
            mon.set_local_events(tool, g.__code__, mon.events.PY_YIELD)
            r = step(W)
            self.assertEqual(type(W).__name__, "async_generator_wrapped_value")
            self.assertIsNot(cap[-1], W)
            self.assertIs(r, W)
            mon.set_local_events(tool, g.__code__, 0)
            self.assertIs(step(W), W)
        finally:
            mon.set_local_events(tool, g.__code__, 0)
            mon.register_callback(tool, mon.events.PY_YIELD, None)
            mon.free_tool_id(tool)

    def test_stale_ag_yield_wrapped_cleared_on_py_yield_error(self):
        """R32-N2: PY_YIELD callback error on an unelided wrap must clear
        ag_yield_wrapped so a subsequent elided `yield W` returns W verbatim."""
        wrapped = self._capture_wrapper("inner_secret")

        async def template_ag(w):
            try:
                yield 111
            except RuntimeError:
                pass
            yield w

        co = template_ag.__code__
        first_yield_cu = next(
            i.offset // 2 for i in dis.get_instructions(co) if i.opname == "YIELD_VALUE"
        )
        ncu = len(co.co_code) // 2
        lt = bytearray()
        for i in range(ncu):
            lt.append(0x80 | (13 << 3) | 0)
            lt.append(2 if i == first_yield_cu else 0)
        co2 = co.replace(co_linetable=bytes(lt))
        ag_fn = types.FunctionType(co2, globals())

        count = [0]

        def raise_first(code, offset, val):
            if code is co2:
                count[0] += 1
                if count[0] == 1:
                    raise RuntimeError("abort_yield_1")

        mon = sys.monitoring
        tool = 2
        try:
            mon.free_tool_id(tool)
        except ValueError:
            pass
        mon.use_tool_id(tool, "iter88_stale")
        try:
            mon.register_callback(tool, mon.events.PY_YIELD, raise_first)
            mon.set_events(tool, mon.events.PY_YIELD)
            ag = ag_fn(wrapped)
            try:
                ag.asend(None).send(None)
            except StopIteration as e:
                res = e.value
            self.assertEqual(type(res).__name__, "async_generator_wrapped_value")
            self.assertIs(res, wrapped)
        finally:
            mon.set_events(tool, 0)
            mon.register_callback(tool, mon.events.PY_YIELD, None)
            mon.free_tool_id(tool)

    def test_await_yielding_captured_wrapper_and_aclose_and_async_for(self):
        """R32-O6: delegated `await` yielding a captured wrapper unwraps it and
        clears ag_running_async (and raises RuntimeError in aclose()), matching
        upstream CPython both via manual asend() and Python `async for`."""
        W = self._capture_wrapper("payload")

        @types.coroutine
        def leak(v):
            yield v

        async def ag():
            await leak(W)
            yield "after"

        a = ag()
        self.assertEqual(self._step(a.asend(None)), ("yield", "'payload'"))
        self.assertEqual(self._step(a.asend(None)), ("yield", "'after'"))

        async def ag2():
            try:
                yield 1
            finally:
                await leak(W)

        b = ag2()
        self.assertEqual(self._step(b.asend(None)), ("yield", "1"))
        self.assertEqual(
            self._step(b.aclose()),
            ("exc", "RuntimeError", "async generator ignored GeneratorExit"),
        )

        # Also exercise Send.AsyncGen / gi_async_step != NULL via `async for`.
        async def drive_async_for():
            out = []
            async for item in ag():
                out.append(item)
            return out

        coro = drive_async_for()
        with self.assertRaises(StopIteration) as cm:
            coro.send(None)
        self.assertEqual(cm.exception.value, ["payload", "after"])


if __name__ == "__main__":
    unittest.main()
