import unittest
from test.test_trace_backend._support import *
from test.test_trace_backend._support import _has_c_backtrace



class GeneratorTests(unittest.TestCase):
    def test_machine_rows_are_declared_consistently(self):
        self.assertEqual(rop_machine.check(get_program()), ())

    def test_kernel_ops_are_test_only(self):
        for name in ("trace.Arg", "trace.Result", "trace.Return"):
            with self.subTest(op=name):
                self.assertEqual(capi.trace_op(name)[1], 1)
        self.assertEqual(capi.trace_op("core.Guard")[1], 0)

    def test_table_matches_the_generator(self):
        entries, _, _ = rop_jit_ops.table(get_program())
        for e in entries:
            with self.subTest(op=e.name):
                info = capi.trace_op(e.name)
                self.assertIsNotNone(info)
                self.assertEqual(info[0], e.lowering.name.lower())



class VerifierTests(unittest.TestCase):
    def refuse(self, ins, snaps=(), kernel=True):
        msg = capi.trace_verify(ins, list(snaps), kernel)
        self.assertIsNotNone(msg)
        return msg

    def test_accepts_a_loop(self):
        self.assertIsNone(capi.trace_verify(INT_LOOP, [dict(word=0)], True))

    def test_refuses_a_call_that_runs_python_or_polls(self):
        """A row that runs Python or polls is called out of line only after a
        trace.Flush: the dirty homes would be read"""
        refused = 0
        for name, x in sorted(get_program().externs.items()):
            info = capi.trace_op(name)
            if info is None or info[0] != "call" or not info[4] & (32 | 64):
                continue
            nargs = len(info[2])
            args = [I("core.Const", imm=1 if r == "word" else 0,
                      rep=r if r != "any" else "i64")
                    for r in info[2]]
            ins = args + [I(name,
                            *range(nargs), snap=0),
                          I("trace.Return")]
            with self.subTest(row=name):
                msg = self.refuse(ins, [dict(word=0)])
                self.assertIn("reads the frame with no trace.Flush before it", msg)
            refused += 1
        self.assertGreater(refused, 10)

    @VERIFIES_IN_COMPILE
    def test_refuses_kernel_ops_in_a_frame_trace(self):
        ins = [I("trace.Arg", imm=0, rep="i64"), I("trace.Return")]
        self.assertIsNone(capi.trace_verify(ins, [], True))
        self.assertIn("test-only", self.refuse(ins, kernel=False))
        def f():
            pass
        with self.assertRaisesRegex(ValueError, "test-only"):
            capi.trace_compile(ins, [], f.__code__, 0)

    def test_refuses_frame_ops_in_a_kernel(self):
        for op in ("core.Frame", "core.Thread"):
            with self.subTest(op=op):
                self.assertIn("needs a frame", self.refuse([I(op), I("trace.Return")]))

    @VERIFIES_IN_COMPILE
    def test_refuses_a_home_of_a_frame_the_snapshot_lacks(self):
        def f():
            a = 1
        ins = [I("core.Frame"), I("core.Const", imm=S, rep="scaled"),
               I("trace.Exit", snap=0)]
        snaps = [dict(word=0, homes=[(0, 1, 1)])]
        with self.assertRaisesRegex(ValueError, "names no frame of its snapshot"):
            capi.trace_compile(ins, snaps, f.__code__, 0)
        snaps = [dict(word=0, homes=[(0, 1)])]
        capi.trace_compile(ins, snaps, f.__code__, 0)

    @VERIFIES_IN_COMPILE
    def test_refuses_a_frame_trace_snapshot_without_its_root(self):
        def f():
            pass
        ins = [I("trace.Exit", snap=0)]
        with self.assertRaisesRegex(ValueError, "a snapshot of 0 frames"):
            capi.trace_compile(ins, [dict(word=0)], f.__code__, 0)

    def test_refuses_a_close_of_a_borrow(self):
        ins = [I("trace.Arg", imm=0, rep="word", own="owned"),
               I("trace.Arg", imm=1, rep="word", own="borrowed", keeper=0),
               I("own.Close", 1, snap=0),
               I("trace.Return")]
        self.assertIn("borrow", self.refuse(ins, [dict(word=0)]))

    def test_refuses_a_guard_without_a_snapshot(self):
        ins = [I("core.Const", imm=1, rep="bool"), I("core.Guard", 0),
               I("trace.Return")]
        self.refuse(ins)

    def test_refuses_an_operand_defined_later(self):
        ins = [I("arith.Add", 1, 1), I("core.Const", imm=1), I("trace.Return")]
        self.refuse(ins)

    def test_refuses_an_out_of_bounds_keeper(self):
        for bad_keeper in (0, 1, 65523):
            ins = [
                I("trace.Arg", imm=0, rep="word", own="borrowed", keeper=bad_keeper),
                I("trace.Return"),
            ]
            with self.subTest(keeper=bad_keeper):
                msg = self.refuse(ins)
                self.assertIn("keeper", msg)

    def test_too_many_instructions(self):
        "A value is 16 bits: a trace of more than 65,535 instructions fails"
        ins = [I("core.Const", imm=0)] * 65_536 + [I("trace.Return")]
        with self.assertRaises(ValueError):
            capi.trace_compile(ins, [])



