import gc
import sys
import unittest
from test.support import import_helper

E = sys.monitoring.events
TOOL_ID = 3


class _MonitorHelper:
    def __init__(self, target_code_or_name, *, track_call=None):
        self.target = target_code_or_name
        self.track_call = track_call
        self.events = []

    def _matches(self, code):
        if isinstance(self.target, str):
            return code.co_name == self.target
        return code is self.target

    def __enter__(self):
        sys.monitoring.use_tool_id(TOOL_ID, "iter50a")
        sys.monitoring.register_callback(TOOL_ID, E.LINE, self._on_line)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_LEFT, self._on_bl)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_RIGHT, self._on_br)
        if self.track_call is not None:
            sys.monitoring.register_callback(TOOL_ID, E.CALL, self._on_call)
        return self

    def __exit__(self, *exc):
        sys.monitoring.set_events(TOOL_ID, 0)
        sys.monitoring.register_callback(TOOL_ID, E.LINE, None)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_LEFT, None)
        sys.monitoring.register_callback(TOOL_ID, E.BRANCH_RIGHT, None)
        if self.track_call is not None:
            sys.monitoring.register_callback(TOOL_ID, E.CALL, None)
        sys.monitoring.free_tool_id(TOOL_ID)

    def _on_line(self, code, line):
        if self._matches(code):
            self.events.append(("L", line - code.co_firstlineno))

    def _on_bl(self, code, offset, dest):
        if self._matches(code):
            self.events.append("BL")

    def _on_br(self, code, offset, dest):
        if self._matches(code):
            self.events.append("BR")

    def _on_call(self, code, offset, callable_obj, arg0):
        if self._matches(code) and callable_obj is self.track_call:
            self.events.append("CALL")


