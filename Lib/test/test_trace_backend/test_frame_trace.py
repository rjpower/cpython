import unittest
from test.test_trace_backend._support import *
from test.test_trace_backend._support import _has_c_backtrace



class FrameTraceTests(unittest.TestCase):
    def run_h(self, a_ins, a_home="home", n=10, obj=None, x=1.0):
        ins, snaps, head, jump = loop_trace(a_ins, a_home)
        t = capi.trace_compile(ins, snaps, h.__code__, head)
        result, entered = capi.trace_run(t, h, jump, (n, obj, x))
        self.assertEqual(entered, 1)
        return result, t

    def test_counted_loop(self):
        for n in (1, 2, 10, 1000):
            with self.subTest(n=n):
                result, t = self.run_h([], n=n)
                self.assertEqual(result, (n, None))
                self.assertEqual(sum(capi.trace_code_info(t)["exits"]), 1)

    def test_inline_int_home(self):
        result, _ = self.run_h([I("trace.Const", imm=-7 * S, rep="scaled")])
        self.assertEqual(result, (10, -7))

    def test_constant_homes(self):
        """An exit reads a constant from the trace's constants: a double, a
        pointer-size word and an immediate-size int"""
        cases = [(I("trace.Const", imm=2.5, rep="f64"), 2.5),
                 (I("trace.Const", imm=HARNESS.object_word(True), rep="word",
                    own="uncounted"), True),
                 (I("trace.Const", imm=3 * S, rep="scaled"), 3)]
        for const, want in cases:
            with self.subTest(want=want):
                result, _ = self.run_h([const])
                self.assertEqual(result, (10, want))
                self.assertIs(type(result[1]), type(want))

    def test_exit_after_a_call_reads_a_slot(self):
        """A double that each iteration carries across a call is split: it
        keeps a slot, which the loop's exits read"""
        head, add, jump = words_of(h)
        x_slot = SLOT["x"]
        ins = [
            I("trace.Frame"),                                                  # 0
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["i"],
              own="uncounted"),                                                # 1
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["n"],
              own="uncounted"),                                                # 2
            I("obj.LoadField", 0, field="Frame.slots", imm=x_slot,
              own="uncounted"),                                                # 3
            I("val.BothInlineFloat", 3, 3),                                    # 4
            I("trace.Guard", 4, snap=0),                                       # 5
            I("val.AsDouble", 3),                                              # 6 x
            I("val.BothInlineInt", 1, 2),                                      # 7
            I("trace.Guard", 7, snap=0),                                       # 8
            I("val.IntScaled", 1),                                             # 9
            I("val.IntScaled", 2),                                             # 10
            I("trace.Const", imm=S, rep="scaled"),                             # 11
            I("trace.Const", imm=0.5, rep="f64"),                              # 12
            I("trace.Loop"),                                                   # 13
            I("trace.Phi", 9, 18),                                             # 14 i
            I("trace.Phi", 12, 20),                                            # 15 acc
            I("arith.Lt", 14, 10),                                             # 16
            I("trace.Guard", 16, snap=1),                                      # 17
            I("arith.AddChecked", 14, 11, imm=0, snap=2),                      # 18
            I("arith.FloatPower", 15, 6, imm=0, snap=2),                       # 19
            I("arith.AddDoubles", 19, 15),                                     # 20
            I("trace.PollGuard", snap=3),                                      # 21
        ]
        a = SLOT["a"]
        snaps = [dict(kind="before", word=head, homes=[]),
                 dict(kind="before", word=head, homes=[(SLOT["i"], 14), (a, 15)]),
                 dict(kind="before", word=add, homes=[(SLOT["i"], 14), (a, 15)]),
                 dict(kind="before", word=jump, homes=[(SLOT["i"], 18), (a, 20)])]
        t = capi.trace_compile(ins, snaps, h.__code__, head)
        n, x = 6, 0.75
        result, entered = capi.trace_run(t, h, jump, (n, None, x))
        self.assertEqual(entered, 1)
        self.assertEqual(result[0], n)
        exits = capi.trace_code_info(t)["exits"]
        if exits[2] == sum(exits) == 1:
            # Only the loop's end (exit 2, after the two entry guards') left: every iteration after the first,
            # which ran before the trace was entered, ran in the trace
            acc = 0.5
            for _ in range(n - 1):
                acc = HARNESS.leaves.call(get_program().externs["arith.FloatPower"],
                                          [acc, x])[1][0] + acc
            self.assertEqual(result[1], acc)
        else:
            # A stress mode's exit: before the loop, with no home, or in it
            self.assertIsInstance(result[1], (float, type(None)))

    def test_double_boxed_back(self):
        """A double an inline number gives is not NaN: an exit stores it as
        the inline float word, allocating nothing"""
        x_slot = SLOT["x"]
        result, t = self.run_h([
            I("obj.LoadField", 0, field="Frame.slots", imm=x_slot, own="uncounted"),
            I("val.BothInlineFloat", 3, 3),
            I("trace.Guard", 4, snap=4),
            I("val.AsDouble", 3),
        ], x=1.25)
        # A stress mode may take the guard's exit (exit 0), before the loop
        stored = capi.trace_code_info(t)["exits"][0] == 0
        self.assertEqual(result, (10, 1.25 if stored else None))

    def computed(self, x, y):
        "x + y, made a word before any snapshot stores it"
        return [
            I("trace.Const", imm=x, rep="f64"),
            I("trace.Const", imm=y, rep="f64"),
            I("arith.AddDoubles", 3, 4),
            I("val.FloatWord", 5, imm=0, snap=4, own="uncounted"),
        ]

    def test_computed_double_is_made_a_word(self):
        result, t = self.run_h(self.computed(1.5, 2.25))
        stored = capi.trace_code_info(t)["exits"][0] == 0
        self.assertEqual(result, (10, 3.75 if stored else None))

    def test_computed_nan_leaves_before_the_word(self):
        """inf - inf is NaN, which only a box holds: val.FloatWord's cold
        case leaves before the loop writes the home, so no exit boxes it"""
        result, t = self.run_h(self.computed(math.inf, -math.inf))
        self.assertEqual(result, (10, None))
        self.assertEqual(capi.trace_code_info(t)["exits"][0], 1)

    NAN_SUM = [
        I("trace.Const", imm=math.inf, rep="f64"),
        I("trace.Const", imm=-math.inf, rep="f64"),
        I("arith.AddDoubles", 3, 4),
    ]

    def test_an_exit_at_a_word_restores_a_nan_home(self):
        """A double that may be NaN is checked where it becomes a word: an
        exit restores a NaN home as a distinct NaN float with matching sign"""
        result, t = self.run_h(self.NAN_SUM)
        want = math.inf + -math.inf
        self.assertEqual(result[0], 10)
        self.assertTrue(math.isnan(result[1]))
        self.assertEqual(math.copysign(1.0, result[1]), math.copysign(1.0, want))
        self.assertIsNot(result[1], want)

    def test_any_snapshot_may_store_a_nan_double(self):
        """A snapshot that goes on inside a word (RAISE, CONT) may store a
        double that may be NaN: its restore cannot fail"""
        ins, snaps, _, _ = loop_trace(self.NAN_SUM)
        self.assertIsNone(capi.trace_verify(ins, snaps, False))
        for s in snaps:
            s["kind"] = "raise"
        self.assertIsNone(capi.trace_verify(ins, snaps, False))

    def test_borrowed_object_duplicated(self):
        obj = object()
        before = sys.getrefcount(obj)
        result, _ = self.run_h([
            I("obj.LoadField", 0, field="Frame.slots", imm=SLOT["obj"],
              own="borrowed", keeper=0),
        ], obj=obj)
        self.assertIs(result[1], obj)
        del result
        self.assertEqual(sys.getrefcount(obj), before)

    def test_owned_stored(self):
        result, t = self.run_h([
            I("trace.Const", imm=2**62, rep="i64"),
            I("arith.BoxI64", 3, imm=0, snap=4, own="owned"),
        ])
        # A stress mode may take the call's exit (exit 0), before the int
        # exists
        boxed = capi.trace_code_info(t)["exits"][0] == 0
        self.assertEqual(result, (10, 2**62 if boxed else None))

    def test_compare_in_a_snapshot_is_not_fused_with_its_guard(self):
        """A compare whose Bool a snapshot names is materialized, though the
        guard that follows is its only operand use"""
        for left, right in ((5, 3), (3, 5)):
            with self.subTest(left=left, right=right):
                ins, snaps, head, jump = loop_trace([
                    I("trace.Const", imm=left, rep="i64"),
                    I("trace.Const", imm=right, rep="i64"),
                    I("arith.Lt", 3, 4),
                ])
                lt = 5
                # The guard on the compare follows it at once; its exit
                # (snapshot 0) restores the Bool to its slot
                at = lt + 1
                shifted = []
                for d in ins[at:]:
                    d = dict(d)
                    d["args"] = tuple(a + 1 if a >= at else a for a in d.get("args", ()))
                    shifted.append(d)
                ins[at:] = [I("trace.Guard", lt, snap=0)] + shifted
                for snap in snaps:
                    snap["homes"] = [(slot, v + 1 if v >= at else v)
                                     for slot, v in snap.get("homes", ())]
                t = capi.trace_compile(ins, snaps, h.__code__, head)
                result, entered = capi.trace_run(t, h, jump, (10, None, 1.0))
                self.assertEqual(entered, 1)
                self.assertEqual(result, (10, left < right))

    def test_release_closed(self):
        "An owner the interpreter state does not hold is closed at the exit"
        result, _ = self.run_h([
            I("trace.Const", imm=2**62, rep="i64"),
            I("arith.BoxI64", 3, imm=0, snap=4, own="owned"),
        ], a_home="release")
        self.assertEqual(result, (10, None))

    def test_raise_exit(self):
        """A row that raises leaves through a raise exit: the exception is set
        and the function's handler runs"""
        def g(n, bad):
            i = 0
            try:
                while i < n:
                    i += 1
            except TypeError as e:
                return "caught", i, str(e)
            return i
        for _ in range(3):
            g(3, 5)
        words = [w[0] for w in capi.get_ir(g.__code__, True)]
        head = next(k for k, w in enumerate(words) if w.startswith("TestBranch."))
        jump = next(k for k, w in enumerate(words) if w.startswith("Jump."))
        add = next(k for k, w in enumerate(words) if w.startswith("Binary."))
        slot = {name: k for k, name in enumerate(g.__code__.co_varnames)}
        ins = [
            I("trace.Thread"),                                             # 0
            I("trace.Frame"),                                              # 1
            I("obj.LoadField", 1, field="Frame.slots", imm=slot["bad"],
              own="borrowed", keeper=1),                                   # 2
            I("trace.Const", imm=S * 42, rep="scaled"),                    # 3
            I("obj.CheckExceptType", 0, 2, imm=0, snap=0),              # 4
            I("trace.Return"),
        ]
        snaps = [dict(kind="raise", word=add, homes=[(slot["i"], 3)])]
        # A frame trace ends in a loop or an exit
        ins[-1] = I("trace.Exit", snap=1)
        snaps.append(dict(kind="before", word=head))
        t = capi.trace_compile(ins, snaps, g.__code__, head)
        result, entered = capi.trace_run(t, g, jump, (10, 5))
        self.assertEqual(entered, 1)
        self.assertEqual(result[:2], ("caught", 42))
        self.assertIn("BaseException", result[2])
        self.assertEqual(capi.trace_code_info(t)["exits"], [1, 0])



