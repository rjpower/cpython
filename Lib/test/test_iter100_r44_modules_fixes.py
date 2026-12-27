"""Regression tests for Round-44 Modules/ bug fixes (Iter 100, Track 100B):
- functools._lru_cache_wrapper forwarding non-string **kwargs across maxsize modes
- functools.partial handling non-string / inline-value keys in partial.keywords
- operator.methodcaller forwarding non-string **kwargs to tp_call methods
- _opcode.get_ir_word_length rejecting out-of-range and invalid IR handler IDs
"""

import functools
import operator
import unittest

import _opcode


class TestLruCacheNonStrKwargs(unittest.TestCase):
    def test_format_non_str_kwargs_all_maxsizes(self):
        for size in (0, None, 128):
            for typed in (False, True):
                with self.subTest(maxsize=size, typed=typed):
                    f = functools.lru_cache(maxsize=size, typed=typed)("{}-{}".format)
                    self.assertEqual(f(1, 2, **{1: 2}), "1-2")
                    self.assertEqual(f(1, 2, **{1: 2}), "1-2")
                    info = f.cache_info()
                    if size == 0:
                        self.assertEqual(info.hits, 0)
                        self.assertEqual(info.misses, 2)
                        self.assertEqual(info.currsize, 0)
                    else:
                        self.assertEqual(info.hits, 1)
                        self.assertEqual(info.misses, 1)
                        self.assertEqual(info.currsize, 1)

    def test_mixed_and_various_non_str_keys(self):
        for size in (0, None, 128):
            f = functools.lru_cache(maxsize=size)("{}-{k}".format)
            kw = {"k": "ok", 1: 2, (3, 4): 5, None: 6, 7.5: 8, True: 9}
            self.assertEqual(f("x", **kw), "x-ok")
            self.assertEqual(f("x", **kw), "x-ok")

    def test_nested_lru_cache_and_partial_wrapper(self):
        inner = functools.lru_cache(maxsize=0)("{}-{}".format)
        outer = functools.lru_cache(maxsize=16)(inner)
        self.assertEqual(outer(10, 20, **{1: 2}), "10-20")
        self.assertEqual(outer(10, 20, **{1: 2}), "10-20")
        self.assertEqual(outer.cache_info().hits, 1)

        p = functools.partial("{}".format, 42)
        cached_p = functools.lru_cache(maxsize=16)(p)
        self.assertEqual(cached_p(**{1: 2}), "42")
        self.assertEqual(cached_p(**{1: 2}), "42")
        self.assertEqual(cached_p.cache_info().hits, 1)

    def test_vectorcall_fast_path_for_pyfunc(self):
        @functools.lru_cache(maxsize=32)
        def add(a, b=1):
            return a + b

        total = 0
        for i in range(60):
            total += add(i % 8, b=2)
        self.assertEqual(total, sum((i % 8) + 2 for i in range(60)))
        self.assertEqual(add.cache_info().misses, 8)
        self.assertEqual(add.cache_info().hits, 52)


class TestPartialNonStrKwargs(unittest.TestCase):
    def test_tp_call_callable_accepts_non_str_kwargs(self):
        self.assertEqual(functools.partial("{}".format, 1)(**{1: 2}), "1")
        self.assertEqual(functools.partial("{}".format, 1, **{1: 2})(), "1")
        self.assertEqual(
            functools.partial("{}".format, **{1: 2})(1, **{3: 4}), "1"
        )

    def test_vectorcall_callable_non_str_keywords_no_abort(self):
        # Inline-int or non-str keys in partial.keywords must never violate
        # the vectorcall kwnames object/str invariant or abort; dict accepts
        # them (matching upstream partial_vectorcall), while int and unbound
        # str.format raise TypeError.
        self.assertEqual(functools.partial(dict, **{1: 2})(), {1: 2})
        for fn in (int, str.format):
            p = functools.partial(fn, **{1: 2})
            with self.assertRaises(TypeError):
                p()

        p_mut = functools.partial(dict)
        p_mut.keywords[1] = 2
        self.assertEqual(p_mut(), {1: 2})

        p_lam = functools.partial(lambda **kw: kw, **{1: 2})
        with self.assertRaises(TypeError):
            p_lam()

        p_merge = functools.partial(lambda **kw: kw, a=1, **{2: 3})
        with self.assertRaises(TypeError):
            p_merge(a=4, b=5)

    def test_normal_partial_vectorcall_hot_loop(self):
        p = functools.partial(dict, a=1)
        for i in range(60):
            self.assertEqual(p(b=i), {"a": 1, "b": i})


