"""Iter 76C regression & contract tests for Round-25 Modules/*.c PyValue bugs:

- Opus R25-03 (itertools): pin borrowed iterators across _PyValue_IterStep /
  _PyValue_IterNext in batched, pairwise, cycle, islice, chain, and zip_longest
  (preserving upstream zip_longest reentrant exhaustion semantics).
- Neon R25-02: itertools.accumulate (and zip_longest) tp_iternext uses
  _PyValue_IterNextThunkExit (no return-value leak or dropped StopIteration.value).
- Opus R25-10 / Neon R25-03: _json encoder_call uses _PyValue_FromObjectResult
  for nullable _PyTuple_PackValues result under OOM.
- Opus R25-11 / Neon R25-05: array repr() & __reduce_ex__() use
  _PyValue_AsObjectResultAt for nullable PyValue helper results.
- Opus R25-13: _json list fast path checks PyUnicode_CheckExact on item
  separator so str-subclass __str__ is respected.
- Opus R25-14: _json allow_nan=False checks PyFloat_CheckExact so float-subclass
  __repr__ text & exceptions are preserved.
- Opus R25-15: TextIOWrapper.read() passes inline int/float to custom decoders
  before type checking, and tell() uses exact upstream float TypeError text.
- Opus R25-16: itertools.count(0, IntSub(1)) uses exact 1 in fast mode so
  IntSub.__radd__ is not invoked.
- Opus R25-17: collections._count_elements calls __iter__ before choosing the
  fast dict path so overrides installed by __iter__ take effect.
- Opus R25-18: Unpickler.memo setter preserves existing memo on validation or
  OOM failure.
- Opus R25-19: _pickle _Unpickler_MemoGet does not lose migrating entries on
  OOM, and note_serializing_item preserves pending exception __context__ on OOM.
- Opus R25-20: defaultdict.__missing__ does not commit key while raising
  MemoryError on return boxing.
- Audit siblings: _testinternalcapi/value_call.c nullable PyValue_FromObjectSteal
  under OOM and deque_clear OOM exception preservation.
"""

import array
import codecs
import collections
import functools
import gc
import io
import itertools
import json
import json.encoder
import _json
import _pickle
import unittest
import weakref

from test.support import import_helper