class InlinedVerifierTests(unittest.TestCase):
    """The verifier's and pass 7's checks of frame stacks
    (Python/trace_verify.c)"""

    def stack(self):
        "A depth-1 trace ending in an exit at the callee's return"
        g = Leaf(1)
        warm(outer, g, 3)
        fs = FrameStack(outer.__code__)
        fs.push("g", 7, Leaf.__getitem__)
        self.y = fs.add("core.Const", imm=100 << SHIFT, rep="scaled")
        self.ret = word_named(Leaf.__getitem__.__code__, "Return.")
        return fs

    def exit(self, fs, homes=(), frames=None, **kw):
        k = fs.snap("before", self.ret, homes, **kw)
        if frames is not None:
            fs.snaps[k]["frames"] = frames
        fs.add("trace.Exit", snap=k)
        return fs.verify()

    def test_accepts_a_frame_stack(self):
        fs = self.stack()
        self.assertIsNone(self.exit(fs, [(fs.slot(1, "y"), self.y, 1)]))

    def test_refuses_a_home_of_a_frame_not_in_its_snapshot(self):
        fs = self.stack()
        self.assertIn("names no frame of its snapshot",
                      self.exit(fs, [(fs.slot(1, "y"), self.y, 2)]))

    def test_refuses_a_home_past_its_frames_slots(self):
        fs = self.stack()
        nslots = 64
        self.assertIn("is past its frame's slots",
                      self.exit(fs, [(nslots + 1000, self.y, 1)]))

    def test_refuses_a_home_listed_twice(self):
        fs = self.stack()
        slot = fs.slot(1, "y")
        self.assertIn("is listed twice", self.exit(fs, [(slot, self.y, 1), (slot, self.y, 1)]))
        # The same slot of two frames is two homes
        fs = self.stack()
        self.assertIsNone(self.exit(fs, [(slot, self.y, 1), (slot, self.y, 0)]))

    def test_refuses_a_wrong_restore_action(self):
        for action in ("store", "dup", "bool", "double", "index", "keep"):
            with self.subTest(restore=action):
                fs = self.stack()
                msg = self.exit(fs, [(fs.slot(1, "y"), self.y, 1, action)])
                self.assertIsNotNone(msg)
                if action != "keep":
                    self.assertIn("is not restored as its value", msg)
                else:
                    self.assertIn("committed home", msg)

    def test_refuses_a_frame_value_defined_after_its_snapshot(self):
        fs = self.stack()
        frames = [(1, 0, word_named(outer.__code__, "GetItem.")),
                  (len(fs.ins) + 1, 1, self.ret)]
        self.assertIn("frame 1 of its snapshot is not a pushed frame defined before it",
                      self.exit(fs, frames=frames))

    def test_refuses_a_callee_frame_that_no_push_made(self):
        fs = self.stack()
        frames = [(1, 0, word_named(outer.__code__, "GetItem.")), (1, 1, self.ret)]
        self.assertIn("is not a pushed frame", self.exit(fs, frames=frames))
        fs = self.stack()
        frames = [(fs.frame, 0, 0), (fs.frame, 1, self.ret)]
        self.assertIn("frame 0 of its snapshot is not the trace's frame",
                      self.exit(fs, frames=frames))

    def test_refuses_a_caller_that_waits_elsewhere_than_a_call_word(self):
        fs = self.stack()
        head = word_named(outer.__code__, "TestBranch.")
        frames = [(1, 0, head), (fs.frame, 1, self.ret)]
        self.assertIn("not a call word", self.exit(fs, frames=frames))

    def test_committed_home_of_a_callee(self):
        """A committed (KEEP) home of a callee is what the last flush or a
        store of that frame slot put there"""
        fs = self.stack()
        slot = fs.slot(1, "y")
        fs.add("frame.WriteSlot", fs.frame, self.y, field="Frame.slots", imm=slot)
        self.assertIsNone(self.exit(fs, [(slot, self.y, 1, "keep")]))
        fs = self.stack()
        self.assertIn("committed home", self.exit(fs, [(slot, self.y, 1, "keep")]))
        # A store into another frame's slot of the same index commits nothing
        fs = self.stack()
        fs.add("frame.WriteSlot", 1, self.y, field="Frame.slots", imm=slot)
        self.assertIn("committed home", self.exit(fs, [(slot, self.y, 1, "keep")]))

    def test_refuses_an_uncovered_owner_at_depth_1(self):
        "An owner held at a callee's exit is a home or a release"
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.assertIn(f"loses the owner %{owned}", self.exit(fs))
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.assertIsNone(self.exit(fs, [(fs.slot(1, "y"), owned, 1)]))
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.assertIsNone(self.exit(fs, releases=[owned]))

    def test_a_callee_slots_owner_stays_in_its_home(self):
        """An owned load of a callee's slot is that home's count while no
        snapshot writes the home (pass 7 by frame value and slot)"""
        fs = self.stack()
        fs.load(1, "self", own="owned")
        self.assertIsNone(self.exit(fs))
        fs = self.stack()
        taken = fs.load(1, "self", own="owned")
        self.assertIn(f"loses the owner %{taken}",
                      self.exit(fs, [(fs.slot(1, "self"), self.y, 1)]))

    def retired(self, flush_homes=None):
        """A depth-1 trace whose callee holds an owner (a dup of self) in
        its y and is retired after a flush of flush_homes (by default, that
        home)"""
        fs = self.stack()
        self.owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        self.callee = fs.frame
        home = (fs.slot(1, "y"), self.owned, 1)
        self.retire = retire_callee(fs, [home] if flush_homes is None else flush_homes)
        self.call = word_named(outer.__code__, "GetItem.")
        return fs

    def caller_exit(self, fs):
        fs.add("trace.Exit", snap=fs.snap("before", self.call))
        return fs.verify()

    def test_accepts_a_retired_callee(self):
        self.assertIsNone(self.caller_exit(self.retired()))

    def test_refuses_a_dirty_owner_home_at_retirement(self):
        """An owner the last snapshot of the callee lists as a dirty home,
        which no flush stored, would leak at the retirement"""
        fs = self.stack()
        owned = fs.add("own.Dup", fs.load(1, "self"), own="owned")
        callee = fs.frame
        y = fs.slot(1, "y")
        ret = word_named(Leaf.__getitem__.__code__, "Return.")
        fs.add("core.Guard", fs.add("core.Const", imm=1, rep="bool"),
               snap=fs.snap("before", ret, [(y, owned, 1)]))
        fs.levels[-1][2] = ret
        fs.add("thread.Write", fs.thread, 1, field="Thread.current_frame")
        retire = retire_fixed(fs, callee, Leaf.__getitem__.__code__)
        fs.levels.pop()
        self.assertIn(f"%{retire}: own.RetireFixed retires %{callee} with the dirty "
                      f"owner home f1.s{y} %{owned}", fs.verify() or "")

    def test_refuses_a_retired_frame_named_after(self):
        "No snapshot frame or operand names the frame after its retirement"
        fs = self.retired()
        fs.levels.append([self.callee, 1, None])
        self.assertIn(f"frame 1 of its snapshot is %{self.callee}, which %{self.retire} "
                      "retired", self.exit(fs) or "")
        fs = self.retired()
        fs.add("frame.LoadHdr", self.callee, field="Frame.instr_ptr")
        self.assertIn(f"is the frame %{self.callee}, which %{self.retire} retired",
                      self.caller_exit(fs) or "")

    def test_refuses_a_use_of_a_home_the_retirement_closed(self):
        fs = self.retired()
        fs.add("own.Dup", self.owned, own="owned")
        self.assertIn(f"uses %{self.owned}, which the retirement at %{self.retire} closed",
                      self.caller_exit(fs) or "")
        fs = self.retired()
        fs.add("own.Close", self.owned, snap=fs.snap("before", self.call))
        self.assertIn(f"uses %{self.owned}, which the retirement at %{self.retire} closed",
                      self.caller_exit(fs) or "")


if __name__ == "__main__":
    unittest.main()