class ExitMetadataTests(unittest.TestCase):
    """Exit metadata skips KEEP homes and deduplicates identical frames,
    homes and releases slices across exits in a compiled trace."""

    def test_dedup_and_keep_homes_correctness_and_savings(self):
        import tracemalloc

        def target_fn(flag):
            a = 1
            b = 2
            c = 3
            d = 4
            e = 5
            if flag:
                return a + b + c + d + e
            return a + b + c + d + e

        code = target_fn.__code__
        slots = {name: code.co_varnames.index(name)
                 for name in ("flag", "a", "b", "c", "d", "e")}
        ret = word_named(code, "Return.")

        def build_multi_exit(unique_homes):
            ins = [
                I("trace.Frame"),                                       # 0
                I("trace.Const", imm=1, rep="bool"),                    # 1
            ]
            words = []
            for k in range(5):
                ci = len(ins)
                ins.append(I("trace.Const", imm=(10 + k) << SHIFT, rep="scaled"))
                wi = len(ins)
                ins.append(I("val.FromIntScaled", ci, own="uncounted"))
                words.append(wi)
            # Flush a, b, c so subsequent snapshots mark them KEEP
            snaps = [dict(word=ret, homes=[
                (slots["a"], words[0]),
                (slots["b"], words[1]),
                (slots["c"], words[2]),
            ])]
            ins.append(I("trace.Flush", snap=0))
            keep_part = [
                (slots["a"], words[0], 0, "keep"),
                (slots["b"], words[1], 0, "keep"),
                (slots["c"], words[2], 0, "keep"),
            ]
            for i in range(40):
                if unique_homes:
                    ci = len(ins)
                    ins.append(I("trace.Const", imm=(100 + i) << SHIFT, rep="scaled"))
                    homes = keep_part + [(slots["d"], ci), (slots["e"], words[4])]
                else:
                    homes = keep_part + [(slots["d"], words[3]), (slots["e"], words[4])]
                snaps.append(dict(word=ret, homes=homes))
                ins.append(I("trace.Guard", 1, snap=len(snaps) - 1))
            ins.append(I("trace.Exit", snap=1))
            return ins, snaps

        ins_shared, snaps_shared = build_multi_exit(False)
        ins_unique, snaps_unique = build_multi_exit(True)

        # Functional check: execute a multi-exit trace with shared homes + KEEP homes
        # through a real frame exit and verify restored slots match expected values.
        def sum_loop(n, trigger):
            a = 1
            b = 2
            c = 3
            total = 0
            i = 0
            while i < n:
                total += a + b + c
                i += 1
            return total, a, b, c

        sl_code = sum_loop.__code__
        sl_slots = {name: sl_code.co_varnames.index(name)
                    for name in ("n", "trigger", "a", "b", "c", "total", "i")}
        head = word_named(sl_code, "TestBranch.")
        jump = word_named(sl_code, "Jump.")
        w10 = 10 << SHIFT
        w20 = 20 << SHIFT
        w30 = 30 << SHIFT
        run_ins = [
            I("trace.Frame"),                                           # 0
            I("trace.Const", imm=w10, rep="scaled"),                    # 1
            I("val.FromIntScaled", 1, own="uncounted"),                 # 2 a_word=10
            I("trace.Const", imm=w20, rep="scaled"),                    # 3 b=20
            I("trace.Const", imm=w30, rep="scaled"),                    # 4 c=30
            I("obj.LoadField", 0, field="Frame.slots", imm=sl_slots["trigger"],
              own="borrowed", keeper=0),                                # 5 trigger
            I("trace.Flush", snap=0),                                   # 6 commits a=10
            I("val.NotNone", 5),                                        # 7
            I("trace.Guard", 7, snap=1),                                # 8 exits if trigger is None
            I("trace.Exit", snap=2),                                    # 9 exits if trigger is not None
        ]
        shared_homes = [
            (sl_slots["a"], 2, 0, "keep"),
            (sl_slots["b"], 3),
            (sl_slots["c"], 4),
        ]
        run_snaps = [
            dict(word=head, homes=[(sl_slots["a"], 2)]),
            dict(word=head, homes=shared_homes),
            dict(word=head, homes=shared_homes),
        ]
        t_run = capi.trace_compile(run_ins, run_snaps, sl_code, head)
        # Iteration 0 runs in interpreter (total += 1+2+3 = 6); trace enters at backedge
        # and restores a=10 (via Flush KEEP), b=20, c=30 (via shared exit homes),
        # then remaining 2 iterations add 2 * (10+20+30) = 120 -> total = 126.
        for trig in (None, 1):
            res, entered = capi.trace_run(t_run, sum_loop, jump, (3, trig))
            self.assertEqual(entered, 1)
            self.assertEqual(res, (126, 10, 20, 30))
        self.assertEqual(capi.trace_code_info(t_run)["exits"], [1, 1])

        # Memory savings check: shared-homes 40-exit trace allocates significantly
        # fewer heap bytes than the unique-homes 40-exit trace.
        _ = capi.trace_compile(ins_shared, snaps_shared, code, 0)
        _ = capi.trace_compile(ins_unique, snaps_unique, code, 0)
        kept = [None, None]
        tracemalloc.start()
        try:
            b0, _ = tracemalloc.get_traced_memory()
            t_shared = capi.trace_compile(ins_shared, snaps_shared, code, 0)
            a0, _ = tracemalloc.get_traced_memory()
            kept[0] = t_shared

            b1, _ = tracemalloc.get_traced_memory()
            t_unique = capi.trace_compile(ins_unique, snaps_unique, code, 0)
            a1, _ = tracemalloc.get_traced_memory()
            kept[1] = t_unique
        finally:
            tracemalloc.stop()
        shared_bytes = a0 - b0
        unique_bytes = a1 - b1
        # 40 exits * 2 dirty homes (20 bytes each) saved by home deduplication
        # alone is >= 700 bytes, plus frame deduplication and KEEP filtering.
        self.assertLess(shared_bytes + 500, unique_bytes,
                        f"shared={shared_bytes}, unique={unique_bytes}")


if __name__ == "__main__":
    unittest.main()