class TestIter76CR25ModulesPyValue(unittest.TestCase):
    # ------------------------------------------------------------------
    # Opus R25-03 (itertools): borrowed-iterator UAF & zip_longest numactive
    # ------------------------------------------------------------------
    def test_r25_03_pairwise_iterstep_reentrant_exhaust(self):
        keep = []
        nums = [10, 20, 30]

        class D:
            def __del__(self):
                for _ in pw:
                    pass
                keep.append(map(str, nums))

        d = {"a": D(), "b": 1, "c": 2}
        pw = itertools.pairwise(map(d.__delitem__, ["a", "b", "c"]))
        self.assertEqual(next(pw, "stop"), "stop")

    def test_r25_03_cycle_iterstep_reentrant_exhaust(self):
        class K(str):
            def __del__(self):
                for _ in range(3):
                    next(cyc)

        cyc = itertools.cycle(map(int, ["1"]))
        d = {K("k"): cyc}
        m = map(itertools.cycle.__next__, iter(functools.partial(d.pop, "k"), None))
        self.assertEqual(next(m), 1)

    def test_r25_03_islice_iterstep_reentrant_exhaust(self):
        class K(str):
            def __del__(self):
                for _ in range(3):
                    next(isl, None)

        isl = itertools.islice(map(int, ["1"]), None)
        d = {K("k"): isl}
        m = map(itertools.islice.__next__, iter(functools.partial(d.pop, "k"), None))
        self.assertEqual(next(m, "stop"), "stop")

    def test_r25_03_zip_longest_iterstep_reentrant_exhaust(self):
        keep = []
        inner = []

        class D:
            def __del__(self):
                inner.append(next(zl, "stop"))
                keep.append(iter(["STOLEN"]))

        d = {"a": D(), "b": 1, "c": 2}
        zl = itertools.zip_longest(map(d.__delitem__, ["a", "b", "c"]), iter([]),
                                   fillvalue="F")
        out = [next(zl, "stop") for _ in range(3)]
        self.assertEqual(out, [(None, "F"), (None, "F"), "stop"])
        self.assertEqual(inner, [(None, "F")])

    def test_r25_03_chain_iterstep_reentrant_exhaust(self):
        keep = []
        victim = ("STOLEN",)

        class D:
            def __del__(self):
                for _ in ch:
                    pass
                keep.append(iter(victim))

        d = {"a": D(), "b": 1, "c": 2}
        mp = map(d.__delitem__, ["a", "b", "c"])
        src = itertools.batched(mp, 1)
        ch = itertools.chain.from_iterable(src)
        self.assertIsNone(next(ch, "stop"))

    def test_r25_03_batched_iterstep_reentrant_exhaust(self):
        keep = []

        class D:
            def __del__(self):
                for _ in bt:
                    pass
                keep.append(map(str, [1, 2, 3]))

        d = {"a": D(), "b": 1, "c": 2}
        bt = itertools.batched(map(d.__delitem__, ["a", "b", "c"]), 2)
        self.assertEqual(next(bt, "stop"), (None,))

    # ------------------------------------------------------------------
    # Neon R25-02: accumulate & zip_longest tp_iternext StopIteration.value
    # ------------------------------------------------------------------
    def test_neon_r25_02_accumulate_tp_iternext_no_leak(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")

        class Sentinel:
            pass

        def gen(payload):
            if False:
                yield 1
            return payload

        for factory in (itertools.accumulate, itertools.pairwise):
            p = Sentinel()
            ref = weakref.ref(p)
            it = factory(gen(p))
            del p
            item, exc = _testinternalcapi.iternext_call(it)
            self.assertIsNone(item)
            self.assertIsInstance(exc, StopIteration)
            self.assertIs(exc.value, ref())
            del item, exc, it
            gc.collect()
            self.assertIsNone(ref())

    # ------------------------------------------------------------------
    # Opus R25-16: itertools.count(0, IntSub(1)) fast mode exact step 1
    # ------------------------------------------------------------------
    def test_r25_16_itertools_count_step_subclass(self):
        class IntSub(int):
            def __radd__(self, other):
                return "WRONG"

            def __add__(self, other):
                return "ADD"

            def __repr__(self):
                return f"IntSub({int(self)})"

        c1 = itertools.count(0, IntSub(1))
        self.assertEqual(repr(c1), "count(0)")
        out1 = [next(c1), next(c1)]
        self.assertEqual(out1, [0, 1])
        self.assertEqual([type(x) for x in out1], [int, int])

        c2 = itertools.count(IntSub(0), IntSub(1))
        self.assertEqual(repr(c2), "count(0)")
        self.assertEqual([next(c2), next(c2)], [0, 1])

        # Slow mode (step != 1 or start overflows Py_ssize_t) preserves subclass
        c3 = itertools.count(0, IntSub(2))
        self.assertEqual([next(c3), next(c3)], [0, "WRONG"])

        c4 = itertools.count(1 << 100, IntSub(1))
        self.assertEqual([next(c4), next(c4)], [1 << 100, "WRONG"])

    # ------------------------------------------------------------------
    # Opus R25-10 / Neon R25-03: _json encoder_call OOM result tuple
    # ------------------------------------------------------------------
    def test_r25_10_json_encoder_oom_result_tuple(self):
        _testcapi = import_helper.import_module("_testcapi")
        enc = json.encoder.c_make_encoder(
            None, None, json.encoder.encode_basestring_ascii, None,
            ":", ",", False, False, True)
        keep = []
        for k in range(30):
            keep.append([(object(),) for _ in range(1000)])
            r = None
            _testcapi.set_nomemory(k, k + 1)
            try:
                r = enc(None, 0)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            keep.append(r)

        enc2 = _json.make_encoder(
            {}, None, _json.encode_basestring_ascii, None,
            ": ", ", ", False, False, True)
        s = "hello_world_long_string_" * 10
        hold = [(i,) for i in range(4000)]
        for k in range(15):
            hold.extend((i,) for i in range(50))
            _testcapi.set_nomemory(k, 0)
            try:
                enc2(s, 0)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

    # ------------------------------------------------------------------
    # Opus R25-13: _json list fast path str-subclass item separator
    # ------------------------------------------------------------------
    def test_r25_13_json_list_separator_str_subclass(self):
        class S(str):
            def __str__(self):
                return " | "

        sep = (S(","), ":")
        self.assertEqual(json.dumps({"a": 1, "b": 2}, separators=sep),
                         '{"a":1 | "b":2}')
        self.assertEqual(json.dumps([1, 2.5, "x"], separators=sep),
                         '[1 | 2.5 | "x"]')
        self.assertEqual(json.dumps((1, 2, 3), separators=sep),
                         "[1 | 2 | 3]")

    # ------------------------------------------------------------------
    # Opus R25-14: _json allow_nan=False float-subclass __repr__
    # ------------------------------------------------------------------
    def test_r25_14_json_nonfinite_float_subclass_repr(self):
        class F(float):
            def __repr__(self):
                return "F-REPR"

        class G(float):
            def __repr__(self):
                raise RuntimeError("repr called")

        for obj in (F("nan"), [F("inf")], {F("inf"): 1}):
            with self.assertRaises(ValueError) as cm:
                json.dumps(obj, allow_nan=False)
            self.assertTrue(str(cm.exception).endswith("F-REPR"),
                            str(cm.exception))

        for obj in (G("nan"), {G("inf"): 1}):
            with self.assertRaisesRegex(RuntimeError, "repr called"):
                json.dumps(obj, allow_nan=False)

    # ------------------------------------------------------------------
    # Opus R25-11 / Neon R25-05: array repr() & __reduce_ex__() NULL steal
    # ------------------------------------------------------------------
    def test_r25_11_array_repr_and_reduce_ex_error_and_oom(self):
        _testcapi = import_helper.import_module("_testcapi")

        a = array.array("w")
        a.frombytes(b"\xff\xff\xff\xff")
        with self.assertRaises(UnicodeDecodeError):
            repr(a)
        with self.assertRaises(ValueError):
            a.__reduce_ex__(2)

        ai = array.array("i", [1, 2, 3])
        _hold = [[i] for i in range(4000)]
        for k in range(10):
            _testcapi.set_nomemory(k, 0)
            try:
                repr(ai)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            _testcapi.set_nomemory(k, 0)
            try:
                ai.__reduce_ex__(3)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

    # ------------------------------------------------------------------
    # Opus R25-15: TextIOWrapper.read() inline decoder & tell() float msg
    # ------------------------------------------------------------------
    def test_r25_15_textio_read_inline_and_tell_float_msg(self):
        class Dec(codecs.IncrementalDecoder):
            def decode(self, data, final=False):
                return f"<{data!r}>"

        codec_name = "iter76c_s14codec"
        info = codecs.CodecInfo(
            name=codec_name,
            encode=codecs.utf_8_encode,
            decode=codecs.utf_8_decode,
            incrementaldecoder=Dec,
        )
        codecs.register(lambda n: info if n == codec_name else None)

        class Buf(io.BytesIO):
            result = None

            def writable(self):
                return False

            def read(self, *a):
                return self.result

        for value in (2**60, 5, 2.5):
            b = Buf()
            b.result = value
            t = io.TextIOWrapper(b, encoding=codec_name, newline="\n")
            self.assertEqual(t.read(), f"<{value!r}>")

        class TellBuf(io.BytesIO):
            bad = False

            def tell(self):
                return 1.5 if self.bad else super().tell()

        tb = TellBuf(b"abcdef")
        tw = io.TextIOWrapper(tb, encoding="utf-8")
        tw.read(1)
        tb.bad = True
        try:
            with self.assertRaises(TypeError) as cm:
                tw.tell()
            self.assertEqual(
                str(cm.exception),
                "'float' object cannot be interpreted as an integer",
            )
        finally:
            tb.bad = False

        # Opus S14 Py_DEBUG hardening: inline int buffer raises AttributeError
        with self.assertRaises(AttributeError):
            io.TextIOWrapper(5, encoding="utf-8")

    # ------------------------------------------------------------------
    # Opus R25-17: collections._count_elements checks fast path after __iter__
    # ------------------------------------------------------------------
    def test_r25_17_collections_count_elements_override_in_iter(self):
        class M(dict):
            pass

        class It:
            def __iter__(self):
                M.__setitem__ = lambda self, k, v: dict.__setitem__(self, k, v * 100)
                return iter(["a", "b", "a"])

        m = M()
        collections._count_elements(m, It())
        self.assertEqual(dict(m), {"a": 10100, "b": 100})

    # ------------------------------------------------------------------
    # Opus R25-20: defaultdict.__missing__ OOM must not commit key
    # ------------------------------------------------------------------
    def test_r25_20_defaultdict_missing_oom_no_commit(self):
        _testcapi = import_helper.import_module("_testcapi")
        BIG = 1 << 40

        def factory():
            return BIG

        for _ in range(30):
            collections.defaultdict(factory).__missing__("k")

        for k in range(15):
            dd = collections.defaultdict(factory)
            oom = False
            _testcapi.set_nomemory(k, k + 1)
            try:
                dd.__missing__("k")
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            if oom:
                self.assertNotIn("k", dd, f"key committed despite MemoryError at k={k}")

    # ------------------------------------------------------------------
    # Opus R25-18: Unpickler.memo = <invalid> preserves existing memo
    # ------------------------------------------------------------------
    def test_r25_18_pickle_set_memo_preserves_existing_on_error(self):
        u = _pickle.Unpickler(io.BytesIO(_pickle.dumps([1, 2], 2) + b"h\x00."))
        self.assertEqual(u.load(), [1, 2])
        before = u.memo.copy()
        self.assertEqual(before, {0: [1, 2]})

        with self.assertRaises(TypeError):
            u.memo = {"bad": 1}
        self.assertEqual(u.memo.copy(), before)

        with self.assertRaises(ValueError):
            u.memo = {0: "x", -1: "y"}
        self.assertEqual(u.memo.copy(), before)

        self.assertEqual(u.load(), [1, 2])

    # ------------------------------------------------------------------
    # Opus R25-19: _Unpickler_MemoGet OOM & note_serializing_item OOM context
    # ------------------------------------------------------------------
    def test_r25_19a_pickle_memoget_oom_preserves_entry(self):
        _testcapi = import_helper.import_module("_testcapi")
        BIG = 2**40
        fill = b"\x8a\x06" + BIG.to_bytes(6, "little") + b"r\x28\x00\x00\x000"
        for i in range(21):
            fill += b"K" + bytes([i]) + b"q" + bytes([i]) + b"0"
        fill += b"K\x21q\x210"
        fill += b"N."
        GET = b"h\x28."

        class File:
            def __init__(self, data):
                self.bio = io.BytesIO(data)
                self.read = self.bio.read
                self.readline = self.bio.readline

        for k in range(60):
            f = File(fill + GET)
            u = _pickle.Unpickler(f)
            self.assertIsNone(u.load())
            oom = False
            try:
                _testcapi.set_nomemory(k, k + 1)
                u.load()
            except MemoryError:
                oom = True
            finally:
                _testcapi.remove_mem_hooks()
            if oom:
                f.bio.seek(len(fill))
                self.assertEqual(u.load(), BIG, f"memo entry lost at k={k}")

    def test_r25_19b_pickle_note_oom_preserves_context(self):
        _testcapi = import_helper.import_module("_testcapi")

        def lost_context(key):
            lost = set()
            for k in range(50):
                exc = ValueError("original")

                class R:
                    def __reduce_ex__(self, proto):
                        _testcapi.set_nomemory(k, k + 1)
                        raise exc

                err = None
                try:
                    _pickle.dumps({key: R()})
                except (ValueError, MemoryError) as e:
                    err = e
                finally:
                    _testcapi.remove_mem_hooks()
                if isinstance(err, MemoryError) and err.__context__ is not exc:
                    lost.add(k)
            return lost

        control = lost_context("k")
        for inline_key in (1000, 1.5):
            extra = lost_context(inline_key) - control
            self.assertFalse(
                extra,
                f"original exception dropped for key={inline_key!r} at k={sorted(extra)}",
            )

    # ------------------------------------------------------------------
    # Audit siblings: _testinternalcapi/value_call.c OOM & deque_clear OOM
    # ------------------------------------------------------------------
    def test_audit_sibling_value_call_oom(self):
        _testcapi = import_helper.import_module("_testcapi")
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        vc = _testinternalcapi.VCall()
        for fn in (
            lambda: _testinternalcapi.vc_args(1, 2, a=3),
            lambda: _testinternalcapi.vc_call_first(lambda: None, a=1, b=2),
            lambda: vc(1, 2),
        ):
            for k in range(12):
                _testcapi.set_nomemory(k, 0)
                try:
                    fn()
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()

    def test_audit_sibling_deque_clear_preserves_exception(self):
        _testcapi = import_helper.import_module("_testcapi")

        def g():
            d = collections.deque([1, 2])
            _testcapi.set_nomemory(0, 0)
            raise ValueError("boom")

        caught = False
        try:
            g()
        except MemoryError:
            _testcapi.remove_mem_hooks()
            caught = True
        finally:
            _testcapi.remove_mem_hooks()
        self.assertTrue(caught)


if __name__ == "__main__":
    unittest.main()
