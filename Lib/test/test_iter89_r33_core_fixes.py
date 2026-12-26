"""Regression tests for Round-33 core runtime & compiler fixes (Track 89A):
1. Safe non-owning feedback pointer resolution (trace/policy.c callee.exec,
   method/inline_plan.c _PyFbBinary.method) and mj_pic_rows_same_payload.
2. Honest effect declaration for call.ClassifyEx under OOM (_PyHonesty_Check).
3. Symmetric marshal._loads_pyc(), upstream-parity marshal.loads() ignoring
   trailing PYIR bytes, importlib .pyc PYIR attachment, and PYIR v2 validator
   hardening.
4. frame.f_lineno identity jump on duplicated finally blocks matching upstream.
"""

import gc
import importlib.util
import marshal
import os
import py_compile
import shutil
import struct
import sys
import tempfile
import types
import unittest

try:
    import _testcapi
except ImportError:
    _testcapi = None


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


def _r33_kw_callee(a, b=2, *, c=3, **kw):
    return a + b + c + len(kw)


def _r33_callex(args, kw):
    return _r33_kw_callee(*args, **kw)


def _r33_kw_caller(n):
    t = 0
    for i in range(n):
        t += _r33_kw_callee(i, b=i + 1, c=i + 2, d=i + 3)
    return t


def _r33_arith(x, y):
    s = 0
    for i in range(8):
        if i % 2 == 0:
            s += x * 3 - y
        else:
            s ^= (x + i)
    return s


class FeedbackLivenessTests(unittest.TestCase):
    def test_trace_policy_callee_exec_freed_no_uaf(self):
        """Specialize Call.Exact on a large callee, free the callee and its
        _PyCodeExec, then trigger TraceJIT pre-admission scan on the caller."""
        def make_callee():
            ns = {}
            exec("def g(x):\n" + "    x += 1\n" * 50 + "    return x\n", ns)
            return ns["g"]

        def caller(n, call_it, box):
            s = 0
            for i in range(n):
                if call_it:
                    s += box[0](i)
                else:
                    s += i
            return s

        g = make_callee()
        for _ in range(30):
            self.assertEqual(g(1), 51)
        box = [g]
        self.assertEqual(caller(15, True, box), sum(range(15)) + 15 * 50)

        del g
        box[0] = None
        gc.collect()
        gc.collect()

        self.assertEqual(caller(5000, False, box), sum(range(5000)))

    def test_method_inline_binary_method_freed_class_and_deleted_dunder(self):
        """Method JIT inline planning must validate _PyFbBinary.method liveness
        against the live LHS type version before dereferencing."""
        # Case 1: entire heap class GC'd
        def caller(n, do_add, box):
            s = 0
            for i in range(n):
                if do_add:
                    s += box[0] + 1
                else:
                    s += i
            return s

        def setup():
            class A:
                def __init__(self, x):
                    self.x = x

                def __add__(self, other):
                    return self.x + other

            self.assertEqual(caller(10, True, [A(10)]), 110)

        setup()
        gc.collect()
        gc.collect()

        total = 0
        for _ in range(200):
            total += caller(50, False, [None])
        self.assertEqual(total, 200 * sum(range(50)))

        # Case 2: class stays alive, __add__ deleted after filling function freelist
        class C:
            def __add__(self, other):
                return 1

        def f(x, y, do_add, n):
            acc = 0
            if do_add:
                for _ in range(32):
                    acc += x + y
            for i in range(n):
                acc += i
            return acc

        c = C()
        self.assertEqual(f(c, c, True, 1), 32)
        dead_fns = [eval("lambda: 0") for _ in range(500)]
        del dead_fns
        del C.__add__
        gc.collect()

        total2 = 0
        for _ in range(500):
            total2 += f(c, c, False, 50)
        self.assertEqual(total2, 500 * sum(range(50)))

    def test_method_inline_nested_binary_method_freed_no_uaf(self):
        """Nested Add.PyMethod / Binary.PyMethod feedback in an inlined callee
        must also validate _PyFbBinary.method liveness before dereferencing."""
        def mid(do_add, x):
            if do_add:
                return x + 1
            return 7

        def caller(n, do_add, box):
            s = 0
            for i in range(n):
                s += mid(do_add, box[0])
            return s

        def setup():
            class A:
                def __init__(self, x):
                    self.x = x

                def __add__(self, other):
                    return self.x + other

            a = A(10)
            for _ in range(25):
                self.assertEqual(mid(True, a), 11)
            self.assertEqual(caller(10, True, [a]), 110)

        setup()
        gc.collect()
        gc.collect()

        total = 0
        for _ in range(300):
            total += caller(40, False, [None])
        self.assertEqual(total, 300 * 40 * 7)

    def test_live_binary_method_still_works(self):
        """Ensure live Add.PyMethod / Binary.PyMethod specialization and
        inlining keep working normally."""
        class Vec:
            def __init__(self, v):
                self.v = v

            def __add__(self, other):
                return self.v + other

            def __sub__(self, other):
                return self.v - other

        def drive(v, n):
            s = 0
            for i in range(n):
                s += (v + i) + (v - i)
            return s

        v = Vec(10)
        for _ in range(200):
            self.assertEqual(drive(v, 20), 20 * 20)