class TestMethodcallerNonStrKwargs(unittest.TestCase):
    def test_format_non_str_kwargs(self):
        mc = operator.methodcaller("format", 1, **{1: 2})
        self.assertEqual(mc("{}"), "1")

        # Exercise hot loop (Method & Trace JIT)
        for _ in range(60):
            self.assertEqual(mc("{}"), "1")

    def test_many_positional_args_and_mixed_kwargs(self):
        mc_many = operator.methodcaller("format", 1, 2, 3, 4, 5, 6, 7, 8, **{1: 2})
        self.assertEqual(mc_many("{0}-{7}"), "1-8")

        mc_mixed = operator.methodcaller("format", 1, a=2, **{3: 4})
        self.assertEqual(mc_mixed("{}-{a}"), "1-2")

    def test_missing_attr_raises_attribute_error(self):
        mc = operator.methodcaller("nonexistent_method", **{1: 2})
        with self.assertRaises(AttributeError):
            mc(object())

    def test_inline_value_receiver_and_py_method_reject_non_str_kwargs(self):
        mc_int = operator.methodcaller("bit_length", **{1: 2})
        with self.assertRaises(TypeError):
            mc_int(42)

        class C:
            def m(self, *args, **kw):
                return (args, kw)

        mc_py = operator.methodcaller("m", 1, **{1: 2})
        with self.assertRaises(TypeError):
            mc_py(C())

    def test_normal_string_kwargs_hot_loop(self):
        mc = operator.methodcaller("format", 1, a=2)
        for _ in range(60):
            self.assertEqual(mc("{}-{a}"), "1-2")


class TestOpcodeGetIrWordLengthBounds(unittest.TestCase):
    @unittest.skipUnless(
        hasattr(_opcode, "get_ir_word_length"),
        "_opcode.get_ir_word_length not available",
    )
    def test_oob_handlers_raise_value_error(self):
        num_handlers = _opcode.IR_NUM_HANDLERS
        bad_words = [
            0xFFFF,
            num_handlers,
            num_handlers + 1,
            _opcode.IR_HANDLER_MASK,
            (1 << 64) - 1,
            (0x1234 << 16) | num_handlers,
        ]
        for word in bad_words:
            with self.subTest(word=hex(word)):
                with self.assertRaises(ValueError):
                    _opcode.get_ir_word_length(word)

    @unittest.skipUnless(
        hasattr(_opcode, "get_ir_word_length"),
        "_opcode.get_ir_word_length not available",
    )
    def test_invalid_in_range_handlers_raise_value_error(self):
        contract = _opcode.get_ir_contract()
        for h, row in enumerate(contract):
            if row is None:
                with self.subTest(handler=h):
                    with self.assertRaises(ValueError):
                        _opcode.get_ir_word_length(h)

    @unittest.skipUnless(
        hasattr(_opcode, "get_ir_word_length"),
        "_opcode.get_ir_word_length not available",
    )
    def test_valid_handlers_return_positive_length(self):
        contract = _opcode.get_ir_contract()
        valid_count = 0
        for h, row in enumerate(contract):
            if row is not None:
                valid_count += 1
                length = _opcode.get_ir_word_length(h)
                self.assertIsInstance(length, int)
                self.assertGreaterEqual(length, 1)
        self.assertGreater(valid_count, 0)

    @unittest.skipUnless(
        hasattr(_opcode, "get_ir_word_length"),
        "_opcode.get_ir_word_length not available",
    )
    def test_non_int_arg_raises_type_error(self):
        with self.assertRaises(TypeError):
            _opcode.get_ir_word_length("not an int")


if __name__ == "__main__":
    unittest.main()
