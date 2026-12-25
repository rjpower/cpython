"""Regression tests for Iter 77 core runtime fixes."""

import _frozen_importlib
import gc
import sys
import types
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")
_testinternalcapi = import_helper.import_module("_testinternalcapi")


class Iter77RuntimeRegressionsTest(unittest.TestCase):
    def test_monitoring_legacy_branch_disable_null_left_tools(self):
        M = sys.monitoring
        E = M.events
        tool = 2

        def f(x):
            if x:
                return 1
            return 2

        calls = []

        def cb(code, src, dst):
            calls.append((src, dst))
            return M.DISABLE

        M.use_tool_id(tool, "iter77_r26_04")
        try:
            M.register_callback(tool, E.BRANCH, cb)
            M.set_local_events(tool, f.__code__, E.BRANCH_RIGHT)
            self.assertEqual(f(False), 2)
            self.assertEqual(f(False), 2)
            self.assertEqual(len(calls), 1)
        finally:
            M.set_local_events(tool, f.__code__, 0)
            M.register_callback(tool, E.BRANCH, None)
            M.free_tool_id(tool)

    def test_monitoring_oom_preserves_instruction_events(self):
        M = sys.monitoring
        E = M.events
        tool = 2
        src = (
            "def victim(cb):\n"
            "    cb()\n"
            "    a = 1\n"
            "    b = a + 1\n"
            "    return b\n"
        )

        def noop():
            pass

        def run(k):
            ns = {}
            exec(src, ns)
            victim = ns["victim"]
            code = victim.__code__
            hits = [0]
            oom = [False]
            set_events, event = M.set_events, E.INSTRUCTION
            set_nomem, clear = _testcapi.set_nomemory, _testcapi.remove_mem_hooks

            def on_instr(c, off):
                if c is code:
                    hits[0] += 1

            def arm():
                if k is not None:
                    set_nomem(k, k + 1)
                try:
                    set_events(tool, event)
                except MemoryError:
                    clear()
                    oom[0] = True
                finally:
                    clear()

            M.register_callback(tool, E.INSTRUCTION, on_instr)
            try:
                victim(arm)
                applied = M.get_events(tool) == E.INSTRUCTION
                hits[0] = 0
                victim(noop)
                return oom[0], applied, hits[0]
            finally:
                M.set_events(tool, 0)
                M.register_callback(tool, E.INSTRUCTION, None)

        M.use_tool_id(tool, "iter77_r26_14")
        try:
            base = run(None)
            self.assertTrue(base[1])
            self.assertGreater(base[2], 0)
            bad = []
            for k in range(1, 400):
                oom, applied, n = run(k)
                if oom and applied and n == 0:
                    bad.append(k)
            self.assertEqual(bad, [])
        finally:
            M.free_tool_id(tool)

    def _run_at_c_stack_edge(self, fn):
        left = _testinternalcapi.get_c_recursion_remaining
        out = []

        def run(_):
            out.append(fn())
            return 0

        def down(_):
            if left() <= 50:
                return max((0,), key=run)
            return max((0,), key=down)

        down(0)
        return out[0]

    def test_gc_parked_weakref_callback_skipped(self):
        old_limit = sys.getrecursionlimit()
        was_enabled = gc.isenabled()
        sys.setrecursionlimit(max(old_limit, 10**6))
        gc.disable()
        try:
            class C:
                pass

            for _ in range(5):
                gc.collect()
                hits = []
                target = C()
                target.me = target
                box = [weakref.ref(target, hits.append)]
                del target

                def edge():
                    box.clear()
                    gc.collect()

                self._run_at_c_stack_edge(edge)
                tmp = [[]]
                del tmp
                self.assertEqual(len(hits), 0)
        finally:
            if was_enabled:
                gc.enable()
            sys.setrecursionlimit(old_limit)

    def test_trashcan_preserves_uncounted_bit(self):
        old_limit = sys.getrecursionlimit()
        was_enabled = gc.isenabled()
        sys.setrecursionlimit(max(old_limit, 10**6))
        gc.disable()
        try:
            class C:
                pass

            def measure(clear):
                gc.collect()
                keep = [C() for _ in range(1500)]
                victims = [[i] for i in range(1500)]
                self.assertFalse(gc.is_tracked(victims[0]))
                before = gc.get_count()[0]
                clear(victims)
                tmp = [[]]
                del tmp
                after = gc.get_count()[0]
                return before, after, len(keep)

            shallow = measure(lambda v: v.clear())
            deep = measure(lambda v: self._run_at_c_stack_edge(v.clear))
            self.assertGreaterEqual(shallow[0], 1000)
            self.assertLess(abs(shallow[0] - shallow[1]), 200)
            self.assertLess(abs(deep[0] - deep[1]), 200)
        finally:
            if was_enabled:
                gc.enable()
            sys.setrecursionlimit(old_limit)

    def test_builtin_next_inline_no_oom_data_loss(self):
        it = iter([3.14159, 987654321, "tail"])
        nxt = next

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v1 = nxt(it)
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v1, 3.14159)

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v2 = nxt(it)
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v2, 987654321)
        self.assertEqual(list(it), ["tail"])

        # Exhausted with inline default and type-error on inline non-iterator.
        empty = iter(())
        _testcapi.set_nomemory(0, 1)
        try:
            d = nxt(empty, 3.14159)
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(d, 3.14159)
        with self.assertRaisesRegex(TypeError, "'int' object is not an iterator"):
            next(987654321)
        with self.assertRaisesRegex(TypeError, "'float' object is not an iterator"):
            next(3.14159)
        with self.assertRaises(TypeError):
            next(iter(()), default=1)

    def test_zip_pair_oom_does_not_lose_row(self):
        def attempt(k):
            z = zip([1, 2, 3], ["a", "b", "c"])
            first = next(z)
            self.assertEqual(first, (1, "a"))
            hold = [(i, None) for i in range(5000)]
            failed = False
            _testcapi.set_nomemory(k)
            try:
                next(z)
            except MemoryError:
                failed = True
            finally:
                _testcapi.remove_mem_hooks()
            del hold
            if not failed:
                return None
            return next(z, "exhausted")

        hits = 0
        for k in range(4):
            row = attempt(k)
            if row is None:
                continue
            hits += 1
            self.assertEqual(row, (2, "b"))
        self.assertGreater(hits, 0)

    def test_framelocalsproxy_pop_inline_no_oom_data_loss(self):
        local_var = 1
        fl = sys._getframe().f_locals
        fl["extra_f"] = 3.14159
        fl["extra_i"] = 987654321
        fl[987654321] = 2.71828
        pop_fn = fl.pop

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v1 = pop_fn("extra_f")
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v1, 3.14159)
        self.assertNotIn("extra_f", fl)

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v2 = pop_fn("extra_i")
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v2, 987654321)
        self.assertNotIn("extra_i", fl)

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v3 = pop_fn(987654321)
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v3, 2.71828)
        self.assertNotIn(987654321, fl)

        # Inline default and error paths.
        _testcapi.set_nomemory(0, 1)
        try:
            d = pop_fn("missing", 3.14159)
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(d, 3.14159)
        with self.assertRaises(KeyError):
            pop_fn(123456789)
        with self.assertRaises(ValueError):
            pop_fn("local_var")
        with self.assertRaises(TypeError):
            pop_fn("x", default=1)
        self.assertEqual(local_var, 1)

    def test_f_lineno_jump_oom_raises_memoryerror(self):
        def target():
            z = 0
            z = 1
            z = 2
            return z

        base = target.__code__.co_firstlineno
        src_line, dst_line = base + 2, base + 4
        arm, disarm = _testcapi.set_nomemory, _testcapi.remove_mem_hooks

        def run(k):
            out = []

            def tr(frame, event, arg):
                if frame.f_code is not target.__code__:
                    return None
                if event == "line" and frame.f_lineno == src_line and not out:
                    res = "ok"
                    if k is not None:
                        arm(k, k + 1)
                    try:
                        frame.f_lineno = dst_line
                    except ValueError:
                        res = "ValueError"
                    except MemoryError:
                        res = "oom"
                    finally:
                        disarm()
                    out.append(res)
                return tr

            sys.settrace(tr)
            try:
                target()
            finally:
                sys.settrace(None)
            return out[0]

        self.assertEqual(run(None), "ok")
        bad = [k for k in range(60) if run(k) == "ValueError"]
        self.assertEqual(bad, [])

    def test_import_inline_values_in_sys_modules(self):
        pkg_name = "_iter77_inline_pkg"
        child_mod = f"{pkg_name}.child"
        top_mod = "_iter77_inline_top"
        try:
            sys.modules[pkg_name] = types.ModuleType(pkg_name)
            for v in (5, 1.5, 1 << 20, -(1 << 49)):
                sys.modules[child_mod] = v
                ns = {}
                exec(f"from {pkg_name} import child", ns)
                self.assertEqual(ns["child"], v)

            calls = []
            orig = _frozen_importlib._find_and_load

            def spy(name, import_):
                calls.append(name)
                return orig(name, import_)

            sys.modules[top_mod] = 1.5
            _frozen_importlib._find_and_load = spy
            try:
                ns = {}
                exec(f"import {top_mod} as m", ns)
                self.assertEqual(ns["m"], 1.5)
                self.assertEqual(calls, [])
            finally:
                _frozen_importlib._find_and_load = orig
        finally:
            sys.modules.pop(child_mod, None)
            sys.modules.pop(pkg_name, None)
            sys.modules.pop(top_mod, None)

    def test_lazy_traceback_preserved_on_oom(self):
        def with_oom(k, func):
            _testcapi.set_nomemory(k, k + 1)
            try:
                return func()
            finally:
                _testcapi.remove_mem_hooks()

        def via_exc_info(k):
            try:
                raise ValueError("boom")
            except ValueError as e:
                try:
                    info = with_oom(k, sys.exc_info)
                except MemoryError:
                    self.assertIsNotNone(e.__traceback__)
                    return "MemoryError"
                if info[2] is None or e.__traceback__ is None:
                    return "LOST"
                return "ok"

        def via_getter(k):
            try:
                raise ValueError("boom")
            except ValueError as e:
                try:
                    with_oom(k, lambda: e.__traceback__)
                except MemoryError:
                    pass
                return "LOST" if e.__traceback__ is None else "ok"

        r1 = [via_exc_info(k) for k in range(12)]
        r2 = [via_getter(k) for k in range(12)]
        self.assertNotIn("LOST", r1)
        self.assertNotIn("LOST", r2)


if __name__ == "__main__":
    unittest.main()