class Iter50AR9P0FixesTests(unittest.TestCase):
    def test_dead_folded_osr_site_does_not_overwrite_entry_prologue(self):
        def f(n):
            acc = 0
            for i in range(n):
                if i is None:
                    acc = -999
            return acc

        for _ in range(5000):
            self.assertEqual(f(10), 0)

    def test_dead_folded_osr_site_multiple_dead_arms(self):
        def f(n):
            acc = 0
            for i in range(n):
                if i is None:
                    acc -= 10
                elif i is False:
                    acc -= 20
                else:
                    acc += i
            return acc

        for _ in range(3000):
            self.assertEqual(f(12), 66)

    def test_method_jit_verifier_survives_oom_without_abort(self):
        _testcapi = import_helper.import_module("_testcapi")
        src = (
            "def f(n):\n"
            "    acc = 0\n"
            "    for i in range(n):\n"
            "        t = (i, i + 1); l = [i, 2]\n"
            "        acc += t[1] + l[1]\n"
            "    return acc\n"
        )
        for k in range(0, 1500, 37):
            ns = {}
            exec(src, ns)
            f = ns["f"]
            f(50)
            try:
                _testcapi.set_nomemory(k, k + 400)
                for _ in range(5):
                    f(400)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

    def test_rop_suspend_drains_overwritten_return_slot_and_observes(self):
        ev = []

        class T:
            def __init__(self, k):
                self.k = k

            def __del__(self):
                ev.append(("DEL", self.k))
                if self.k == 2:
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                    ev.append("ARM")

        def gen(n):
            for j in range(n):
                yield T(j)

        def f(n):
            s = 0
            for x in gen(n):
                ev.append(("B", x.k))
                s += x.k
            return s

        with _MonitorHelper(f.__code__) as mon:
            mon.events = ev
            # Warm both f and gen before running the monitored pass.
            class WarmT:
                def __init__(self, k):
                    self.k = k

            def warm_gen(n):
                for j in range(n):
                    yield WarmT(j)

            def warm_f(n):
                s = 0
                for x in warm_gen(n):
                    s += x.k
                return s

            for _ in range(200):
                warm_f(5)

            self.assertEqual(f(5), 10)

        self.assertEqual(
            ev,
            [
                ("B", 0), ("DEL", 0),
                ("B", 1), ("DEL", 1),
                ("B", 2), ("DEL", 2), "ARM",
                ("L", 3), ("B", 3), ("L", 4), ("L", 2),
                ("DEL", 3),
                ("L", 3), ("B", 4), ("L", 4), ("L", 2),
                ("L", 5), ("DEL", 4),
            ],
        )

    def test_rop_suspend_compiled_generator_drains_synchronously(self):
        ev = []

        class T:
            def __init__(self, k, arm=False):
                self.k = k
                self.arm = arm

            def __del__(self):
                if self.arm:
                    ev.append(("DEL", self.k))
                    if self.k == 2:
                        sys.monitoring.set_events(TOOL_ID, E.LINE)
                        ev.append("ARM")

        def gen(n, arm):
            for j in range(n):
                yield T(j, arm)

        def f(n, arm):
            s = 0
            for x in gen(n, arm):
                if arm:
                    ev.append(("B", x.k))
                s += x.k
            return s

        # Warm up both f and gen so both are compiled in JIT=on mode.
        for _ in range(1500):
            f(5, False)

        with _MonitorHelper(f.__code__) as mon:
            mon.events = ev
            self.assertEqual(f(5, True), 10)

        # DEL(2) + ARM must happen BEFORE ('B', 3) and observe line 3.
        idx_del2 = ev.index(("DEL", 2))
        idx_arm = ev.index("ARM")
        idx_b3 = ev.index(("B", 3))
        self.assertLess(idx_del2, idx_arm)
        self.assertLess(idx_arm, idx_b3)
        self.assertIn(("L", 3), ev[idx_arm:idx_b3])

    def test_cold_jump_warm_gc_poll_switches_to_observing(self):
        in_f = [False]

        def f():
            in_f[0] = True
            s = 0
            for i in range(60):
                a = [i]
                a.append(a)
                s += i
            return s

        with _MonitorHelper(f.__code__) as mon:
            def on_gc(phase, info):
                if phase == "start" and in_f[0]:
                    in_f[0] = False
                    sys.monitoring.set_events(TOOL_ID, E.LINE)
                    mon.events.append("ARM")

            old_thresh = gc.get_threshold()
            gc.set_threshold(10, 10, 10)
            gc.callbacks.append(on_gc)
            try:
                self.assertEqual(f(), 1770)
            finally:
                gc.callbacks.remove(on_gc)
                gc.set_threshold(*old_thresh)

        self.assertEqual(
            mon.events[:6],
            ["ARM", ("L", 3), ("L", 4), ("L", 5), ("L", 6), ("L", 3)],
        )

    def test_tpl_compaction_and_ebb_branch_observer_fence(self):
        def f(a, n, esc, saved):
            acc = 0
            for i in range(n):
                p = (i, i + 1)
                x = a[i]
                a[i] = None
                x = None
                if esc and i == 1:
                    saved.append(p)
                    return p
                acc += p[0] + p[1]
            return acc

        with _MonitorHelper(f.__code__) as mon:
            class T:
                def __init__(self, k):
                    self.k = k

                def __del__(self):
                    if self.k == 5:
                        sys.monitoring.set_events(TOOL_ID, E.LINE | E.BRANCH_RIGHT)
                        mon.events.append("ARM")

            w = [T(-1)] * 8
            f(w[:], 8, True, [])
            for _ in range(1500):
                f(w[:], 8, False, [])
            self.assertEqual(f([T(j) for j in range(8)], 8, False, []), 64)

        self.assertEqual(
            mon.events[:5],
            ["ARM", ("L", 7), "BR", ("L", 10), ("L", 2)],
        )

    def test_tpl_compaction_and_cases_call_observer_fence(self):
        def helper(v):
            return v + 1

        def f(a, n, esc, saved):
            acc = 0
            for i in range(n):
                p = (i, i + 1)
                x = a[i]
                a[i] = None
                x = None
                acc += helper(i)
                if esc and i == 1:
                    saved.append(p)
                    return p
                acc += p[0]
            return acc

        with _MonitorHelper(f.__code__, track_call=helper) as mon:
            class T:
                def __init__(self, k):
                    self.k = k

                def __del__(self):
                    if self.k == 5:
                        sys.monitoring.set_events(TOOL_ID, E.LINE | E.CALL)
                        mon.events.append("ARM")

            w = [T(-1)] * 8
            f(w[:], 8, True, [])
            for _ in range(1500):
                f(w[:], 8, False, [])
            self.assertEqual(f([T(j) for j in range(8)], 8, False, []), 64)

        self.assertEqual(
            mon.events[:5],
            ["ARM", ("L", 7), "CALL", ("L", 8), ("L", 11)],
        )

    def test_licm_memoryview_cache_compaction_and_jump_warm_fence(self):
        view = memoryview(bytearray(range(32))).cast("B", (2, 16))
        try:
            def f(a, v, n, esc, saved):
                acc = 0
                for i in range(n):
                    p = (i, i + 1)
                    s = v[0, i & 7] + v[1, i & 7]
                    if esc:
                        saved.append(p)
                    x = a[i]
                    a[i] = None
                    x = None
                    acc += p[0] + p[1] + s
                return acc

            with _MonitorHelper(f.__code__) as mon:
                class T:
                    def __init__(self, k):
                        self.k = k

                    def __del__(self):
                        if self.k == 5:
                            sys.monitoring.set_events(TOOL_ID, E.LINE)
                            mon.events.append("ARM")

                w = [T(-1)] * 8
                for _ in range(1500):
                    f(w[:], view, 8, False, [])
                res = f([T(j) for j in range(8)], view, 8, False, [])
                self.assertEqual(res, 248)

            self.assertEqual(
                mon.events[:5],
                ["ARM", ("L", 10), ("L", 2), ("L", 3), ("L", 4)],
            )
        finally:
            view.release()

    def test_eflags_preserved_across_deferred_close_before_branch(self):
        # Exercises predicate comparison feeding a branch after a deferred close
        # so EFLAGS/NZCV cannot be clobbered by a pre-branch observer fence.
        def f(a, n, threshold, esc, saved):
            hits = 0
            for i in range(n):
                p = (i, i + 1)
                x = a[i]
                a[i] = None
                x = None
                if i >= threshold:
                    hits += p[0]
                if esc and i == 1:
                    saved.append(p)
                    return p
            return hits

        class T:
            def __init__(self, k):
                self.k = k

            def __del__(self):
                pass

        w = [T(-1)] * 10
        f(w[:], 10, 5, True, [])
        for _ in range(1500):
            self.assertEqual(f(w[:], 10, 5, False, []), 35)
        self.assertEqual(f([T(j) for j in range(10)], 10, 5, False, []), 35)

    def test_rop_cgen_enforces_outline_safe_exits(self):
        import os
        tools_dir = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "..", "..", "Tools", "cases_generator")
        )
        if not os.path.isdir(tools_dir):
            self.skipTest("Tools/cases_generator not present in test tree")
        old_path = sys.path[:]
        sys.path.insert(0, tools_dir)
        try:
            import rop_cgen
        finally:
            sys.path[:] = old_path

        self.assertEqual(
            rop_cgen.rejoin("    ROP_JIT_WARM(next_instr);"),
            "    ROP_OUTLINE_JIT_WARM(next_instr);",
        )
        self.assertEqual(
            rop_cgen.rejoin("    IR_BRANCH(target);"),
            "    IR_OUTLINE_BRANCH(target);",
        )
        self.assertEqual(
            rop_cgen.rejoin("    DISPATCH();"),
            "    IR_OUTLINE_DISPATCH();",
        )
        rop_cgen.verify_outlined_region_exits(
            "Good_Region",
            ["IR_OUTLINE_DISPATCH();", "IR_OUTLINE_BRANCH(t);", "ROP_OUTLINE_JIT_WARM(t);"],
        )
        for bad in (
            "DISPATCH();",
            "DISPATCH_NO_REJOIN();",
            "IR_BRANCH(t);",
            "ROP_JIT_WARM(t);",
            "IR_JIT_WARM_AT(this_instr, t);",
            "IR_JIT_EVENT();",
            "IR_JIT_EVENT_AT(t);",
        ):
            with self.assertRaises(AssertionError):
                rop_cgen.verify_outlined_region_exits("Bad_Region", [bad])


if __name__ == "__main__":
    unittest.main()
