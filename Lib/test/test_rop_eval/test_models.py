import ctypes
import itertools
import random
import unittest

from test.test_rop_eval._support import (
    CX,
    HARNESS,
    INT51,
    K,
    PROGRAM,
    capi,
    make_words,
    refcount,
    rop_differential,
    rop_eval,
    rop_eval_table,
    same_value,
    value_pool,
)


class ModelTests(unittest.TestCase):
    def test_models_name_externs(self):
        self.assertEqual(rop_eval.check_models(PROGRAM), [])

    def test_every_unmodelled_extern_has_a_wrapper_or_a_reason(self):
        """An extern without a model is called in the build, through the
        generated table, unless the table lists why it has no wrapper."""
        _, _, skipped = rop_eval_table.wrapper_rows(PROGRAM)
        reasons = {name for name, _ in skipped}
        missing = [
            n
            for n in rop_eval.unmodelled_externs(PROGRAM)
            if n not in HARNESS.leaves.names and n not in reasons
        ]
        self.assertEqual(missing, [])

    def test_the_build_names_every_member(self):
        build = HARNESS.build
        for path, ctype, member in rop_eval_table.layout_members(PROGRAM):
            with self.subTest(member=path):
                self.assertIn(path, build.offsets)
                self.assertGreater(build.sizes[path], 0)

    def words(self):
        self.keep = []
        return make_words(self.keep)

    def pool(self, t, words):
        return value_pool(t, words)

    @staticmethod
    def same(a, b):
        return same_value(a, b)

    def test_models_agree_with_the_build(self):
        words = self.words()
        for name, model in sorted(rop_eval.MODELS.items()):
            x = PROGRAM.externs[name]
            checked = 0
            for args in itertools.product(*(self.pool(p.type, words) for p in x.params)):
                if not rop_eval.requires_hold(CX, x, list(args)):
                    continue
                want = model(CX, *args)
                got = HARNESS.leaves.call(x, list(args))
                if not isinstance(x.result, rop_eval.Cases):
                    got = got[1][0]
                with self.subTest(row=name, args=args):
                    self.assertTrue(self.same(want, got), f"model {want!r}, C {got!r}")
                checked += 1
            self.assertGreater(checked, 0, name)

    def test_sufficient_facts_make_the_row_true(self):
        "A row's sufficient(...) sets: wherever one holds of the words, its C gives true"
        words = self.words()
        rows = [x for x in PROGRAM.externs.values() if x.sufficient]
        self.assertIn("val.FloatOperands", [x.name for x in rows])
        for x in rows:
            names = [p.name for p in x.params]
            for facts in x.sufficient:
                checked = 0
                for args in itertools.product(*(self.pool(p.type, words) for p in x.params)):
                    if not all(
                        rop_eval.holds(CX, f.fact, args[names.index(f.subjects[0])], f.type_arg)
                        for f in facts
                    ):
                        continue
                    with self.subTest(row=x.name, args=args):
                        self.assertTrue(HARNESS.leaves.call(x, list(args))[1][0])
                    checked += 1
                self.assertGreater(checked, 0, x.name)

    def test_add_checked_at_the_int51_boundaries(self):
        "The scaled sum, and on overflow the exact sum, at every edge of the range"
        x = PROGRAM.externs["arith.AddChecked"]
        shift = K("Py_INT_SHIFT")
        edges = sorted(
            {
                v
                for base in (-INT51, INT51 - 1, 0, 1, -1, INT51 // 2, -INT51 // 2)
                for v in (base - 1, base, base + 1)
                if -INT51 <= v < INT51
            }
        )
        self.assertGreater(len(edges), 10)
        for a in edges:
            for b in edges:
                with self.subTest(a=a, b=b):
                    args = [a << shift, b << shift]
                    want = rop_eval.MODELS["arith.AddChecked"](CX, *args)
                    self.assertEqual(want, HARNESS.leaves.call(x, args))
                    fits = -INT51 <= a + b < INT51
                    self.assertEqual(want[0], "fits" if fits else "overflow")
                    self.assertEqual(want[1], ((a + b) << shift,) if fits else (a + b,))


class OwnershipTests(unittest.TestCase):
    "own.Dup and own.Close change the real reference count"

    def test_dup_and_close(self):
        obj = [1, 2, 3]
        w = HARNESS.object_word(obj)
        before = refcount(obj)
        rop_eval.dup(CX, w)
        self.assertEqual(refcount(obj), before + 1)
        rop_eval.close(CX, w, rop_differential.dealloc)
        self.assertEqual(refcount(obj), before)

    def test_close_of_the_last_count_calls_the_deallocator(self):
        "A count of one goes to zero: the evaluator hands the object to the deallocator"
        freed = []
        obj = object()
        w = HARNESS.object_word(obj)
        # An overlay keeps the count the evaluator writes out of the real object
        cx = rop_eval.Context(HARNESS.build, rop_eval.Overlay(rop_eval.RealMemory()))
        count_at = id(obj) + cx.off("Object.refcnt")
        ref_t = rop_eval._refcnt_type(cx)
        cx.store(count_at, ref_t, 2)
        rop_eval.close(cx, w, freed.append)
        self.assertEqual(freed, [])
        rop_eval.close(cx, w, freed.append)
        self.assertEqual(freed, [id(obj)])
        self.assertEqual(cx.load(count_at, ref_t), 0)

    def test_immortal_words_and_inline_values_own_nothing(self):
        for w in (
            0,
            HARNESS.int_word(5),
            HARNESS.float_word(2.5),
            HARNESS.object_word(None),
            HARNESS.object_word(True),
        ):
            with self.subTest(word=w):
                self.assertFalse(rop_eval.owns_count(CX, w))
                self.assertEqual(rop_eval.dup(CX, w), w)


class StateTests(unittest.TestCase):
    "The evaluator runs on the build's own frame, thread and word (rop_open)"

    # The pushed frame lives on the thread's data stack above the caller's frame,
    # so each test opens and closes it in its own body: a helper that returned
    # would free it.

    def test_the_frame_is_the_templates(self):
        # The code's executing copy is swapped while the frame is open: read its attributes first
        code = HARNESS.template.__code__
        code_id = id(code)
        token, frame, base, site, entry, thread = capi.rop_open(
            HARNESS.template, [0, 0], [], [], rop_differential.FB_FIELD
        )
        try:
            self.assertEqual(CX.load(frame + CX.off("Frame.executable"), "u64"), code_id)
            self.assertEqual(frame + CX.off("Frame.slots"), base)
            self.assertNotEqual(thread, 0)
            self.assertNotEqual(site, 0)
        finally:
            capi.rop_close(token)

    def test_the_homes_are_the_frames(self):
        word = HARNESS.int_word(7)
        token, frame, base, *_ = capi.rop_open(
            HARNESS.template, [0, 0], [(3, word)], [], rop_differential.FB_FIELD
        )
        try:
            homes = (ctypes.c_uint64 * HARNESS.nslots).from_address(base)
            self.assertEqual(homes[3], word)
            self.assertEqual(homes[4], 0)
            homes[3] = 0
        finally:
            capi.rop_close(token)

    def test_the_feedback_entry_has_the_bytes(self):
        data = bytearray(HARNESS.header)
        data[-1] = 0x5A
        token, *_, entry, _ = capi.rop_open(
            HARNESS.template,
            [0, 0],
            [],
            [(rop_differential.FB_FIELD, bytes(data))],
            rop_differential.FB_FIELD,
        )
        try:
            self.assertEqual(ctypes.string_at(entry, len(data)), bytes(data))
        finally:
            capi.rop_close(token)

    def test_span_structs_match_the_build(self):
        for name, ctype in (("RopSpan", rop_eval.RopSpan), ("RopSrcs", rop_eval.RopSrcs)):
            with self.subTest(struct=name):
                self.assertEqual(HARNESS.build.sizes[name], ctypes.sizeof(ctype))

    def test_the_template_holds_names_and_constants(self):
        code = HARNESS.template.__code__
        self.assertGreaterEqual(len(code.co_names), 6)
        self.assertGreaterEqual(len(code.co_consts), 3)

    def test_entries_are_laid_out_from_the_table(self):
        "A family with feedback fields gets an entry of its layout's size, with a quiet counter"
        rng = random.Random(1)
        data = rop_differential.entry_bytes(HARNESS, "GetAttr", rng)
        self.assertEqual(len(data), HARNESS.build.sizes["AttrEntry"])
        at = CX.off("FbHeader.counter")
        self.assertEqual(
            int.from_bytes(data[at : at + 2], "little"), K("UNREACHABLE_BACKOFF")
        )
        self.assertIsNone(rop_differential.entry_bytes(HARNESS, "Return", rng))


if __name__ == "__main__":
    unittest.main()