class ClassifyCallExHonestyTests(unittest.TestCase):
    @unittest.skipIf(_testcapi is None or not hasattr(_testcapi, "set_nomemory"),
                     "requires _testcapi.set_nomemory")
    def test_classify_callex_nomemory_no_honesty_abort(self):
        """call.ClassifyEx declares absorbed allocation and Code.* writes so
        OOM inside _PySpec_PrepareFunctionExec never trips _PyHonesty_Check."""
        def run(k):
            def fresh(a, b):
                return a * 2 + b

            _testcapi.set_nomemory(k)
            try:
                return fresh(*(3, 4))
            except MemoryError:
                return -1
            finally:
                _testcapi.remove_mem_hooks()

        res = [run(k) for k in range(20)]
        self.assertEqual(len(res), 20)
        self.assertIn(-1, res)
        self.assertIn(10, res)


@unittest.skipUnless(
    hasattr(marshal, "_dumps_pyc") and hasattr(marshal, "_loads_pyc"),
    "requires PYIR .pyc marshal support",
)
class MarshalLoadsPycAndValidatorTests(unittest.TestCase):
    def test_marshal_loads_ignores_trailing_pyir_and_loads_pyc_attaches(self):
        """Generic marshal.loads() ignores trailing PYIR bytes (matching
        upstream CPython), whereas marshal._loads_pyc() attaches validated PYIR."""
        def sample(n):
            acc = 0
            for i in range(n):
                acc += i * 2 + 1
            return acc

        plain = marshal.dumps(sample.__code__)
        with_ir = marshal._dumps_pyc(sample.__code__)
        self.assertIn(PYIR_MAGIC_V2, with_ir[len(plain):])

        co_plain = marshal.loads(plain)
        co_generic = marshal.loads(with_ir)
        co_pyc = marshal._loads_pyc(with_ir)

        # Generic marshal.loads must not attach the trailing PYIR blob.
        self.assertEqual(sys.getsizeof(co_generic), sys.getsizeof(co_plain))
        # Symmetric marshal._loads_pyc must attach the validated PYIR blob.
        self.assertGreater(sys.getsizeof(co_pyc), sys.getsizeof(co_plain))

        for co in (co_plain, co_generic, co_pyc):
            fn = types.FunctionType(co, {"range": range})
            self.assertEqual(fn(20), sample(20))

    def test_importlib_pyc_attaches_cached_pyir(self):
        """Real .pyc imports via importlib call marshal._loads_pyc() and attach
        the persisted PYIR blob end-to-end."""
        tmpdir = tempfile.mkdtemp(prefix="iter89_pyc_")
        try:
            mod_path = os.path.join(tmpdir, "sample_iter89_pyc_mod.py")
            with open(mod_path, "w", encoding="utf-8") as f:
                f.write(
                    "def compute(n):\n"
                    "    s = 0\n"
                    "    for i in range(n):\n"
                    "        s += i * 3 + 1\n"
                    "    return s\n"
                )
            pyc_path = py_compile.compile(mod_path, doraise=True)
            with open(pyc_path, "rb") as f:
                raw_pyc = f.read()
            self.assertIn(PYIR_MAGIC_V2, raw_pyc[16:])

            spec = importlib.util.spec_from_file_location(
                "sample_iter89_pyc_mod", pyc_path
            )
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            plain_co = marshal.loads(marshal.dumps(mod.compute.__code__))
            self.assertGreater(
                sys.getsizeof(mod.compute.__code__), sys.getsizeof(plain_co)
            )
            self.assertEqual(mod.compute(15), sum(i * 3 + 1 for i in range(15)))
        finally:
            shutil.rmtree(tmpdir)

    def test_loads_pyc_rejects_cell_noncell_local(self):
        """_PyIR_ROLE_CELL and CellMake must reference valid cell/free slots."""
        def f(x):
            c = 123

            def inner():
                return c

            return c + x + inner()

        expected = f(42)
        plain_size = sys.getsizeof(marshal.loads(marshal.dumps(f.__code__)))
        raw = bytearray(marshal._dumps_pyc(f.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        w_off = idx + 32 + PYIR_EH_SIZE
        nwords = struct.unpack_from("=I", raw, idx + 32 + 16)[0]
        rejected = 0
        for wi in range(1, nwords):
            w = struct.unpack_from("=Q", raw, w_off + wi * 8)[0]
            if ((w >> 16) & 0xFFF) in (1, 2):
                buf = bytearray(raw)
                struct.pack_into("=Q", buf, w_off + wi * 8, w & ~(0xFFF << 16))
                forged = _forge_pyir_v2_checksum(buf)
                # Generic marshal.loads ignores trailing PYIR completely.
                co_gen = marshal.loads(forged)
                self.assertEqual(sys.getsizeof(co_gen), plain_size)
                self.assertEqual(types.FunctionType(co_gen, {})(42), expected)
                # marshal._loads_pyc rejects invalid cell-role mutations and
                # never crashes on any valid mutated IR.
                co_pyc = marshal._loads_pyc(forged)
                if sys.getsizeof(co_pyc) == plain_size:
                    rejected += 1
                    self.assertEqual(types.FunctionType(co_pyc, {})(42), expected)
                else:
                    try:
                        types.FunctionType(co_pyc, {})(42)
                    except Exception:
                        pass
        self.assertGreater(rejected, 0)

    def test_loads_pyc_rejects_dst_const_slot_overwrite(self):
        """_PyIR_ROLE_DST must not target borrowed constant slots."""
        def f(x):
            s = 0
            for i in range(x):
                s += 10 + 20 + 30
                if i == 2:
                    s += 10 + 20 + 30
            return [s, x]

        expected = f(5)
        plain_size = sys.getsizeof(marshal.loads(marshal.dumps(f.__code__)))
        raw = bytearray(marshal._dumps_pyc(f.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        hdr = struct.unpack_from(PYIR_EH_FMT, raw, idx + 32)
        nwords, const_first = hdr[2], hdr[9]
        w_off = idx + 32 + PYIR_EH_SIZE
        rejected = 0
        for wi in range(1, nwords):
            buf = bytearray(raw)
            w = struct.unpack_from("=Q", buf, w_off + wi * 8)[0]
            w2 = (w & ~(0xFFF << 16)) | (const_first << 16)
            struct.pack_into("=Q", buf, w_off + wi * 8, w2)
            forged = _forge_pyir_v2_checksum(buf)
            co_gen = marshal.loads(forged)
            self.assertEqual(sys.getsizeof(co_gen), plain_size)
            self.assertEqual(
                types.FunctionType(co_gen, {"range": range})(5), expected
            )
            co_pyc = marshal._loads_pyc(forged)
            if sys.getsizeof(co_pyc) == plain_size:
                rejected += 1
                self.assertEqual(
                    types.FunctionType(co_pyc, {"range": range})(5), expected
                )
            else:
                try:
                    types.FunctionType(co_pyc, {"range": range})(5)
                except Exception:
                    pass
        self.assertGreater(rejected, 0)

    def test_loads_pyc_rejects_function_make_noncode_operand(self):
        """Function.Make's code operand must be proven to be a PyCodeObject."""
        def f(x):
            y = x + 1

            def inner():
                return 1

            return inner() + y

        expected = f(5)
        plain_size = sys.getsizeof(marshal.loads(marshal.dumps(f.__code__)))
        raw = bytearray(marshal._dumps_pyc(f.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        w_off = idx + 32 + PYIR_EH_SIZE
        nwords = struct.unpack_from("=I", raw, idx + 32 + 16)[0]
        rejected = 0
        for wi in range(1, nwords):
            w = struct.unpack_from("=Q", raw, w_off + wi * 8)[0]
            if ((w >> 28) & 0xFFF) != 0:
                buf = bytearray(raw)
                struct.pack_into("=Q", buf, w_off + wi * 8, w & ~(0xFFF << 28))
                forged = _forge_pyir_v2_checksum(buf)
                co_gen = marshal.loads(forged)
                self.assertEqual(sys.getsizeof(co_gen), plain_size)
                self.assertEqual(types.FunctionType(co_gen, {})(5), expected)
                co_pyc = marshal._loads_pyc(forged)
                if sys.getsizeof(co_pyc) == plain_size:
                    rejected += 1
                    self.assertEqual(types.FunctionType(co_pyc, {})(5), expected)
                else:
                    try:
                        types.FunctionType(co_pyc, {})(5)
                    except Exception:
                        pass
        self.assertGreater(rejected, 0)

    def test_loads_pyc_rejects_live_temp_at_return_empty(self):
        """Return.Empty must have all non-return temporary slots vacant."""
        def f(x):
            a = [1, 2, x]
            return (*a,)

        expected = f(3)
        plain_size = sys.getsizeof(marshal.loads(marshal.dumps(f.__code__)))
        raw = bytearray(marshal._dumps_pyc(f.__code__))
        idx = raw.find(PYIR_MAGIC_V2)
        w_off = idx + 32 + PYIR_EH_SIZE
        nwords = struct.unpack_from("=I", raw, idx + 32 + 16)[0]
        rejected = 0
        for wi in range(1, nwords):
            w = struct.unpack_from("=Q", raw, w_off + wi * 8)[0]
            for field in (2, 3):
                buf = bytearray(raw)
                struct.pack_into(
                    "=Q", buf, w_off + wi * 8, w & ~(0xFFF << (16 + 12 * field))
                )
                forged = _forge_pyir_v2_checksum(buf)
                co_gen = marshal.loads(forged)
                self.assertEqual(sys.getsizeof(co_gen), plain_size)
                self.assertEqual(types.FunctionType(co_gen, {})(3), expected)
                co_pyc = marshal._loads_pyc(forged)
                if sys.getsizeof(co_pyc) == plain_size:
                    rejected += 1
                    self.assertEqual(types.FunctionType(co_pyc, {})(3), expected)
                else:
                    try:
                        types.FunctionType(co_pyc, {})(3)
                    except Exception:
                        pass
        self.assertGreater(rejected, 0)

    def test_loads_pyc_rejects_double_consume_overwrite_and_bad_enum(self):
        """Validator must reject double-consumed temp slots, writes into live
        temp slots, and out-of-range opcode enum immediates (e.g. OpenIter)."""
        # Double-consume of temp slot in CallEx operands
        plain1 = sys.getsizeof(marshal.loads(marshal.dumps(_r33_callex.__code__)))
        raw1 = bytearray(marshal._dumps_pyc(_r33_callex.__code__))
        idx1 = raw1.find(PYIR_MAGIC_V2)
        raw1[idx1 + 122] = 4
        forged1 = _forge_pyir_v2_checksum(raw1)
        for loader in (marshal.loads, marshal._loads_pyc):
            co = loader(forged1)
            self.assertEqual(sys.getsizeof(co), plain1)
            fn = types.FunctionType(co, globals())
            self.assertEqual(fn((1, 2), {"c": 3, "z": 4}), 7)

        # Overwrite live temp slot
        expected_kw = _r33_kw_caller(4)
        plain2 = sys.getsizeof(marshal.loads(marshal.dumps(_r33_kw_caller.__code__)))
        raw2 = bytearray(marshal._dumps_pyc(_r33_kw_caller.__code__))
        idx2 = raw2.find(PYIR_MAGIC_V2)
        raw2[idx2 + 219] = 0
        raw2[idx2 + 221] = 10
        forged2 = _forge_pyir_v2_checksum(raw2)
        for loader in (marshal.loads, marshal._loads_pyc):
            co = loader(forged2)
            self.assertEqual(sys.getsizeof(co), plain2)
            fn = types.FunctionType(co, globals())
            self.assertEqual(fn(4), expected_kw)

        # Out-of-range OpenIter mode immediate
        expected_arith = _r33_arith(3, 1)
        plain3 = sys.getsizeof(marshal.loads(marshal.dumps(_r33_arith.__code__)))
        raw3 = bytearray(marshal._dumps_pyc(_r33_arith.__code__))
        idx3 = raw3.find(PYIR_MAGIC_V2)
        raw3[idx3 + 151] = 1
        forged3 = _forge_pyir_v2_checksum(raw3)
        for loader in (marshal.loads, marshal._loads_pyc):
            co = loader(forged3)
            self.assertEqual(sys.getsizeof(co), plain3)
            fn = types.FunctionType(co, globals())
            self.assertEqual(fn(3, 1), expected_arith)


class FrameLinenoIdentityJumpTests(unittest.TestCase):
    def test_flineno_duplicated_finally_identity_jump(self):
        """Setting f_lineno to the current line inside a duplicated finally
        copy must jump to the first compatible copy, matching upstream."""
        def f(x):
            try:
                if x:
                    return 1
            finally:
                y = 0
            return 2

        target_line = f.__code__.co_firstlineno + 5
        done = False

        def tr(fr, ev, arg):
            nonlocal done
            if (
                fr.f_code is f.__code__
                and ev == "line"
                and fr.f_lineno == target_line
                and not done
            ):
                done = True
                fr.f_lineno = target_line
            return tr

        old = sys.gettrace()
        sys.settrace(tr)
        try:
            r = f(False)
        finally:
            sys.settrace(old)
        self.assertTrue(done)
        self.assertEqual(r, 1)

    def test_flineno_normal_same_line_identity_jump(self):
        """Self-jumping on a non-duplicated statement line repeats cleanly."""
        hits = []

        def f():
            x = 0
            x += 1
            return x

        line = f.__code__.co_firstlineno + 2
        done = False

        def tr(fr, ev, arg):
            nonlocal done
            if fr.f_code is f.__code__ and ev == "line":
                hits.append(fr.f_lineno)
                if fr.f_lineno == line and not done:
                    done = True
                    fr.f_lineno = line
            return tr

        old = sys.gettrace()
        sys.settrace(tr)
        try:
            r = f()
        finally:
            sys.settrace(old)
        self.assertTrue(done)
        self.assertEqual(r, 1)
        self.assertEqual(hits.count(line), 1)


if __name__ == "__main__":
    unittest.main()
